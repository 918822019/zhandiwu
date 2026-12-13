//go:build linux

// 本文件负责在 Linux 上检查 UDP 端口能否使用。文件名中的 linux 让 Go 只在编译 Linux 版本时选它。
// 在五模块架构中，模块 1 的匹配器先从端口池挑一个号码，再由这里询问操作系统。
// 开房前希望端口空闲，房间报到后希望端口已被占用，两次检查用的是同一个函数。
package spawner

import "net"

// 绑定就是请系统把发到这个地址和端口的数据交给我。IPv4zero（0.0.0.0）代表本机所有 IPv4 地址。
func probeUDP(port int) bool {
	c, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4zero, Port: port})
	if err != nil {
		// 可能已有别的进程在监听，也可能没有权限。两种情况都不能把这个端口当作空闲。
		return false
	}
	// 探测只反映此刻的情况。马上关闭套接字（系统提供的网络收发接口），让随后启动的房间能绑定它。
	_ = c.Close()
	return true
}
