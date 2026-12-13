//go:build linux

// 本文件负责 Linux 下的 CPU 亲和性绑定，也就是限定房间进程可以在哪些 CPU 上运行。
// 在五模块架构中，这一步属于模块 1 的开房流程，房间本身不用管理整台机器的 CPU 分配。
// 平台从系统目录读出 NUMA 节点 → 轮流选一个 → 让 numactl 带着 CPU 和内存限制启动房间。
package spawner

import (
	"fmt"
	"os/exec"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync/atomic"
	"syscall"
)

// atomic 是原子操作。即使多个房间同时申请编号，加一并取出结果也能一次完成，不会互相覆盖。
var nextNode atomic.Uint64

// NUMA 节点把 CPU 和离它们较近的内存分成一组。尽量在同组里运行和分配内存，可以减少跨节点访问。
func command(bin string, args []string) (*exec.Cmd, int, error) {
	// LookPath 先找系统安装的 numactl。没有它就直接报错，避免房间在未绑定 CPU 的情况下运行。
	numactl, err := exec.LookPath("numactl")
	if err != nil {
		return nil, -1, fmt.Errorf("numactl required: %w", err)
	}
	// Linux 通过 sysfs 把硬件信息展示成目录。例如目录名 node2 末尾的 2 就是节点号。
	paths, err := filepath.Glob("/sys/devices/system/node/node[0-9]*")
	if err != nil {
		return nil, -1, fmt.Errorf("list NUMA nodes: %w", err)
	}
	var nodes []int
	for _, p := range paths {
		n, err := strconv.Atoi(strings.TrimPrefix(filepath.Base(p), "node"))
		if err == nil {
			nodes = append(nodes, n)
		}
	}
	if len(nodes) == 0 {
		return nil, -1, fmt.Errorf("no NUMA nodes discovered")
	}
	sort.Ints(nodes)
	// 例如系统只有节点 0 和 2，两次建房会依次从列表选 0、2。取余运算针对列表下标，因此并不要求系统节点号连续。
	n := nodes[(nextNode.Add(1)-1)%uint64(len(nodes))]
	// 前两个参数分别限制 CPU 和内存。后面接房间程序及原有参数，按顺序传给 numactl。
	bind := []string{fmt.Sprintf("--cpunodebind=%d", n), fmt.Sprintf("--membind=%d", n), bin}
	cmd := exec.Command(numactl, append(bind, args...)...)
	// Linux 会在启动房间的父线程退出时发送 SIGKILL。大厅崩溃后，房间也会释放端口。
	cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGKILL}
	return cmd, n, nil
}

// Linux 用父线程退出信号清理房间，不需要额外持有作业句柄。
func startPinned(cmd *exec.Cmd, node int) (int, func(), error) { return node, func() {}, cmd.Start() }
