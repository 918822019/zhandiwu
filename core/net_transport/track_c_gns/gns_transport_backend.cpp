#include "gns_transport_backend.hpp"

#if BF_HAS_SYSTEM_GNS
#include <steam/steamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>
#else
#include "gns_api_shim.hpp"
#endif

#include <algorithm>
#include <array>
#include <cstring>

namespace bf::net {
namespace {

constexpr size_t kReceiveBatch = 32;
constexpr size_t kMaxBatchesPerPoll = 8;
constexpr uint64_t kRateWindowUs = 1'000'000;
constexpr int kCloseNormal = 1000;
constexpr int kCloseAdmission = 1001;
constexpr int kCloseCapacity = 1002;
constexpr int kCloseTimeout = 1003;
constexpr uint8_t kAdmissionAck = 1;

enum class PeerState { Empty, Connecting, AwaitingToken, AwaitingAck, Ready };

struct Peer {
    HSteamNetConnection handle = k_HSteamNetConnection_Invalid;
    PeerState state = PeerState::Empty;
    uint64_t started_us = 0;
    bool clock_started = false;
};

struct PacketSlot {
    HSteamNetConnection connection;
    ReceivedPacket meta;
    uint8_t payload[kMaxPacketBytes];
};

// 监听端和连接端复用这三项设置，登记连接状态回调、关闭明文选项，并把底层包长设为本项目的上限。
std::array<SteamNetworkingConfigValue_t, 3> ConnectionOptions(FnSteamNetConnectionStatusChanged callback) {
    std::array<SteamNetworkingConfigValue_t, 3> options{};
    options[0].SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
                      reinterpret_cast<void*>(callback));
    options[1].SetInt32(k_ESteamNetworkingConfig_Unencrypted, 0);
    options[2].SetInt32(k_ESteamNetworkingConfig_MTU_PacketSize, static_cast<int32_t>(kMaxPacketBytes));
    return options;
}

// 把允许的弱网配置截在零与上限之间；负值及 NaN 都不满足大于零的条件，按零处理。
float ClampPositive(float value, float upper) {
    return value > 0.0f ? std::min(value, upper) : 0.0f;
}

} // namespace

struct GnsTransportBackend::Impl {
    // 先按角色预分配收件箱，服务端可跟踪多条连接，客户端只跟踪一条。进程中所有端点共用 GNS 接口，并通过链表找到应接收回调的对象。
    explicit Impl(bool server)
        : is_server(server), peer_limit(server ? kMaxPlayers : 1), capacity(server ? 256 : 64),
          packets(new PacketSlot[capacity]), next(head) {
        if (!sockets) {
            SteamNetworkingErrMsg error{};
            if (GameNetworkingSockets_Init(nullptr, error)) {
                sockets = SteamNetworkingSockets();
            }
        }
        head = this;
    }

    // 先关闭该对象持有的资源，再把它从回调链表摘除。只有最后一个端点销毁时才关闭共享的 GNS，避免其他房间正在使用的接口失效。
    ~Impl() {
        Close();
        Impl** link = &head;
        while (*link != this) {
            link = &(*link)->next;
        }
        *link = next;
        if (!head && sockets) {
            GameNetworkingSockets_Kill();
            sockets = nullptr;
        }
    }

    // GNS 只给回调一个事件。服务端用监听句柄识别事件来源，客户端用连接句柄识别；匹配到所属实例后再推进它的状态。
    static void OnConnectionStatus(SteamNetConnectionStatusChangedCallback_t* event) {
        for (Impl* owner = head; owner; owner = owner->next) {
            const bool matches = owner->is_server
                ? owner->listen && owner->listen == event->m_info.m_hListenSocket
                : owner->peers[kGnsServerPeerId].handle == event->m_hConn;
            if (matches) {
                owner->OnStatus(*event);
                return;
            }
        }
    }

    // 断开和本机故障都回收连接。服务端只在首次 Connecting 时接入，客户端则等底层进入 Connected 才发令牌，随后等应用层确认。
    void OnStatus(const SteamNetConnectionStatusChangedCallback_t& event) {
        const auto connection = event.m_hConn;
        const auto state = event.m_info.m_eState;
        const PeerId peer = FindPeer(connection);
        if (state == k_ESteamNetworkingConnectionState_ClosedByPeer ||
            state == k_ESteamNetworkingConnectionState_ProblemDetectedLocally) {
            if (peer != kInvalidPeerId) {
                ClosePeer(peer, kCloseNormal);
            } else {
                sockets->CloseConnection(connection, kCloseNormal, nullptr, false);
            }
            return;
        }
        if (is_server && state == k_ESteamNetworkingConnectionState_Connecting &&
            event.m_eOldState == k_ESteamNetworkingConnectionState_None && peer == kInvalidPeerId) {
            Accept(connection);
        } else if (!is_server && state == k_ESteamNetworkingConnectionState_Connected &&
                   peer == kGnsServerPeerId && peers[0].state == PeerState::Connecting) {
            const auto result = sockets->SendMessageToConnection(connection, token.data(),
                static_cast<uint32_t>(token_bytes), k_nSteamNetworkingSend_Reliable, nullptr);
            ClearToken();
            if (result == k_EResultOK) {
                peers[0].state = PeerState::AwaitingAck;
            } else {
                ClosePeer(0, kCloseAdmission);
            }
        }
    }

    // 给新连接找一个未占用的槽，加入统一收包的轮询组。容量满、接纳失败或加组失败都关闭连接，成功也仍须验票。
    void Accept(HSteamNetConnection connection) {
        const auto end = peers.begin() + static_cast<ptrdiff_t>(peer_limit);
        const auto free = std::find_if(peers.begin(), end, [](const Peer& peer) {
            return peer.state == PeerState::Empty;
        });
        if (free == end) {
            sockets->CloseConnection(connection, kCloseCapacity, nullptr, false);
            return;
        }
        if (sockets->AcceptConnection(connection) != k_EResultOK ||
            !sockets->SetConnectionPollGroup(connection, group)) {
            sockets->CloseConnection(connection, kCloseAdmission, nullptr, false);
            return;
        }
        *free = {connection, PeerState::AwaitingToken};
    }

    // 把库分配的连接句柄映射到本端 peers 数组下标。GNS 服务端从下标 0 起分配；原生 UDP 的客户端编号从 1 起，两套编号不能互换。
    PeerId FindPeer(HSteamNetConnection connection) const {
        for (size_t index = 0; index < peer_limit; ++index) {
            if (peers[index].handle == connection) {
                return static_cast<PeerId>(index);
            }
        }
        return kInvalidPeerId;
    }

    // 业务消息收发前同时检查编号在本端容量内和状态为 Ready。底层握手期间即使已拿到句柄，此处也会返回 false。
    bool Ready(PeerId peer) const {
        return peer < peer_limit && peers[peer].state == PeerState::Ready;
    }

    // 发送令牌后或断开时主动擦除有效字节。通过 volatile 指针逐字节写入，避免编译器因后续没有读取而略去清理。
    void ClearToken() {
        // Volatile stores retain the wipe even when this is the last use of the buffer.
        volatile uint8_t* bytes = token.data();
        for (size_t index = 0; index < token_bytes; ++index) {
            bytes[index] = 0;
        }
        token_bytes = 0;
    }

    // 将关闭原因交给 GNS，再清空该玩家的槽位。重新连接的人即使分到了同一下标，也会使用新的底层连接句柄。
    void ClosePeer(PeerId peer, int reason) {
        sockets->CloseConnection(peers[peer].handle, reason, nullptr, false);
        peers[peer] = {};
        if (!is_server) {
            ClearToken();
        }
    }

    // 按连接、监听套接字、轮询组的顺序清理，最后丢弃排队中的旧包。显式 Close 和析构都会走同一路径。
    void Close() {
        for (size_t index = 0; index < peer_limit; ++index) {
            if (peers[index].state != PeerState::Empty) {
                ClosePeer(static_cast<PeerId>(index), kCloseNormal);
            }
        }
        if (listen) {
            sockets->CloseListenSocket(listen);
            listen = k_HSteamListenSocket_Invalid;
            local_port = 0;
        }
        if (group) {
            sockets->DestroyPollGroup(group);
            group = k_HSteamNetPollGroup_Invalid;
        }
        front = queued = 0;
    }

    // 第一次轮询到未入场的连接时开始计时，满五秒仍未 Ready 就关闭。已入场的玩家不会因这个接入计时器被踢出。
    void ExpirePending(uint64_t now_us) {
        for (size_t index = 0; index < peer_limit; ++index) {
            auto& peer = peers[index];
            if (peer.state == PeerState::Empty || peer.state == PeerState::Ready) {
                continue;
            }
            if (!peer.clock_started) {
                peer.started_us = now_us;
                peer.clock_started = true;
            } else if (now_us - peer.started_us >= kGnsAdmissionTimeoutUs) {
                ClosePeer(static_cast<PeerId>(index), kCloseTimeout);
            }
        }
    }

    // 服务端校验来自新连接的令牌并发送可靠确认，客户端收到确认后才进入 Ready。接入超时由 Poll 调用的 ExpirePending 回收。
    void HandleAdmission(PeerId peer, const SteamNetworkingMessage_t& message, bool reliable) {
        if (!reliable) {
            return;
        }
        auto& entry = peers[peer];
        const auto* data = static_cast<const uint8_t*>(message.m_pData);
        if (entry.state == PeerState::AwaitingToken && data && message.m_cbSize > 0 &&
            static_cast<size_t>(message.m_cbSize) <= kGnsMaxTokenBytes &&
            verifier(verifier_context, data, static_cast<size_t>(message.m_cbSize))) {
            if (sockets->SendMessageToConnection(entry.handle, &kAdmissionAck, sizeof(kAdmissionAck),
                                                k_nSteamNetworkingSend_Reliable, nullptr) == k_EResultOK) {
                entry.state = PeerState::Ready;
                return;
            }
        } else if (entry.state == PeerState::AwaitingAck && data && message.m_cbSize == 1 &&
                   data[0] == kAdmissionAck) {
            entry.state = PeerState::Ready;
            return;
        }
        ClosePeer(peer, kCloseAdmission);
    }

    // 还在验票的连接只交给 HandleAdmission。其余合法消息在 GNS 释放原始缓冲前被复制入队，保留来源句柄供出队时复核。
    void Receive(const SteamNetworkingMessage_t& message) {
        const PeerId peer = FindPeer(message.m_conn);
        if (peer == kInvalidPeerId) {
            return;
        }
        const bool reliable = (message.m_nFlags & k_nSteamNetworkingSend_Reliable) != 0;
        if (!Ready(peer)) {
            HandleAdmission(peer, message, reliable);
            return;
        }
        if (!message.m_pData || message.m_cbSize <= 0 ||
            static_cast<size_t>(message.m_cbSize) > kMaxPacketBytes) {
            return;
        }
        auto& slot = packets[(front + queued) % capacity];
        slot.connection = message.m_conn;
        slot.meta = {peer, reliable ? NetChannel::ReliableOrdered : NetChannel::UnreliableFast,
                     static_cast<uint16_t>(message.m_cbSize)};
        std::memcpy(slot.payload, message.m_pData, slot.meta.byte_len);
        ++queued;
        ++stats.rx_packets_total;
        stats.rx_bytes_total += slot.meta.byte_len;
    }

    // 使环形收件箱跳过当前队首，同时减少有效条数。调用前须有待处理消息，字节缓冲留给以后复用。
    void PopFront() {
        front = (front + 1) % capacity;
        --queued;
    }

    // 从队首剔除仍标着旧连接句柄的包。仅比较槽位下标不足以区分刚离开的人和随后进入同槽的人。
    void PruneClosedPackets() {
        while (queued) {
            const auto& slot = packets[front];
            if (peers[slot.meta.from_peer].handle == slot.connection) {
                break;
            }
            PopFront();
        }
    }

    // 累计字节数不会清零。至少间隔一秒才取两次计数的差，按实际经过的微秒换算成每秒千比特；短间隔查询沿用上次速率。
    void UpdateRates(uint64_t now_us) {
        if (!rate_clock_started) {
            rate_clock_started = true;
            rate_since_us = now_us;
        }
        const uint64_t elapsed = now_us - rate_since_us;
        if (elapsed >= kRateWindowUs) {
            const float scale = 8000.0f / static_cast<float>(elapsed);
            stats.tx_kbps_rolling = static_cast<float>(stats.tx_bytes_total - last_tx_bytes) * scale;
            stats.rx_kbps_rolling = static_cast<float>(stats.rx_bytes_total - last_rx_bytes) * scale;
            last_tx_bytes = stats.tx_bytes_total;
            last_rx_bytes = stats.rx_bytes_total;
            rate_since_us = now_us;
        }
    }

    const bool is_server;
    const size_t peer_limit;
    const size_t capacity;
    std::unique_ptr<PacketSlot[]> packets;
    Impl* next;
    std::array<Peer, kMaxPlayers> peers{};
    HSteamListenSocket listen = k_HSteamListenSocket_Invalid;
    HSteamNetPollGroup group = k_HSteamNetPollGroup_Invalid;
    uint16_t local_port = 0;
    GnsTokenVerifier verifier = nullptr;
    void* verifier_context = nullptr;
    std::array<uint8_t, kGnsMaxTokenBytes> token{};
    size_t token_bytes = 0;
    size_t front = 0;
    size_t queued = 0;
    TransportStats stats{};
    uint64_t rate_since_us = 0;
    uint64_t last_tx_bytes = 0;
    uint64_t last_rx_bytes = 0;
    bool rate_clock_started = false;
    static inline Impl* head = nullptr;
    static inline ISteamNetworkingSockets* sockets = nullptr;
};

// 把角色传入内部实现，决定允许几个对端以及预留多少收件槽；监听或拨号还需调用相应入口。
GnsTransportBackend::GnsTransportBackend(bool server) : impl_(std::make_unique<Impl>(server)) {}
GnsTransportBackend::~GnsTransportBackend() = default;

// 先处理连接回调和超时，再分批取消息并释放每个 GNS 消息对象。每轮限制批次数和本地收件箱占用，避免突发流量耗尽本轮时间。
void GnsTransportBackend::Poll(uint64_t now_us) {
    auto& state = *impl_;
    if (!state.sockets) {
        return;
    }
    state.sockets->RunCallbacks();
    state.ExpirePending(now_us);
    state.PruneClosedPackets();
    SteamNetworkingMessage_t* batch[kReceiveBatch];
    for (size_t iteration = 0; iteration < kMaxBatchesPerPoll && state.queued < state.capacity; ++iteration) {
        const int limit = static_cast<int>(std::min(kReceiveBatch, state.capacity - state.queued));
        int count = 0;
        if (state.group) {
            count = state.sockets->ReceiveMessagesOnPollGroup(state.group, batch, limit);
        } else if (state.peers[0].handle) {
            count = state.sockets->ReceiveMessagesOnConnection(state.peers[0].handle, batch, limit);
        }
        for (int index = 0; index < count; ++index) {
            state.Receive(*batch[index]);
            batch[index]->Release();
        }
        if (count < limit) {
            break;
        }
    }
    state.UpdateRates(now_us);
}

// 把游戏侧的通道枚举换成 GNS 发送选项。只有已验票、非空且未超长的消息才交给库，成功后统计的是业务字节数。
bool GnsTransportBackend::Send(PeerId to_peer, NetChannel ch, const uint8_t* data, size_t len, uint64_t) {
    auto& state = *impl_;
    if (!state.Ready(to_peer) || !data || len == 0 || len > kMaxPacketBytes) {
        return false;
    }
    int flags;
    switch (ch) {
    case NetChannel::ReliableOrdered: flags = k_nSteamNetworkingSend_Reliable; break;
    case NetChannel::UnreliableFast: flags = k_nSteamNetworkingSend_UnreliableNoDelay; break;
    default: return false;
    }
    if (state.sockets->SendMessageToConnection(state.peers[to_peer].handle, data,
            static_cast<uint32_t>(len), flags, nullptr) != k_EResultOK) {
        return false;
    }
    ++state.stats.tx_packets_total;
    state.stats.tx_bytes_total += len;
    return true;
}

// 调用者提供缓冲容量。能够完整复制时才移除队首并填入来源等元数据；空间不足时保留消息，调用者可换大缓冲重试。
bool GnsTransportBackend::PopPacket(ReceivedPacket& out_meta, uint8_t* out_payload_buf, size_t buf_cap) {
    auto& state = *impl_;
    state.PruneClosedPackets();
    if (!state.queued || !out_payload_buf) {
        return false;
    }
    const auto& slot = state.packets[state.front];
    if (buf_cap < slot.meta.byte_len) {
        return false;
    }
    out_meta = slot.meta;
    std::memcpy(out_payload_buf, slot.payload, slot.meta.byte_len);
    state.PopFront();
    return true;
}

// 这里的弱网开关是 GNS 进程级设置，收、发各施加一半的往返延时。测试多个端点时应考虑它们会共享此配置。
void GnsTransportBackend::SetWeakNetConfig(const WeakNetConfig& cfg) {
    if (!impl_->sockets) {
        return;
    }
    auto* utils = SteamNetworkingUtils();
    const float lag = ClampPositive(cfg.rtt_ms, 300.0f) * 0.5f;
    const float loss = ClampPositive(cfg.drop_percent, 100.0f);
    const float reorder = ClampPositive(cfg.reorder_percent, 100.0f);
    utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketLag_Send, lag);
    utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketLag_Recv, lag);
    utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketLoss_Send, loss);
    utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketLoss_Recv, loss);
    utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketReorder_Send, reorder);
    utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketReorder_Recv, reorder);
}

// 返回当前后端已记录的传输统计副本，外部显示数据时不会持有对内部计数器的可写引用。
TransportStats GnsTransportBackend::GetStats() const { return impl_->stats; }
// 按传输编号检查对端是否已到 Ready，只有建立底层连接并完成入场流程后才可收发普通业务消息。
bool GnsTransportBackend::IsPeerConnected(PeerId peer) const { return impl_->Ready(peer); }
// 主动关闭本端持有的连接和监听资源并清空排队状态，避免旧会话数据留到下一次连接。
void GnsTransportBackend::Close() { impl_->Close(); }

// 建立服务端角色的状态与收件箱；真正分配监听端口和登记验票回调发生在 Listen。
GnsServerBackend::GnsServerBackend() : GnsTransportBackend(true) {}

// 先建轮询组，再创建监听套接字并读取实际端口（端口 0 表示由系统选择）。失败撤销已创建资源，成功后保存验票函数及其上下文。
bool GnsServerBackend::Listen(const char* bind_ip, uint16_t port, GnsTokenVerifier verify, void* context) {
    auto& state = *impl_;
    SteamNetworkingIPAddr address{};
    if (!state.sockets || state.listen || !verify || !bind_ip || !address.ParseString(bind_ip)) {
        return false;
    }
    address.m_port = port;
    state.group = state.sockets->CreatePollGroup();
    if (!state.group) {
        return false;
    }
    const auto options = ConnectionOptions(&Impl::OnConnectionStatus);
    state.listen = state.sockets->CreateListenSocketIP(address, static_cast<int>(options.size()), options.data());
    if (!state.listen || !state.sockets->GetListenSocketAddress(state.listen, &address)) {
        state.Close();
        return false;
    }
    state.local_port = address.m_port;
    state.verifier = verify;
    state.verifier_context = context;
    return true;
}

// 返回 Listen 成功后记录的实际端口，绑定端口 0 时由系统分配，关闭监听后这里会回到零。
uint16_t GnsServerBackend::LocalPort() const { return impl_->local_port; }

// 只统计通过验票的 Ready 槽。监听已收到但令牌仍待检查的连接不会使在线人数增加。
size_t GnsServerBackend::PeerCount() const {
    return static_cast<size_t>(std::count_if(impl_->peers.begin(), impl_->peers.end(), [](const Peer& peer) {
        return peer.state == PeerState::Ready;
    }));
}

// 供上层主动断开已入场的玩家。无效编号或尚未通过验票返回 false，底层关闭与槽位清理统一交给 ClosePeer。
bool GnsServerBackend::Disconnect(PeerId peer) {
    if (!impl_->Ready(peer)) {
        return false;
    }
    impl_->ClosePeer(peer, kCloseNormal);
    return true;
}

// 建立只面向一台服务器的客户端后端，构造本身不会拨号，目标地址和令牌稍后交给 Connect。
GnsClientBackend::GnsClientBackend() : GnsTransportBackend(false) {}

// 先校验远端地址和令牌长度，再请求底层建立连接。令牌复制在客户端对象内，调用者可释放原数组；返回 true 仅代表已发起连接。
bool GnsClientBackend::Connect(const char* remote_ip, uint16_t port, const uint8_t* token, size_t token_bytes) {
    auto& state = *impl_;
    SteamNetworkingIPAddr address{};
    if (!state.sockets || state.peers[0].handle || !remote_ip || port == 0 ||
        !token || token_bytes == 0 || token_bytes > kGnsMaxTokenBytes || !address.ParseString(remote_ip)) {
        return false;
    }
    address.m_port = port;
    const auto options = ConnectionOptions(&Impl::OnConnectionStatus);
    const auto connection = state.sockets->ConnectByIPAddress(address, static_cast<int>(options.size()), options.data());
    if (!connection) {
        return false;
    }
    std::memcpy(state.token.data(), token, token_bytes);
    state.token_bytes = token_bytes;
    state.peers[0] = {connection, PeerState::Connecting};
    return true;
}

// 两种查询分别表示已通过验票、或已创建连接但仍在等待。失败后句柄被清空，两项都为假。
bool GnsClientBackend::IsConnected() const { return IsPeerConnected(kGnsServerPeerId); }
// 已有底层连接句柄但未到业务就绪阶段时返回 true，界面可据此显示连接中。
bool GnsClientBackend::IsConnecting() const {
    return impl_->peers[0].handle && !IsConnected();
}

} // namespace bf::net
