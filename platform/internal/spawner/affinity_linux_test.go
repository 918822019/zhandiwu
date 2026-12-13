//go:build linux

// 文件导读：Linux 平台独服启动器（spawner）的父进程死亡联动信号测试。
// 小白理解：Linux 上大厅启动独服子进程时，会配置 Pdeathsig=SIGKILL，确保大厅
// 意外崩溃退出时，操作系统自动清理所有孤儿独服进程，避免占用 UDP 端口。
package spawner

import (
	"os"
	"path/filepath"
	"syscall"
	"testing"
)

// 只检查准备好的命令属性，不真正运行 numactl；通过临时符号链接让未安装 numactl 的机器也能完成验证。
func TestParentDeathSignal(t *testing.T) {
	// 无 NUMA 节点信息的环境直接跳过。
	if nodes, _ := filepath.Glob("/sys/devices/system/node/node[0-9]*"); len(nodes) == 0 {
		t.Skip("当前系统没有可供房间使用的 NUMA 节点")
	}
	// 在临时目录伪造 numactl 可执行路径，专测 command() 构造出来的进程属性。
	dir := t.TempDir()
	if err := os.Symlink("/proc/self/exe", filepath.Join(dir, "numactl")); err != nil {
		t.Fatal(err)
	}
	t.Setenv("PATH", dir)
	cmd, _, err := command("room", nil)
	if err != nil {
		t.Fatal(err)
	}
	// 确认已挂载父进程退出时自动强杀子进程的内核信号。
	if cmd.SysProcAttr == nil || cmd.SysProcAttr.Pdeathsig != syscall.SIGKILL {
		t.Fatal("没有设置父进程退出时自动终止房间")
	}
}
