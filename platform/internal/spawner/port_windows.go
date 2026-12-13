//go:build windows

// 本文件负责在 Windows 上检查 UDP 端口能否使用。Go 在编译 Windows 版本时自动选择这一份实现。
// 在五模块架构中，模块 1 的匹配器先从端口池取号，这里再核实有没有其他程序占用它。
// 开房前要找到空闲端口，收到就绪日志后则要确认同一端口已无法绑定，整个过程无需发送游戏数据。
package spawner

import (
	"context"
	"net"
	"strconv"
	"syscall"
)

// Windows 默认设置下，即使已有房间只监听本机地址 127.0.0.1，绑定所有地址也可能成功，所以这里要求独占。
func probeUDP(port int) bool {
	// Control 是绑定前执行的回调函数。在这里设置套接字（系统提供的网络收发接口）选项才来得及生效。
	lc := net.ListenConfig{Control: func(_, _ string, conn syscall.RawConn) error {
		var sockErr error
		err := conn.Control(func(fd uintptr) {
			const soExclusiveAddrUse = -5 // Windows SDK 把独占选项定义为 ~SO_REUSEADDR。
			sockErr = syscall.SetsockoptInt(syscall.Handle(fd), syscall.SOL_SOCKET, soExclusiveAddrUse, 1)
		})
		// 访问系统句柄和设置选项都可能失败。任意一步失败，就不能断定端口空闲。
		if err != nil {
			return err
		}
		return sockErr
	}}
	s, err := lc.ListenPacket(context.Background(), "udp4", net.JoinHostPort("0.0.0.0", strconv.Itoa(port)))
	if err != nil {
		return false
	}
	// 0.0.0.0 代表本机全部 IPv4 地址。探测成功马上释放占用，让真正的房间随后绑定。
	_ = s.Close()
	return true
}
