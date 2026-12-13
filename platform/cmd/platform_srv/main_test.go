// 本文件测试五模块架构中模块 1 的启动和停机流程。
// 前半部分把命令行选项变成房间配置，后半部分用一次本机 HTTP 请求检查优雅停机。
// 使用临时目录和系统分配的端口，不依赖项目里的真实独服或玩家存档。
package main

import (
	"context"
	"flag"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
	"time"
)

func TestConfigBounds(t *testing.T) {
	root := t.TempDir()
	// 每次都用独立的 FlagSet，避免上一个用例传入的选项影响下一次解析。
	for _, args := range [][]string{
		{"--port-min=0"}, {"--port-max=65536"}, {"--port-min=100", "--port-max=99"},
		{"--startup-timeout=0s"}, {"--server-ip=::1"}, {"--map-name="}, {"--map-crc64=xyz"},
		// 跨域调试只允许一个明确的网页来源，不接受通配符或带路径的网址。
		{"--cors-origin=*"}, {"--cors-origin=https://*.example"}, {"--cors-origin=http://localhost/path"},
		{"--cors-origin=file:///demo"}, {"--cors-origin=http://user@localhost"},
	} {
		_, err := parseConfig(flag.NewFlagSet("test", flag.ContinueOnError), args, root)
		if err == nil || !strings.Contains(err.Error(), strings.Split(args[0], "=")[0]) {
			t.Errorf("expected diagnostic naming bad option %v, got %v", args, err)
		}
	}

	// 端口池可以只有一个端口，旧版的 --db-path 也应继续生效。
	c, err := parseConfig(flag.NewFlagSet("test", flag.ContinueOnError), []string{
		"--port-min=65535", "--port-max=65535", "--db-path=demo.db", "--map-crc64=0xAb", "--cors-origin=http://localhost:5173",
	}, root)
	if err != nil || c.dbPath != "demo.db" || c.room.MapCRC64 != "00000000000000ab" || c.portMin != 65535 || c.portMax != 65535 ||
		c.corsOrigin != "http://localhost:5173" {
		t.Fatalf("valid configuration: %+v, %v", c, err)
	}
}

func TestRoomArguments(t *testing.T) {
	root := t.TempDir()
	assets := filepath.Join(root, "cooked_sim_data")
	if err := os.Mkdir(assets, 0700); err != nil {
		t.Fatal(err)
	}
	mapPath := filepath.Join(assets, "rotterdam_greybox.simmap")
	animPath := filepath.Join(assets, "bf_tactical.simanim")
	for _, path := range []string{mapPath, animPath} {
		if err := os.WriteFile(path, nil, 0600); err != nil {
			t.Fatal(err)
		}
	}
	// 有一对默认资源时才补上它们。指定测试房间或单独指定任一资源时，原参数应原样转交。
	for _, tc := range []struct{ args, want []string }{
		{nil, []string{"--map", mapPath, "--anim", animPath}},
		{[]string{"--dedi-bin=test_room", "--dedi-arg=--delay", "--dedi-arg=1s"}, []string{"--delay", "1s"}},
		{[]string{"--dedi-arg=--map=custom"}, []string{"--map=custom"}},
		{[]string{"--dedi-arg=--anim", "--dedi-arg=local"}, []string{"--anim", "local"}},
	} {
		c, err := parseConfig(flag.NewFlagSet("test", flag.ContinueOnError), tc.args, root)
		if err != nil || !slices.Equal(c.room.ExtraArgs, tc.want) {
			t.Errorf("%v: got %v, want %v, err=%v", tc.args, c.room.ExtraArgs, tc.want, err)
		}
	}
}

func TestContentDir(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, "cooked_sim_data")
	if err := os.Mkdir(dir, 0700); err != nil {
		t.Fatal(err)
	}
	parse := func(args ...string) (config, error) {
		return parseConfig(flag.NewFlagSet("test", flag.ContinueOnError), args, root)
	}
	// 模拟烘焙过程。两份必需清单还没齐时，自动查找可以回退，明确要求加载则必须报错。
	for _, file := range []string{"weapons_catalog.json", "maps_manifest.json"} {
		c, err := parse()
		if err != nil || len(c.catalog.Weapons()) != 4 || len(c.catalog.Maps()) != 1 {
			t.Fatalf("incomplete auto-detection: %+v %v", c, err)
		}
		if _, err := parse("--dedi-bin=test_room", "--content-dir", dir); err == nil || !strings.Contains(err.Error(), file) {
			t.Fatalf("missing %s: %v", file, err)
		}
		data, err := os.ReadFile(filepath.Join("..", "..", "internal", "catalog", "testdata", file))
		if err != nil {
			t.Fatal(err)
		}
		// 故意把第二张图设为默认图，检查程序是否真的读取清单，而不是总选鹿特丹。
		if file == "maps_manifest.json" {
			data = []byte(strings.Replace(string(data), `"default_map_id": "rotterdam_greybox"`, `"default_map_id": "proving_ground"`, 1))
		}
		if err := os.WriteFile(filepath.Join(dir, file), data, 0600); err != nil {
			t.Fatal(err)
		}
	}
	c, err := parse()
	if err != nil || !c.catalog.HasWeapon(4) || c.room.MapName != "proving_ground" || c.room.ForceMapV2 {
		t.Fatalf("auto-detection: %+v %v", c, err)
	}
	// 自动发现目录不应抢走旧脚本手动指定的文件或校验值，选择其他图时又要能使用新清单。
	for _, args := range [][]string{
		{"--dedi-arg=--map", "--dedi-arg=old.simmap"},
		{"--dedi-arg=--map=old.simmap"},
		{"--map-crc64=abc"},
	} {
		c, err := parse(args...)
		if err != nil || !c.room.ManualDefaultMap || !c.catalog.HasMap("proving_ground") {
			t.Fatalf("manual map settings %q: %+v, %v", args, c, err)
		}
	}
	// 即使刚好选择了默认的独服程序，只要显式写了 --dedi-bin，就应走兼容路径。
	c, err = parse("--dedi-bin", defaultDedi(root), "--map-name", "old", "--map-crc64", "a")
	if err != nil || c.catalog.HasWeapon(4) || c.room.MapName != "old" || c.room.MapCRC64 != "000000000000000a" {
		t.Fatalf("legacy configuration: %+v %v", c, err)
	}
	c, err = parse("--dedi-bin=test_room", "--content-dir="+dir, "--map-name=rotterdam_greybox", "--force-map-v2")
	if err != nil || !c.catalog.HasWeapon(4) || len(c.catalog.Maps()) != 2 || c.room.MapName != "rotterdam_greybox" || !c.room.ForceMapV2 {
		t.Fatalf("explicit configuration: %+v %v", c, err)
	}
	if err := os.WriteFile(filepath.Join(dir, "maps_manifest.json"), []byte("{"), 0600); err != nil {
		t.Fatal(err)
	}
	if _, err := parse("--content-dir", dir); err == nil || !strings.Contains(err.Error(), "--content-dir") {
		t.Fatalf("invalid explicit manifest: %v", err)
	}
}

func TestReportURL(t *testing.T) {
	// 只有监听所有网卡的地址要换成本机地址。指定了具体网卡时，房间要向原地址提交结果。
	for ip, host := range map[string]string{
		"0.0.0.0": "127.0.0.1", "::": "[::1]", "127.0.0.2": "127.0.0.2", "2001:db8::1": "[2001:db8::1]",
	} {
		addr := &net.TCPAddr{IP: net.ParseIP(ip), Port: 18080}
		want := "http://" + host + ":18080/api/v1/match/report"
		if got := reportURL(addr); got != want {
			t.Errorf("reportURL(%s) = %q, want %q", ip, got, want)
		}
	}
}

// 给真实的 TCP 监听器加一条通知。收到通知就知道停机已开始，不用猜测要等待几毫秒。
type observedListener struct {
	net.Listener
	closed chan struct{}
}

func (l *observedListener) Close() error {
	err := l.Listener.Close()
	close(l.closed)
	return err
}

func TestShutdownDrainsRequest(t *testing.T) {
	tcp, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	ln := &observedListener{tcp, make(chan struct{})}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	done := make(chan error, 1)
	go func() {
		done <- serve(ctx, ln, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			// 请求已经进入处理函数，现在模拟 Ctrl+C。等监听端口关闭后才发回复，验证正在处理的连接还能用。
			cancel()
			select {
			case <-ln.closed:
				w.WriteHeader(http.StatusNoContent)
			case <-r.Context().Done():
				t.Error("connection closed before the response")
			}
		}))
	}()
	client := &http.Client{Timeout: 5 * time.Second}
	resp, err := client.Get("http://" + ln.Addr().String())
	if err != nil {
		t.Fatal(err)
	}
	resp.Body.Close()
	if resp.StatusCode != http.StatusNoContent {
		t.Errorf("shutdown response: %s", resp.Status)
	}
	select {
	case err := <-done:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("server did not exit after the response")
	}
}
