#pragma once

#include "dual_channel_session.hpp"

#include <memory>

namespace bf::net {

// 回环测试把网络放在一个进程的内存里，省去真实端口和等待时间。先创建一份共享网络
// （下文称为 fabric），再用它构造一个服务端和最多 64 个客户端。不同 fabric 之间互不连通。
// 数据流为发送端 Send → 弱网模型决定丢弃或何时送达 → 共享队列 → 接收端 Poll → PopPacket。
class WeakNetLoopback {
public:
    WeakNetLoopback();
    ~WeakNetLoopback();
    WeakNetLoopback(const WeakNetLoopback&) = delete;
    WeakNetLoopback& operator=(const WeakNetLoopback&) = delete;

private:
    friend class WeakNetLoopbackBackend;
    class Impl;
    // 端点也持有共享指针。最后一个使用者离开时才释放端点表和待投递的数据报。
    std::shared_ptr<Impl> impl_;
};

// 每个对象代表一端，在同一线程用相同的模拟时间依次轮询各端。now_us 用微秒表示，只能向前走。
// 例如两端都设置往返延迟 100 毫秒且没有抖动，那么单程延迟为 50 毫秒。
// 在 0 微秒发出的包，接收端要在 50000 微秒或之后调用 Poll 才能处理。
class WeakNetLoopbackBackend final : public ITransportBackend {
public:
    // 服务端占用编号 0。客户端取 1 到 64 之间的首个空位。重复创建服务端或没有空位时 IsOpen 为假。
    WeakNetLoopbackBackend(WeakNetLoopback& fabric, const ServerHandshake& settings);
    WeakNetLoopbackBackend(WeakNetLoopback& fabric, const ClientHandshake& settings);
    ~WeakNetLoopbackBackend() override;

    void Poll(uint64_t now_us) override; // 投递到期包，再推进握手和可靠通道的重传。
    // true 表示已接受，模拟丢包也算接受。目标不存在或延迟队列已满时发送失败。
    bool Send(PeerId to_peer, NetChannel ch, const uint8_t* data, size_t len, uint64_t now_us) override;
    // 取一条完整消息，out_meta 记录来源、通道和字节数。缓冲区太小时保留该消息。
    bool PopPacket(ReceivedPacket& out_meta, uint8_t* out_payload_buf, size_t buf_cap) override;
    // 只改本端发出方向。固定种子、发送顺序和轮询时间，可以重现相同的丢包和乱序。
    void SetWeakNetConfig(const WeakNetConfig& cfg) override;
    TransportStats GetStats() const override; // 本端合计流量和最近一秒的带宽。
    // 指定对端的累计包数和字节数，包含传输包头，不单独计算滚动带宽。
    TransportStats GetPeerStats(PeerId peer) const;

    // 服务端用建筑存活位图初始化新玩家，便于测试中途加入时能否看到已发生的变化。
    void SetBuildingMasks(const uint64_t* masks, size_t count);
    bool IsOpen() const; // 只检查本端登记是否成功，握手进度要看 State。
    HandshakeState State(PeerId peer = kServerPeerId) const;
    PeerId AssignedPeer() const;          // 本端的传输编号，未获分配时为 kInvalidPeerId。
    ChannelStats GetChannelStats() const; // 检查重传、快速队列淘汰旧消息等事件。

private:
    // 每端独有自己的会话和弱网参数。端点销毁时会注销，旧连接的在途包不会交给新连接。
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bf::net
