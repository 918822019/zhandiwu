#pragma once
#include <stdint.h>
#include <cstdint>
#include <stddef.h>
#include <stdbool.h>

namespace bf::net {

constexpr uint32_t kProtocolMagic      = 0x42463530u; // "BF50"
constexpr uint16_t kProtocolVersion    = 1;
constexpr size_t   kMaxPlayers         = 64;
constexpr size_t   kMaxBuildings       = 16;
constexpr size_t   kMaxPacketBytes     = 1200; // UDP MTU 安全上限防分片
constexpr uint16_t kInvalidPeerId      = 0xFFFFu;

// 快照外层的长度字段只用低 11 位。中间 4 位是从 0 开始的分片号，最高位表示后面还有片。
// 单包仍按原样写长度。传输层可据此识别同一步乱序到达的分片。
constexpr uint16_t kSnapshotLengthMask = 0x07ff;
constexpr unsigned kSnapshotChunkShift = 11;
constexpr uint16_t kSnapshotMore = 0x8000;
static_assert(kMaxPacketBytes <= kSnapshotLengthMask);

using PeerId = uint16_t;

// UDP 按数据报发送，可能丢失、重复或乱序。这里把需要按序送达的控制消息与更看重时效的输入、快照分开，避免过期数据拖慢新状态。
enum class NetChannel : uint8_t {
    ReliableOrdered = 0, // 握手、Token、MapCRC64、全图初始破坏掩码、击杀通报
    UnreliableFast  = 1  // 60Hz 量化输入包（含3帧冗余）、视野裁剪增量状态快照
};

enum class WireMsgType : uint8_t {
    HandshakeReq       = 1,
    HandshakeAccept    = 2,
    HandshakeReject    = 3,
    FullBuildingSync   = 4,
    KillFeedEvent      = 5,
    PlayerJoinLeave    = 6,
    InputCmdBundle     = 10, // UnreliableFast: 客户端 -> 服务端
    DeltaWorldSnapshot = 11  // UnreliableFast: 服务端 -> 客户端
};

// 与 sim_ffi.h 同构的网络层纯数据镜像（严禁引入任何物理引擎头文件）
// 一次固定模拟步（tick）的操作意图。client_tick 用于识别重复输入；view_interp_tick 及其插值比例记录操作发生时玩家看到的世界进度。
struct NetInputCmd {
    uint32_t client_tick;
    uint32_t view_interp_tick;
    uint16_t yaw_q16;
    uint16_t pitch_q16;
    int8_t   move_forward_q7;
    int8_t   move_right_q7;
    uint8_t  view_interp_alpha_q8;
    uint8_t  reserved_pad;
    uint16_t button_mask;
};

struct NetPlayerSnap {
    uint8_t  slot_id;
    uint8_t  active;
    uint8_t  stance;
    uint8_t  ground_status;
    uint8_t  health;
    uint8_t  anim_id;
    uint16_t anim_frame;
    uint16_t yaw_q16;
    uint16_t pitch_q16;
    float    pos[3];
    float    vel[3];
};

// server_tick 标出服务器生成状态的步号；ack_client_tick 告诉这个接收者服务器已处理到哪次输入。两者分别按各自的时间线计数。
// player_count 表示数组前部有效元素数，具体玩家用 slot_id 区分。建筑用 64 位掩码表达，位值记录相应部件是否存活。
struct NetWorldSnap {
    uint32_t      server_tick;
    uint32_t      ack_client_tick;
    uint32_t      player_count;
    NetPlayerSnap players[kMaxPlayers];
    uint32_t      building_count;
    uint64_t      building_alive_masks[kMaxBuildings];
};

struct NetKillEvent {
    uint32_t server_tick;
    uint8_t  killer_slot;
    uint8_t  victim_slot;
    uint8_t  hit_zone;    // 1=Head, 2=Torso, 3=Limb
    uint8_t  weapon_type; // 0=Primary, 1=Explosive
};

struct WeakNetConfig {
    float    rtt_ms          = 0.0f;
    float    jitter_ms       = 0.0f;
    float    drop_percent    = 0.0f;
    float    reorder_percent = 0.0f;
    uint32_t prng_seed       = 0xC0FFEE01u;
};

struct TransportStats {
    uint64_t tx_bytes_total      = 0;
    uint64_t rx_bytes_total      = 0;
    uint64_t tx_packets_total    = 0;
    uint64_t rx_packets_total    = 0;
    uint64_t dropped_sim_packets = 0;
    float    tx_kbps_rolling     = 0.0f;
    float    rx_kbps_rolling     = 0.0f;
};

struct ReceivedPacket {
    PeerId     from_peer = kInvalidPeerId;
    NetChannel channel   = NetChannel::UnreliableFast;
    uint16_t   byte_len  = 0;
};

// 上层只依赖此接口，实际收发可由原生 UDP、内存回环或 GNS 实现。调用 Poll 推进网络处理，再用 PopPacket 取出已交付的消息；now_us 使用单调时钟的微秒数。
class ITransportBackend {
public:
    virtual ~ITransportBackend() = default;
    virtual void Poll(uint64_t now_us) = 0;
    virtual bool Send(PeerId to_peer, NetChannel ch, const uint8_t* data, size_t len, uint64_t now_us) = 0;
    virtual bool PopPacket(ReceivedPacket& out_meta, uint8_t* out_payload_buf, size_t buf_cap) = 0;
    virtual void SetWeakNetConfig(const WeakNetConfig& cfg) = 0;
    virtual TransportStats GetStats() const = 0;
};

} // namespace bf::net
