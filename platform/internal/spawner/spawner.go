// Package spawner 负责启动独立的房间进程，确认它就绪，并在它退出后收回系统资源。
// 在五模块架构中，这里是模块 1（平台服务）连接匹配队列与对局服务器的地方。
// 匹配器交来名单和端口 → 平台启动房间、核对日志和端口 → 匹配器发放入场票据。玩家的 UDP 数据直接发往房间。
package spawner

import (
	"cmp"
	"encoding/json"
	"fmt"
	"log"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"time"

	"platform_srv/internal/catalog"
	"platform_srv/internal/formatutil"
)

// 一个真人占房间里的一个 slot（从 0 起编号）。user_id 属于持久账户，slot_id 只在本局有效，随名单一起交给对局进程。
type Player struct {
	UserID         int64  `json:"user_id"`
	SlotID         int    `json:"slot_id"`
	ConnectToken   string `json:"connect_token"`
	AssignedWeapon int64  `json:"assigned_weapon"`
	// 队伍、道具等编号都可能是 0，不能在生成名单时省略零值。
	TeamID    int   `json:"team_id"`
	SquadID   int   `json:"squad_id"`
	GadgetID  int64 `json:"gadget_id"`
	PerkFlags int64 `json:"perk_flags"`
}

// Config 是所有房间共用的启动配置。Bin 是可执行文件路径，ExtraArgs 保留用户追加的命令行参数。
type Config struct {
	Bin              string
	ExtraArgs        []string
	ServerIP         string
	ReportURL        string
	MapName          string
	MapCRC64         string // 可选的地图校验值，留空时采用房间实际报告的值。
	ForceMapV2       bool   // 开启后，匹配器选地图时会跳过旧版 v1 文件，直接使用 v2。
	ManualDefaultMap bool   // 旧脚本指定过地图文件或校验值，没选图的玩家沿用这套配置。
	StartupTimeout   time.Duration
}

// Request 是本局特有的数据。ReportToken 只交给房间，玩家进场用的是自己那份 ConnectToken。
type Request struct {
	MatchID     string
	ReportToken string
	Port        int
	Bots        int
	Players     []Player

	// 这些值只影响本局。旧调用方留空时，仍沿用平台原有的地图设置和启动参数。
	MapName     string
	MapCRC64    string
	MapPath     string
	WeaponsPath string
	ModeID      string `json:"mode_id,omitempty"`
	Mode        catalog.ModeEntry
}

// Room 保存一个已启动进程的信息。PID 是操作系统分配的进程号，Node 是运行这个进程的 NUMA 节点编号。
type Room struct {
	cmd      *exec.Cmd
	Done     chan struct{}
	exitErr  error
	tail     outputTail // 和退出结果一起写完，等 Done 关闭后再读。
	PID      int
	Node     int
	MapCRC64 string
}

// Err 等待 Done 关闭。通道是 Go 中用来传递消息的工具，这里关闭通道就能同时通知所有等待者读取退出结果。
func (r *Room) Err() error {
	<-r.Done
	return r.tail.wrap(r.exitErr)
}

// 向独服进程发出强制终止请求，这里不等待它退出。确认结束可以观察 Done 或调用 Err。
func (r *Room) Kill() { _ = r.cmd.Process.Kill() }

// 端口 0 会让系统临时挑另一个号码，无法用来验证房间是否真的在指定端口监听。
func validPort(port int) bool { return port >= 1 && port <= 65535 }

// FreePort 只探测端口池里的固定端口，具体绑定方法由当前操作系统对应的 port_*.go 提供。
func FreePort(port int) bool {
	return validPort(port) && probeUDP(port)
}

// NormalizeCRC 保留旧入口，已有调用方无需改名。具体转换规则由 formatutil 统一维护。
func NormalizeCRC(s string) (string, error) {
	return formatutil.NormalizeCRC(s)
}

// 给子进程的校验值和平台验收时的预期值必须一致。cmp.Or 会取第一个非空字符串。
func (r Request) expectedCRC(c Config) string {
	return cmp.Or(r.MapCRC64, c.MapCRC64)
}

// 每局都新建参数列表，不能改写所有房间共用的 ExtraArgs，否则同时开房会用错地图。
func roomArgs(c Config, r Request) []string {
	args := []string{"--port", strconv.Itoa(r.Port), "--bots", strconv.Itoa(r.Bots)}
	if c.ServerIP == "127.0.0.1" {
		args = append(args, "--loopback-only")
	}
	// 启动者指定的票数优先，两种写法 --tickets 200 和 --tickets=200 都要识别。
	if r.Mode.StartingTickets > 0 && !hasTickets(c.ExtraArgs) {
		args = append(args, "--tickets", strconv.Itoa(r.Mode.StartingTickets))
	}
	if r.MapPath == "" {
		return append(args, c.ExtraArgs...)
	}

	// --map 旧路径 和 --map=旧路径 都换成本局地图。若有重复选项，只保留第一处。
	hasMap := false
	for i := 0; i < len(c.ExtraArgs); i++ {
		arg := c.ExtraArgs[i]
		if arg != "--map" && !strings.HasPrefix(arg, "--map=") {
			args = append(args, arg)
			continue
		}
		if !hasMap {
			args = append(args, "--map", r.MapPath)
			hasMap = true
		}
		// 单独写的 --map 后面还有一个旧路径。若漏了路径，别把下一项（如 --anim）也跳过。
		if arg == "--map" && i+1 < len(c.ExtraArgs) && !strings.HasPrefix(c.ExtraArgs[i+1], "--") {
			i++
		}
	}
	if !hasMap {
		args = append(args, "--map", r.MapPath)
	}
	return args
}

func hasTickets(args []string) bool {
	for _, arg := range args {
		if name, _, _ := strings.Cut(arg, "="); name == "--tickets" {
			return true
		}
	}
	return false
}

// 名单和凭据放进子进程的环境变量，避免显示在命令行里。
func roomEnv(c Config, r Request, roster []byte) []string {
	env := []string{
		"BF_MATCH_ID=" + r.MatchID,
		"BF_REPORT_TOKEN=" + r.ReportToken,
		"BF_REPORT_URL=" + c.ReportURL,
		"BF_MAP_NAME=" + cmp.Or(r.MapName, c.MapName),
		"BF_MAP_CRC64=" + r.expectedCRC(c),
		"BF_ROSTER_JSON=" + string(roster),
		"BF_SERVER_PORT=" + strconv.Itoa(r.Port),
	}
	if r.WeaponsPath != "" {
		env = append(env, "BF_WEAPONS_PATH="+r.WeaponsPath)
	}
	// 老调用方可能只提供模式名。没有具体数值时保留独服默认值，避免下发无效的 0。
	if id := cmp.Or(r.ModeID, r.Mode.ID); id != "" {
		env = append(env, "BF_MODE_ID="+id)
	}
	if mode := r.Mode; mode.SquadSize > 0 {
		friendlyFire := "0"
		if mode.FriendlyFire {
			friendlyFire = "1"
		}
		env = append(env,
			"BF_RESPAWN_TICKS="+strconv.Itoa(mode.RespawnTicks),
			"BF_REDEPLOY_TICKS="+strconv.Itoa(mode.RedeployTicks),
			"BF_BLEED_INTERVAL="+strconv.Itoa(mode.BleedIntervalTicks),
			"BF_FRIENDLY_FIRE="+friendlyFire,
			"BF_SQUAD_SIZE="+strconv.Itoa(mode.SquadSize))
	}
	return env
}

// roomCommand 组装命令，暂不启动。操作系统负责的 CPU 绑定信息也在这里交给房间。
func roomCommand(c Config, r Request) (*exec.Cmd, int, error) {
	roster, err := json.Marshal(r.Players)
	if err != nil {
		return nil, -1, fmt.Errorf("encode room roster: %w", err)
	}
	cmd, node, err := command(c.Bin, roomArgs(c, r))
	if err != nil {
		return nil, -1, fmt.Errorf("prepare room command: %w", err)
	}
	cmd.Env = append(os.Environ(), roomEnv(c, r, roster)...)
	if node >= 0 {
		cmd.Env = append(cmd.Env, "BF_NUMA_NODE="+strconv.Itoa(node))
	}
	return cmd, node, nil
}

// Start 负责整个开房过程。只有验证通过后才把 Room 交给匹配器，之前发生的失败由这里收尾。
func Start(c Config, r Request) (*Room, error) {
	if !validPort(r.Port) {
		return nil, fmt.Errorf("invalid room UDP port %d", r.Port)
	}
	cmd, node, err := roomCommand(c, r)
	if err != nil {
		return nil, err
	}
	// 把标准输出和错误输出接到同一条管道上，平台从另一端逐行读房间日志。
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		return nil, fmt.Errorf("open room output pipe: %w", err)
	}
	cmd.Stderr = cmd.Stdout
	// Windows 和 Linux 采用不同方法，两边都在房间代码运行前设好允许使用的 CPU。
	actualNode, release, err := startPinned(cmd, node)
	if err != nil {
		_ = stdout.Close()
		// 作业对象创建失败时还没执行 cmd.Start，管道的写端也要在这里主动释放。
		if writer, ok := cmd.Stdout.(*os.File); ok {
			_ = writer.Close()
		}
		return nil, fmt.Errorf("start room on UDP %d: %w", r.Port, err)
	}
	room := &Room{cmd: cmd, Done: make(chan struct{}), PID: cmd.Process.Pid, Node: actualNode}
	// goroutine 是 Go 的轻量线程。它在后台持续读日志，当前函数只等就绪、提前退出或超时这三种结果。
	ready := make(chan string, 1)
	go func() {
		room.tail = readRoomOutput(stdout, r.MatchID, r.Port, ready, r.credentials()...)
		// 读完管道才调用 Wait。它负责关闭管道、回收进程句柄，只能由一个地方调用一次。
		room.exitErr = cmd.Wait()
		// 先交还这间房的系统资源，再通知匹配器复用端口。
		release()
		if room.exitErr != nil {
			log.Printf("房间 %s 异常退出：%v", r.MatchID, room.tail.wrap(room.exitErr))
		}
		close(room.Done)
	}()
	if err := room.waitReady(ready, c, r); err != nil {
		// 等子进程真正结束再返回，避免匹配器把还被旧房间占用的端口分给下一局。
		room.Kill()
		<-room.Done
		err = room.tail.wrap(err)
		// 非零退出码已在后台记录。没有就绪就正常退出的房间也需要留下排查线索。
		if room.exitErr == nil {
			log.Printf("房间 %s 启动失败：%v", r.MatchID, err)
		}
		return nil, err
	}
	log.Printf("room %s ready pid=%d node=%d port=%d", r.MatchID, room.PID, room.Node, r.Port)
	return room, nil
}

func (room *Room) waitReady(ready <-chan string, c Config, r Request) error {
	timeout := c.StartupTimeout
	if timeout <= 0 {
		timeout = 10 * time.Second
	}
	timer := time.NewTimer(timeout)
	// defer 在函数返回时执行清理。房间提前就绪时也能停掉不再需要的计时器。
	defer timer.Stop()
	select {
	case crc := <-ready:
		actual, err := formatutil.NormalizeCRC(crc)
		if err != nil {
			return fmt.Errorf("read room map CRC64: %w", err)
		}
		// 玩家选了另一张图时，房间若仍然加载默认图，即使端口正确也不能发票。
		if expected := r.expectedCRC(c); expected != "" {
			want, err := formatutil.NormalizeCRC(expected)
			if err != nil || actual != want {
				return fmt.Errorf("room announced unexpected map CRC64")
			}
		}
		// 日志只算第一道就绪信号。如果平台还能绑定这个端口，说明房间没有按约定先监听再报到。
		if FreePort(r.Port) {
			return fmt.Errorf("room announced readiness but UDP port is not bound")
		}
		room.MapCRC64 = actual
		return nil
	case <-room.Done:
		// 这里先传递原始错误，Start 会给所有启动失败统一附上末尾日志。
		if err := room.exitErr; err != nil {
			return fmt.Errorf("dedicated server exited during startup: %w", err)
		}
		return fmt.Errorf("dedicated server exited during startup")
	case <-timer.C:
		return fmt.Errorf("dedicated server readiness timed out")
	}
}
