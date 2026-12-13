// 本文件用 Go 的单元测试检查端口分配和房间就绪判断，每个以 Test 开头的测试可由 go test 自动运行。
// 在五模块架构中，这些测试覆盖模块 1 决定“现在能不能把地址发给玩家”的步骤。
// 用真实的本机 UDP 端口模拟房间占用，再用准备好的日志或退出通知模拟子进程返回的信息。
package spawner

import (
	"errors"
	"net"
	"slices"
	"strings"
	"testing"
	"time"
)

// 测试时用 0 请系统帮忙选空闲端口，避免写死一个可能已经被其他程序占用的号码。
func listenLoopback(t *testing.T) (*net.UDPConn, int) {
	t.Helper()
	s, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 0})
	if err != nil {
		t.Fatal(err)
	}
	// 测试即使在中途失败，Cleanup 也会负责关掉监听，避免影响后面的用例。
	t.Cleanup(func() { _ = s.Close() })
	return s, s.LocalAddr().(*net.UDPAddr).Port
}

// 先用回环地址（本机 127.0.0.1）占住 UDP 端口，验证空闲探测不会把只监听本机的房间误判为空闲。
func TestFreePortLoopback(t *testing.T) {
	s, p := listenLoopback(t)
	if FreePort(p) {
		t.Fatal("loopback-bound port reported free")
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	// 连续探测两次还应当都成功，说明探测没有自己占住端口。
	if !FreePort(p) || !FreePort(p) {
		t.Fatal("released port reported occupied")
	}
}

func TestInvalidRoomPorts(t *testing.T) {
	// 正式房间必须使用票据上明确写出的端口号，包括 0 在内的无效号码都不能分配。
	for _, port := range []int{-1, 0, 65536} {
		if FreePort(port) {
			t.Errorf("invalid port %d reported free", port)
		}
	}
}

func TestRoomMapArgs(t *testing.T) {
	// 路径中有空格也应当作为一个完整参数传入。其他开房选项保持原顺序。
	const path = "test maps/proving_ground.simmap"
	r := Request{Port: 27101, Bots: 3, MapPath: path}
	for _, tc := range []struct {
		name  string
		extra []string
		want  []string
	}{
		{"append", []string{"--anim", "a"}, []string{"--anim", "a", "--map", path}},
		{"replace", []string{"--map", "old", "--anim", "a"}, []string{"--map", path, "--anim", "a"}},
		{"equals", []string{"--map=old"}, []string{"--map", path}},
		{"duplicate", []string{"--map", "old", "--map=other"}, []string{"--map", path}},
		{"missing path", []string{"--map", "--anim", "a"}, []string{"--map", path, "--anim", "a"}},
	} {
		t.Run(tc.name, func(t *testing.T) {
			c := Config{ExtraArgs: slices.Clone(tc.extra), ServerIP: "127.0.0.1"}
			base := []string{"--port", "27101", "--bots", "3", "--loopback-only"}
			if got := roomArgs(c, r); !slices.Equal(got, append(base, tc.want...)) {
				t.Fatalf("unexpected room arguments: %q", got)
			}
			// 复用同一份平台配置开下一局。旧客户端没选图时，参数必须和原来完全相同。
			legacy := Request{Port: r.Port, Bots: r.Bots}
			if got := roomArgs(c, legacy); !slices.Equal(got, append(base, tc.extra...)) {
				t.Fatalf("changed default room arguments: %q", got)
			}
		})
	}
}

func TestRoomMapEnv(t *testing.T) {
	c := Config{MapName: "rotterdam_greybox", MapCRC64: "1220a8a3b0313eac"}
	r := Request{MapName: "proving_ground", MapCRC64: "00000000000000ab", WeaponsPath: "test data/weapons.simwep"}
	// 只检查本局要加的环境变量，不依赖测试机上有没有安装真实的房间程序。
	env := roomEnv(c, r, nil)
	for _, want := range []string{"BF_MAP_NAME=" + r.MapName, "BF_MAP_CRC64=" + r.MapCRC64, "BF_WEAPONS_PATH=" + r.WeaponsPath} {
		if !slices.Contains(env, want) {
			t.Errorf("missing room override %q", want)
		}
	}
	legacy := roomEnv(c, Request{}, nil)
	if !slices.Contains(legacy, "BF_MAP_NAME="+c.MapName) || !slices.Contains(legacy, "BF_MAP_CRC64="+c.MapCRC64) {
		t.Fatal("missing default map settings")
	}
	for _, value := range legacy {
		if strings.HasPrefix(value, "BF_WEAPONS_PATH=") {
			t.Fatal("unexpected weapons path in default room")
		}
	}
}

func TestReadRoomOutput(t *testing.T) {
	// 前几行分别来自其他端口、缺少地图校验值或值为空。只接收首条有效信息，重复通知也不能堵住后面的日志。
	output := strings.NewReader("Listening on UDP 27100 | MapCRC64=1\n" +
		"Listening on UDP 2710 | 60 Hz\n" +
		"Listening on UDP 2710 | MapCRC64=  \n" +
		"Listening on UDP 2710 | MapCRC64=0xAb other fields\r\n" +
		"Listening on UDP 2710 | MapCRC64=2\n")
	ready := make(chan string, 2)
	readRoomOutput(output, "test", 2710, ready)
	if len(ready) != 1 {
		t.Fatalf("got %d readiness notifications, want 1", len(ready))
	}
	if got := <-ready; got != "0xAb" {
		t.Fatalf("unexpected map CRC64 %q", got)
	}
}

func TestDrainOversizedRoomOutput(t *testing.T) {
	// 模拟房间写出超长的一行后又打印普通日志。即使解析器不再接收新消息，也必须读到最后。
	output := strings.NewReader(strings.Repeat("x", 1<<20) + "\nmore logs\n")
	readRoomOutput(output, "test", 27100, make(chan string, 1))
	if output.Len() != 0 {
		t.Fatalf("left %d bytes unread", output.Len())
	}
}

func TestWaitReady(t *testing.T) {
	s, port := listenLoopback(t)
	cfg := Config{MapCRC64: "00000000000000ab"}
	req := Request{Port: port}
	// 用有缓冲的通道提前放入日志里读到的值，测试就不需要真的启动对局进程。
	wait := func(crc string) (string, error) {
		ready := make(chan string, 1)
		ready <- crc
		room := &Room{Done: make(chan struct{})}
		err := room.waitReady(ready, cfg, req)
		return room.MapCRC64, err
	}
	if got, err := wait("0xAb"); err != nil || got != cfg.MapCRC64 {
		t.Fatalf("ready room: crc=%q err=%v", got, err)
	}
	for _, crc := range []string{"invalid", "ac"} {
		if _, err := wait(crc); err == nil {
			t.Errorf("accepted invalid or mismatched CRC64 %q", crc)
		}
	}
	// 切到新地图后，只允许本局指定的校验值通过，旧的默认值就应该被拒绝。
	req.MapCRC64 = "0xAc"
	if got, err := wait("AC"); err != nil || got != "00000000000000ac" {
		t.Fatalf("selected map: crc=%q err=%v", got, err)
	}
	if _, err := wait(cfg.MapCRC64); err == nil {
		t.Fatal("accepted default map instead of selected map")
	}
	req.MapCRC64 = ""
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	// 就算校验值正确，房间没在监听的端口也不能发给玩家。
	if _, err := wait("ab"); err == nil {
		t.Fatal("accepted unbound port")
	}
}

func TestWaitReadyExitAndTimeout(t *testing.T) {
	// nil 通道永远收不到就绪消息，因此这里可以分别单独触发“进程已退出”和“等太久”两条路径。
	exitErr := errors.New("child exited")
	room := &Room{Done: make(chan struct{}), exitErr: exitErr}
	close(room.Done)
	if err := room.waitReady(nil, Config{}, Request{Port: 27100}); !errors.Is(err, exitErr) {
		t.Fatalf("lost exit error: %v", err)
	}
	waiting := &Room{Done: make(chan struct{})}
	if err := waiting.waitReady(nil, Config{StartupTimeout: time.Millisecond}, Request{Port: 27100}); err == nil {
		t.Fatal("missing readiness timeout")
	}
}
