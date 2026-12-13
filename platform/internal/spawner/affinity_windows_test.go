//go:build windows

package spawner

import (
	"fmt"
	"net"
	"os"
	"strings"
	"syscall"
	"testing"
	"time"
)

// 用测试程序自身充当临时房间。只有测试显式设置了标志的子进程才走这里，不依赖正在运行的大厅。
func TestMain(m *testing.M) {
	switch os.Getenv("BF_TEST_ROOM_ACTION") {
	case "wait":
		time.Sleep(30 * time.Second)
		os.Exit(73) // 测试自己设置的超时标记，和系统关闭作业时给出的退出码区分开。
	case "startup", "crash":
		if os.Getenv("BF_TEST_ROOM_ACTION") == "crash" {
			// 收到测试端发来的本地数据才退出，保证平台有时间检查就绪状态。
			sock, err := net.ListenPacket("udp4", "127.0.0.1:"+os.Getenv("BF_SERVER_PORT"))
			if err != nil {
				fmt.Fprintln(os.Stderr, err)
				os.Exit(2)
			}
			fmt.Printf("Listening on UDP %s | MapCRC64=ab\n", os.Getenv("BF_SERVER_PORT"))
			_ = sock.SetReadDeadline(time.Now().Add(10 * time.Second))
			_, _, _ = sock.ReadFrom(make([]byte, 1))
			_ = sock.Close()
		}
		fmt.Fprintln(os.Stderr, "测试错误", os.Getenv("BF_REPORT_TOKEN"))
		os.Exit(3)
	}
	os.Exit(m.Run())
}

// 给测试单独创建一个作业，关闭最后一个句柄模拟大厅崩溃。仅测试创建的临时进程应被系统自动终止。
func TestJobObjectClosesRoom(t *testing.T) {
	cmd, _, err := command(os.Args[0], nil)
	if err != nil {
		t.Fatal(err)
	}
	cmd.Env = append(os.Environ(), "BF_TEST_ROOM_ACTION=wait")
	job, err := newRoomJob()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := startInJob(cmd, job); err != nil {
		_ = syscall.CloseHandle(job)
		t.Fatal(err)
	}
	// 先证明房间还在运行。Windows 关闭作业时可以给子进程返回 0，不能靠“退出码非零”判断。
	handle, err := syscall.OpenProcess(syscall.SYNCHRONIZE, false, uint32(cmd.Process.Pid))
	if err != nil {
		t.Error(err)
	} else {
		if state, err := syscall.WaitForSingleObject(handle, 0); err != nil || state != syscall.WAIT_TIMEOUT {
			t.Errorf("房间在关闭作业前已退出：%d，%v", state, err)
		}
		_ = syscall.CloseHandle(handle)
	}
	done := make(chan struct{})
	go func() {
		_ = cmd.Wait()
		close(done)
	}()
	if err := syscall.CloseHandle(job); err != nil {
		t.Error(err)
	}
	select {
	case <-done:
		if cmd.ProcessState == nil || cmd.ProcessState.ExitCode() == 73 {
			t.Fatal("子进程未被作业及时回收")
		}
	case <-time.After(5 * time.Second):
		_ = cmd.Process.Kill()
		<-done
		t.Fatal("关闭作业后房间没有退出")
	}
}

// 启动时失败和就绪后崩溃走不同的返回路径。两者都要能看到标准错误输出，并隐藏凭据。
func TestRoomProcessErrors(t *testing.T) {
	for _, action := range []string{"startup", "crash"} {
		t.Run(action, func(t *testing.T) {
			t.Setenv("BF_TEST_ROOM_ACTION", action)
			sock, port := listenLoopback(t)
			_ = sock.Close()
			req := Request{Port: port, MatchID: "test", ReportToken: "testSecret"}
			// 这里只验证两条报错路径。并发编译时可能很久才能调度到子进程，给它充足的启动时间。
			room, err := Start(Config{Bin: os.Args[0], StartupTimeout: time.Minute}, req)
			if room != nil {
				defer room.Kill()
			}
			if action == "crash" {
				if err != nil {
					t.Fatal(err)
				}
				conn, errDial := net.DialUDP("udp4", nil, &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: port})
				if errDial != nil {
					t.Fatal(errDial)
				}
				_, err = conn.Write([]byte{1})
				_ = conn.Close()
				if err != nil {
					t.Fatal(err)
				}
				err = room.Err()
			}
			if err == nil || !strings.Contains(err.Error(), "测试错误") || strings.Contains(err.Error(), req.ReportToken) {
				t.Fatalf("异常诊断不正确：%v", err)
			}
		})
	}
}
