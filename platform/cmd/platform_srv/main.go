// platform_srv 是五模块架构中模块 1（平台服务）的启动入口，负责把各个包连接起来。
// 启动时读取参数、打开 SQLite 数据库、监听 HTTP，再把大厅请求交给 api 和 matchmaker。
// 开局后玩家直接通过 UDP 连接房间，房间用 HTTP 回传战报。停机时先让请求结束，再回收房间、关闭数据库。
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"log"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/signal"
	"path/filepath"
	"runtime"
	"strings"
	"syscall"
	"time"

	"platform_srv/internal/api"
	"platform_srv/internal/catalog"
	"platform_srv/internal/db"
	"platform_srv/internal/formatutil"
	"platform_srv/internal/matchmaker"
	"platform_srv/internal/spawner"
)

// listen 是大厅访问平台的 TCP 地址，portMin 到 portMax 是留给各个房间的 UDP 端口池。
type config struct {
	listen, dbPath   string
	corsOrigin       string
	portMin, portMax int
	room             spawner.Config
	catalog          *catalog.Catalog
}

// 默认从 platform/bin 向上两层找项目根目录。只读取已有的独服程序和资源，不在启动时编译它们。
func defaultDedi(root string) string {
	name := "bf_dedi_svr"
	if runtime.GOOS == "windows" {
		name += ".exe"
	}
	for _, base := range []string{"build", filepath.Join("build", "Release"), "build_m1", filepath.Join("build_m1", "Release")} {
		p := filepath.Join(root, base, name)
		if s, err := os.Stat(p); err == nil && !s.IsDir() {
			return p
		}
	}
	// 项目目录里找不到时，仍然可以由操作系统按程序名查找。
	return name
}

// 只给默认独服补齐示例资源。使用者指定了任一资源时，都完整保留原来的参数顺序。
func withDefaultAssets(root string, args []string) []string {
	for _, arg := range args {
		name, _, _ := strings.Cut(arg, "=")
		if name == "--map" || name == "--anim" {
			return args
		}
	}
	assets := filepath.Join(root, "cooked_sim_data")
	mapPath := filepath.Join(assets, "rotterdam_greybox.simmap")
	animPath := filepath.Join(assets, "bf_tactical.simanim")
	for _, path := range []string{mapPath, animPath} {
		if info, err := os.Stat(path); err != nil || info.IsDir() {
			return args
		}
	}
	return append(args, "--map", mapPath, "--anim", animPath)
}

// 指定目录时，拼错路径或清单损坏都要在打开数据库之前报错。自动查找时则允许烘焙还没完成。
func loadCatalog(root, dir string, explicitBin bool) (*catalog.Catalog, error) {
	if dir != "" {
		cat, err := catalog.LoadDir(dir)
		if err != nil {
			return nil, fmt.Errorf("--content-dir %q: %w", dir, err)
		}
		return cat, nil
	}
	// 测试房间和自定义独服一直使用原来的四把武器，除非启动时也明确给了内容目录。
	if !explicitBin {
		cat, err := catalog.LoadDir(filepath.Join(root, "cooked_sim_data"))
		if err == nil {
			return cat, nil
		}
		if !errors.Is(err, os.ErrNotExist) {
			log.Printf("自动读取内容清单失败，使用内置目录：%v", err)
		}
	}
	return catalog.Default(), nil
}

// 把参数解析和实际启动分开，输入有误时就能指出具体选项，避免先创建数据库或占用端口。
func parseConfig(fs *flag.FlagSet, args []string, root string) (config, error) {
	var c config
	var contentDir string
	fs.Usage = func() {
		out := fs.Output()
		fmt.Fprintln(out, "platform_srv  |  大厅登录、匹配与战报服务")
		fmt.Fprintln(out, "用法  platform_srv [选项]")
		fmt.Fprintln(out, "示例  platform_srv --listen 127.0.0.1:18080 --db platform.sqlite3")
		fmt.Fprintln(out, "检查  GET http://127.0.0.1:18080/api/v1/health（默认地址）")
		fmt.Fprintln(out, "\n启动选项")
		fs.PrintDefaults()
	}
	fs.StringVar(&c.listen, "listen", "127.0.0.1:18080", "大厅 HTTP 监听地址（主机:端口）")
	fs.StringVar(&c.corsOrigin, "cors-origin", "", "允许跨域调试的网页来源，例如 http://localhost:5173，默认关闭")
	fs.StringVar(&c.dbPath, "db", "platform.sqlite3", "SQLite 数据库文件路径")
	fs.StringVar(&c.dbPath, "db-path", "platform.sqlite3", "与 --db 相同")
	fs.StringVar(&c.room.Bin, "dedi-bin", defaultDedi(root), "房间独服程序路径")
	fs.StringVar(&contentDir, "content-dir", "", "武器和地图清单所在目录，使用默认独服时自动查找 cooked_sim_data")
	fs.BoolVar(&c.room.ForceMapV2, "force-map-v2", false, "独服支持 SMAP v2 后可开启，所有清单地图都使用 v2")
	fs.StringVar(&c.room.ServerIP, "server-ip", "127.0.0.1", "写入玩家入场票的房间 IPv4 地址")
	fs.StringVar(&c.room.MapName, "map-name", "rotterdam_greybox", "房间地图名称")
	fs.StringVar(&c.room.MapCRC64, "map-crc64", "", "预期的十六进制地图校验值，省略时采用房间上报的值")
	fs.IntVar(&c.portMin, "port-min", 27100, "房间可用的最小 UDP 端口（含）")
	fs.IntVar(&c.portMax, "port-max", 27199, "房间可用的最大 UDP 端口（含）")
	fs.DurationVar(&c.room.StartupTimeout, "startup-timeout", 10*time.Second, "等待房间就绪的时长，例如 10s")
	fs.Func("dedi-arg", "逐项转交给独服，可重复，例如 --dedi-arg=--max-ticks --dedi-arg=120", func(value string) error {
		c.room.ExtraArgs = append(c.room.ExtraArgs, value)
		return nil
	})
	if err := fs.Parse(args); err != nil {
		return c, err
	}
	if err := c.validate(); err != nil {
		return c, fmt.Errorf("invalid platform configuration: %w", err)
	}
	// Visit 只列出用户显式写下的选项。即使 --dedi-bin 恰好等于默认路径，也要尊重用户的选择。
	var explicitBin, explicitMap bool
	fs.Visit(func(f *flag.Flag) {
		switch f.Name {
		case "dedi-bin":
			explicitBin = true
		case "map-name":
			explicitMap = true
		}
	})
	cat, err := loadCatalog(root, contentDir, explicitBin)
	if err != nil {
		return c, err
	}
	c.catalog = cat
	// 手动指定独服时，无法确定它支持哪一版资源。保留模拟房间原来的四个编号，提示用户如何明确启用清单。
	if explicitBin && contentDir == "" {
		dir := filepath.Join(root, "cooked_sim_data")
		if info, err := os.Stat(filepath.Join(dir, "maps_manifest.json")); err == nil && info.Mode().IsRegular() {
			log.Printf("检测到地图清单。已指定 --dedi-bin，沿用内置目录与原有地图参数。如需加载清单，请添加 --content-dir %q", dir)
		}
	}
	// 自动发现新清单时，旧脚本指定的地图和校验值仍然有效。先判断，再补默认资源，避免把自动补的 --map 当成手动指定。
	if contentDir == "" && !explicitBin && !c.room.ForceMapV2 {
		c.room.ManualDefaultMap = c.room.MapCRC64 != ""
		for _, arg := range c.room.ExtraArgs {
			if arg == "--map" || strings.HasPrefix(arg, "--map=") {
				c.room.ManualDefaultMap = true
			}
		}
	}
	if !explicitMap {
		c.room.MapName = cat.DefaultMapID()
	}
	if !explicitBin {
		c.room.ExtraArgs = withDefaultAssets(root, c.room.ExtraArgs)
	}
	return c, nil
}

func (c *config) validate() error {
	// 来源只包含协议、主机和可选端口。拒绝路径、通配符和用户凭据，避免配置写错后静默失效。
	if c.corsOrigin != "" {
		u, err := url.Parse(c.corsOrigin)
		if err != nil || (u.Scheme != "http" && u.Scheme != "https") || u.Hostname() == "" ||
			strings.Contains(u.Host, "*") || c.corsOrigin != u.Scheme+"://"+u.Host {
			return errors.New("--cors-origin 需要单个网页来源，例如 http://localhost:5173")
		}
	}
	switch {
	case c.portMin < 1 || c.portMax > 65535 || c.portMin > c.portMax:
		return errors.New("房间端口必须满足 1 <= --port-min <= --port-max <= 65535")
	case c.room.StartupTimeout <= 0:
		return errors.New("--startup-timeout 必须大于 0，例如 10s")
	case net.ParseIP(c.room.ServerIP).To4() == nil:
		return errors.New("--server-ip 需要 IPv4 地址")
	case c.room.MapName == "":
		return errors.New("--map-name 不能为空")
	}
	if c.room.MapCRC64 != "" {
		// 启动参数和地图清单共用转换规则，开房时就能直接比较校验值。
		crc, err := formatutil.NormalizeCRC(c.room.MapCRC64)
		if err != nil {
			return fmt.Errorf("--map-crc64: %w", err)
		}
		c.room.MapCRC64 = crc
	}
	return nil
}

// 房间与平台在同一台机器上。若平台监听所有网卡，回报时改走本机回环地址。
// 端口取自真正监听成功的套接字，这样 --listen 指定端口 0 时也能用上系统分配的端口。
func reportURL(local *net.TCPAddr) string {
	addr := *local
	if addr.IP.IsUnspecified() {
		if addr.IP.To4() != nil {
			addr.IP = net.IPv4(127, 0, 0, 1)
		} else {
			addr.IP = net.IPv6loopback
		}
	}
	// TCPAddr.String 会给 IPv6 地址加方括号，避免地址中的冒号和端口分隔符混淆。
	return "http://" + addr.String() + "/api/v1/match/report"
}

// goroutine 是 Go 调度的轻量线程。它负责接收请求，主流程则等待停机信号或监听错误。
func serve(ctx context.Context, ln net.Listener, handler http.Handler) error {
	s := &http.Server{
		Handler:           handler,
		ReadHeaderTimeout: 5 * time.Second,
		ReadTimeout:       15 * time.Second,
		WriteTimeout:      30 * time.Second,
		IdleTimeout:       60 * time.Second,
		MaxHeaderBytes:    1 << 20,
	}
	// Serve 负责关闭监听端口。通道能暂存一次结果，主流程在等待请求收尾时，发送方也可以退出。
	done := make(chan error, 1)
	go func() { done <- s.Serve(ln) }()
	log.Printf("platform_srv listening on %s", ln.Addr())
	var serveErr, shutdownErr error
	select {
	case serveErr = <-done:
		// 监听先出错时，旧连接上的请求仍然有机会完成。
		shutdownErr = shutdownHTTP(s)
	case <-ctx.Done():
		shutdownErr = shutdownHTTP(s)
		// 即使信号比 Serve 启动还早，也要等它退出并交还监听端口。
		serveErr = <-done
	}
	if !errors.Is(serveErr, http.ErrServerClosed) {
		return errors.Join(fmt.Errorf("serve HTTP: %w", serveErr), shutdownErr)
	}
	return shutdownErr
}

// 优雅停机先停止接新连接，给已进入的请求最多 15 秒收尾。
func shutdownHTTP(s *http.Server) error {
	shutdown, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	if err := s.Shutdown(shutdown); err != nil {
		// 超时后强制关闭连接。errors.Join 同时保留停机和关闭时的错误，方便排查先后原因。
		return errors.Join(fmt.Errorf("shut down HTTP: %w", err), s.Close())
	}
	return nil
}

func run() (err error) {
	exe, err := os.Executable()
	if err != nil {
		return fmt.Errorf("locate platform executable: %w", err)
	}
	root := filepath.Join(filepath.Dir(exe), "..", "..")
	c, err := parseConfig(flag.CommandLine, os.Args[1:], root)
	if err != nil {
		return err
	}
	abs, err := filepath.Abs(c.dbPath)
	if err != nil {
		return fmt.Errorf("resolve database path %q: %w", c.dbPath, err)
	}
	if err := os.MkdirAll(filepath.Dir(abs), 0700); err != nil {
		return fmt.Errorf("create database directory: %w", err)
	}
	d, err := db.Open(abs)
	if err != nil {
		return fmt.Errorf("open platform database %q: %w", abs, err)
	}
	// defer 在函数返回时按登记的逆序执行。先登记数据库关闭，让后面创建的房间能先完成回收。
	defer func() {
		if closeErr := d.Close(); closeErr != nil {
			err = errors.Join(err, fmt.Errorf("close platform database: %w", closeErr))
		}
	}()
	ln, err := net.Listen("tcp", c.listen)
	if err != nil {
		return fmt.Errorf("listen for HTTP on %q: %w", c.listen, err)
	}
	c.room.ReportURL = reportURL(ln.Addr().(*net.TCPAddr))
	m := matchmaker.NewWithCatalog(d, c.room, c.portMin, c.portMax, c.catalog)
	defer m.Close()

	// 按下 Ctrl+C 或收到 SIGTERM 后，ctx.Done() 会通知 serve 开始停机。
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	// serve 等待 HTTP 停机完成后才返回。随后按 defer 的逆序，先回收房间，再关闭数据库。
	return serve(ctx, ln, api.NewWithOptions(d, m, c.catalog, api.Options{CORSOrigin: c.corsOrigin}))
}

// log.Fatal 会直接退出进程，因此先让 run 返回并完成它登记的所有清理工作。
func main() {
	if err := run(); err != nil {
		log.Fatal(err)
	}
}
