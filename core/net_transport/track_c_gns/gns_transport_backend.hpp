#pragma once

#include "net_common.hpp"

#include <memory>

namespace bf::net {

// GNS（GameNetworkingSockets）是可选的网络库。这个文件让游戏能沿用 ITransportBackend 接口。
// 客户端 Connect → 底层连通 → 可靠发送令牌 → 服务端核验并回执 → 客户端收到确认，才可交换业务消息。
// 客户端用 0 指服务器。服务端则给每个客户端分配自己的数组下标，也从 0 开始，两端各自解释编号。
inline constexpr PeerId kGnsServerPeerId = 0;
inline constexpr size_t kGnsMaxTokenBytes = 256;
// 第一次轮询到待接入的连接后开始计时，五秒内未就绪就关闭，给其他人腾出位置。
inline constexpr uint64_t kGnsAdmissionTimeoutUs = 5'000'000;

// 由服务端提供“验票”规则，true 表示允许入场。它在 Poll 内同步执行，不能分配堆内存或再次调用传输层。
// context 是调用者提供的查验资料，服务期间要保持有效。token 只在本次回调内可读。
using GnsTokenVerifier = bool (*)(void* context, const uint8_t* token, size_t bytes) noexcept;

// 进程内各端点共用 GNS 接口和回调列表，创建、收发和销毁都要放在同一个网络线程里。
class GnsTransportBackend : public ITransportBackend {
public:
    ~GnsTransportBackend() override;
    GnsTransportBackend(const GnsTransportBackend&) = delete;
    GnsTransportBackend& operator=(const GnsTransportBackend&) = delete;

    // 用单调递增的微秒时间轮询连接事件、检查超时，并把收到的业务消息复制到预分配的收件箱。
    void Poll(uint64_t now_us) override;
    // 可靠通道适合要求按序送达的消息，快速通道适合下一步就会更新的输入和位置。
    bool Send(PeerId to_peer, NetChannel ch, const uint8_t* data, size_t len, uint64_t now_us) override;
    // 逐条取出消息。缓冲区不足时返回 false 并保留队首，已断开连接的旧包会被跳过。
    bool PopPacket(ReceivedPacket& out_meta, uint8_t* out_payload_buf, size_t buf_cap) override;
    // 这是进程级设置，其他 GNS 端点也受影响。收发各用一半往返延迟，也可设置丢包和乱序。
    void SetWeakNetConfig(const WeakNetConfig& cfg) override;
    TransportStats GetStats() const override; // 统计业务消息的流量，握手令牌不计入。

    bool IsPeerConnected(PeerId peer) const; // 对端是否通过入场检查。
    void Close(); // 断开连接、停止监听并清空收件箱。

protected:
    explicit GnsTransportBackend(bool server);
    struct Impl; // 库的句柄、连接状态和消息队列都在 .cpp 内管理。
    std::unique_ptr<Impl> impl_;
};

class GnsServerBackend final : public GnsTransportBackend {
public:
    GnsServerBackend();
    // 使用数字形式的 IPv4 或 IPv6 地址监听。端口为 0 时请系统分配，之后通过 LocalPort 读取。
    bool Listen(const char* bind_ip, uint16_t port, GnsTokenVerifier verify, void* context = nullptr);
    uint16_t LocalPort() const;
    size_t PeerCount() const;    // 只统计已通过检查的玩家。
    bool Disconnect(PeerId peer); // 主动断开指定的已入场连接。
};

class GnsClientBackend final : public GnsTransportBackend {
public:
    GnsClientBackend();
    // 复制令牌并发起连接。返回 true 后仍要持续 Poll，等 IsConnected 为真才能向 kGnsServerPeerId 发送。
    bool Connect(const char* remote_ip, uint16_t port, const uint8_t* token, size_t token_bytes);
    bool IsConnected() const;
    bool IsConnecting() const; // 包括等待入场确认的时间。失败或关闭后两个查询都返回 false。
};

} // namespace bf::net
