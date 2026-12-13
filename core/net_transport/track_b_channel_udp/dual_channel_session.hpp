#pragma once

#include "net_common.hpp"

#include <array>

namespace bf::net {

inline constexpr PeerId kServerPeerId = 0;
inline constexpr size_t kTrackBHeaderBytes = 24;
inline constexpr size_t kTrackBMaxPayload = kMaxPacketBytes - kTrackBHeaderBytes;

struct ClientHandshake {
    uint64_t connect_token = 0;
    uint64_t map_crc64 = 0;
};

// 客户端请求里携带连接令牌和地图 CRC64（地图字节的校验值）。名单令牌只允许一个连接使用，离线后可凭原令牌回来。
struct ServerHandshake {
    uint64_t connect_token = 0;
    uint64_t map_crc64 = 0;
    std::array<uint64_t, kMaxBuildings> building_alive_masks{};
    bool roster_only = false;
    std::array<uint64_t, kMaxPlayers> slot_tokens{};
    mutable std::array<bool, kMaxPlayers> redeemed{};
};

enum class HandshakeState { Idle, Connecting, Connected, Rejected, TimedOut };
enum class HandshakeRejectReason : uint8_t { InvalidToken = 1, MapMismatch = 2 };

struct ChannelStats {
    uint64_t reliable_retransmissions = 0;
    uint64_t fast_fresh_packets = 0;
    uint64_t fast_stale_packets = 0;
    uint64_t fast_inbox_evictions = 0;
};

namespace track_b {

inline constexpr size_t kReliableWindow = 33;

enum class FrameKind : uint8_t {
    Data = 0,
    Request = static_cast<uint8_t>(WireMsgType::HandshakeReq),
    Accept = static_cast<uint8_t>(WireMsgType::HandshakeAccept),
    Reject = static_cast<uint8_t>(WireMsgType::HandshakeReject),
    BuildingSync = static_cast<uint8_t>(WireMsgType::FullBuildingSync),
    Ack = 127
};

// 解析后的包头和一段借用的数据指针。seq 是当前通道内的序号；ack、ack_bits 描述另一端可靠消息的收包情况，和世界快照的 tick 是两套编号。
struct DatagramView {
    NetChannel channel{};
    FrameKind kind{};
    uint64_t connection = 0;
    uint16_t seq = 0;
    uint16_t ack = 0;
    uint32_t ack_bits = 0;
    bool has_ack = false;
    const uint8_t* payload = nullptr;
    size_t size = 0;

    bool IsOpeningRequest() const;
};

bool DecodeDatagram(const uint8_t* bytes, size_t size, DatagramView& out);
// 名单占满时没有空闲会话可排队，也要能告知另一台机器它的令牌不可用。
std::array<uint8_t, kTrackBHeaderBytes + 2> RejectUnavailableToken(uint64_t connection);

class SessionIo {
public:
    virtual bool Emit(PeerId peer, const uint8_t* bytes, size_t size, uint64_t now_us) = 0;
    virtual bool Deliver(PeerId peer, NetChannel channel, const uint8_t* bytes, size_t size) = 0;
    virtual ChannelStats& Counters() = 0;

protected:
    ~SessionIo() = default;
};

// 为一对端点保存连接状态。可靠通道排队并重传，快速通道丢掉过期内容，但允许同一份快照的分片乱序到达。
class DualChannelSession {
public:
    void StartClient(uint64_t connection, const ClientHandshake& settings);
    void StartServer(PeerId peer, uint64_t connection, const ServerHandshake& settings);
    void Reset();

    bool Send(NetChannel ch, const uint8_t* bytes, size_t size, uint64_t now_us, SessionIo& io);
    void Receive(const DatagramView& frame, uint64_t now_us, SessionIo& io);
    void Poll(uint64_t now_us, SessionIo& io);

    // 暴露该对端当前的握手阶段，外层据此决定是否驱动会话、是否可以提交业务消息。
    HandshakeState State() const { return state_; }
    // 读取此次握手确定的传输层对端编号；这个编号与世界快照中的玩家数组下标有各自的约定。
    PeerId AssignedPeer() const { return assigned_peer_; }

private:
    struct Message {
        FrameKind kind;
        uint16_t size;
        std::array<uint8_t, kTrackBMaxPayload> bytes;
    };

    struct TxSlot {
        Message message;
        uint64_t sent_at;
        uint64_t rto;
        bool sent;
        bool acked;
    };

    struct RxSlot {
        Message message;
        bool occupied = false;
    };

    static constexpr size_t kTxCapacity = 256;

    bool Enqueue(FrameKind kind, const uint8_t* bytes, size_t size);
    bool Emit(FrameKind kind, NetChannel ch, uint16_t seq, const uint8_t* bytes, size_t size,
              uint64_t now_us, SessionIo& io);
    void ApplyAck(uint16_t ack, uint32_t bits);
    void TrackAck(uint16_t seq);
    void DrainReceived(uint64_t now_us, SessionIo& io);
    bool HandleReliable(const Message& msg, uint64_t now_us, SessionIo& io);
    void HandleRequest(const Message& msg, uint64_t now_us);
    bool AcceptFast(const DatagramView& frame);

    const ServerHandshake* server_ = nullptr;
    uint64_t connection_ = 0;
    uint64_t rejected_at_ = 0;
    PeerId peer_ = kInvalidPeerId;
    PeerId assigned_peer_ = kInvalidPeerId;
    HandshakeState state_ = HandshakeState::Idle;

    std::array<TxSlot, kTxCapacity> tx_;
    size_t tx_base_ = 0;
    size_t tx_count_ = 0;
    uint16_t tx_seq_ = 0;

    std::array<RxSlot, kReliableWindow> rx_;
    size_t rx_head_ = 0;
    uint16_t rx_next_ = 0;
    uint16_t rx_ack_ = 0;
    uint32_t rx_ack_bits_ = 0;
    bool rx_ack_valid_ = false;
    bool ack_pending_ = false;

    uint16_t fast_tx_seq_ = 0;
    uint16_t fast_rx_seq_ = 0;
    bool fast_rx_valid_ = false;
    // 一帧的各片连续编号。只保留最新帧的起始序号和已收分片位图，不另建收包队列。
    uint16_t chunk_first_seq_ = 0;
    uint16_t chunk_mask_ = 0;
    uint32_t chunk_tick_ = 0;
};

} // namespace track_b
} // namespace bf::net
