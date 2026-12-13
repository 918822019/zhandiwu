#pragma once

#include "dual_channel_session.hpp"

#include <memory>
#include <string_view>

namespace bf::net {

// 一台机器可以同时运行多个程序。IP 指明是哪台机器，端口让系统把包交给对应的套接字。
struct UdpEndpoint {
    std::string_view address; // 数字形式的 IPv4 或 IPv6 地址，例如 127.0.0.1 或 ::1。
    uint16_t port = 0;        // 绑定本地端口时，0 表示请系统分配。远端端口必须明确指定。
    uint32_t scope_id = 0;    // IPv6 链路本地地址还需指定网卡，普通地址保持 0。
};

// 这是使用真实 UDP 套接字的后端。UDP 自身可能丢包或乱序，双通道会话按消息用途处理。
// 发送路径为 Send → 会话加包头 → 套接字。控制消息走可靠通道，频繁更新的输入和位置走快速通道。
// 接收路径为 Poll 从套接字读包 → 按地址找到对端（peer）→ 会话处理序号和确认 → PopPacket 取出消息。
// 请在同一线程调用 Poll 和 Send。now_us 是同一个单调时钟的微秒数，调系统日期不会影响重传计时。
class NativeUdpBackend final : public ITransportBackend {
public:
    // 服务端只需绑定本地地址。客户端还要指定服务器地址，两边要用同一种 IP 版本。
    NativeUdpBackend(UdpEndpoint bind, const ServerHandshake& settings);
    NativeUdpBackend(UdpEndpoint bind, UdpEndpoint server, const ClientHandshake& settings);
    ~NativeUdpBackend() override;

    // 即使没有新输入也要定期轮询，以便推进握手、超时和重传。没有包时无需等待对端。
    void Poll(uint64_t now_us) override;
    // 返回 true 表示本端接受了发送请求。对端何时收到、是否收到，仍取决于通道和网络状况。
    bool Send(PeerId to_peer, NetChannel ch, const uint8_t* data, size_t len, uint64_t now_us) override;
    // 每次取一条，通常循环读取。缓冲区太小也会返回 false，此时消息保留在队首。
    bool PopPacket(ReceivedPacket& out_meta, uint8_t* out_payload_buf, size_t buf_cap) override;

    // 弱网测试分两个方向。服务器可同时模拟接收输入和发出快照时的延迟，无需逐台配置客户端。
    void SetInboundWeakNetConfig(const WeakNetConfig& cfg);
    void SetWeakNetConfig(const WeakNetConfig& cfg) override; // 只影响本端发出的包。
    TransportStats GetStats() const override;
    // 指定对端的累计流量包含传输包头。滚动带宽仅由上面的 GetStats 汇总计算。
    TransportStats GetPeerStats(PeerId peer) const;

    // 服务端为新加入者准备建筑状态，每个 64 位数记录一栋楼，位值 1 表示对应部件仍在。
    void SetBuildingMasks(const uint64_t* masks, size_t count);
    bool IsOpen() const;        // 本机套接字是否可用。
    uint16_t LocalPort() const; // 绑定后实际使用的本机端口。
    // 客户端默认查询服务器（编号 0），失联后返回 TimedOut。服务端按编号（1 至 64）查询，超时名额回到 Idle。
    HandshakeState State(PeerId peer = kServerPeerId) const;
    PeerId AssignedPeer() const;          // 本端的传输编号，区别于从 0 开始的玩家槽号。
    ChannelStats GetChannelStats() const; // 会话事件计数，例如重传了多少次。

private:
    // 实现持有套接字、地址表和延迟队列，调用者无需包含各平台的网络头文件。
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bf::net
