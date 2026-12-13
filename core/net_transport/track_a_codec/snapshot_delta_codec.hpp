#pragma once

#include "bitstream.hpp"
#include "net_common.hpp"

#include <array>
#include <span>

namespace bf::net {

inline constexpr float kSnapshotNearDistanceMeters = 65.0f;
inline constexpr float kSnapshotPositionStepMeters = 0.001f;
inline constexpr float kSnapshotVelocityStepMetersPerSecond = 0.01f;

// 同一份服务器状态会按接收者分别编码。receiver_slot_id 决定以谁的位置和朝向划分优先级；mask 中第 i 位对应玩家槽位 i。
struct SnapshotEncodeOptions {
    std::uint8_t receiver_slot_id = 0;
    // NetPlayerSnap 没有开火位。由服务端提供本帧刚开火的槽位。
    std::uint64_t fired_slot_mask = 0;
    // 极端帧需发多个独立数据报时，传入同一帧之前已发送槽位的并集。
    std::uint64_t already_sent_slot_mask = 0;
};

struct SnapshotDeltaInfo {
    std::uint64_t updated_slot_mask = 0;
    std::uint64_t fired_slot_mask = 0;
    std::uint64_t deferred_slot_mask = 0; // 仅编码端使用，此帧仍应发送的槽位。
    std::uint32_t baseline_server_tick = 0;
    bool has_baseline = false;
};

struct SnapshotDeltaHeader {
    std::uint32_t server_tick = 0;
    std::uint32_t ack_client_tick = 0;
    std::uint32_t building_count = 0;
    SnapshotDeltaInfo delta{};
};

// 服务器先按接收者选好更新并量化一次，再按每片剩下的空间依次取出。
// 第一片还要带特效，空间常常更小。后续片复用已经编码的槽，不必重做距离判断和量化。
class SnapshotDeltaBatch {
public:
    [[nodiscard]] bool Prepare(const NetWorldSnap* baseline, const NetWorldSnap& current,
                               const SnapshotEncodeOptions& options);
    [[nodiscard]] std::size_t Next(std::span<std::uint8_t> packet, SnapshotDeltaInfo& info);

    // 仅当从首片开始且全部发送成功后，才能把这份模拟接收端舍入结果的快照放入历史。
    [[nodiscard]] const NetWorldSnap& Reconstructed() const { return frame_; }

private:
    // 每个槽写入前由位写入器逐字节覆盖。只读优先级位图中已写好的记录。
    std::array<std::array<std::uint8_t, 48>, kMaxPlayers> slots_;
    std::array<std::size_t, kMaxPlayers> bits_;
    std::array<std::uint64_t, 3> priorities_{};
    NetWorldSnap frame_{};
    std::uint64_t fired_ = 0;
    std::uint32_t baseline_tick_ = 0;
    std::uint16_t changed_buildings_ = 0;
    bool has_baseline_ = false;
    bool write_buildings_ = false;
    bool ready_ = false;
};

// 读取器只借用网络包。Open 校验一次，调用者根据包头找基准，再由 Decode 继续读取。
// 在这两步之间必须保留原包且不能改动它。
class SnapshotDeltaReader {
public:
    [[nodiscard]] bool Open(std::span<const std::uint8_t> packet);
    [[nodiscard]] const SnapshotDeltaHeader& Header() const { return header_; }
    [[nodiscard]] bool Decode(const NetWorldSnap* baseline, NetWorldSnap& out, SnapshotDeltaInfo& info) const;

private:
    BitReader reader_{nullptr, 0};
    SnapshotDeltaHeader header_{};
    bool valid_ = false;
};

// 快照 players 是按 slot_id 标识的密集前缀，输入顺序任意，解码输出按槽位升序。
// 基准必须是双方一致的解码结果。nullptr 代表无基准，适用于初次同步。
// 成功返回 1..1199 字节。超预算时先保留生命周期和开火变化，再保留近圈，返回剩余槽位。
[[nodiscard]] std::size_t EncodeSnapshotDelta(const NetWorldSnap* baseline, const NetWorldSnap& current,
    const SnapshotEncodeOptions& options, std::span<std::uint8_t> packet, SnapshotDeltaInfo& info);

// 校验信封和校验和，再读取基准帧号，供接收端在其历史环中查找。
[[nodiscard]] bool InspectSnapshotDelta(std::span<const std::uint8_t> packet, SnapshotDeltaHeader& header);

// 只还原本数据报包含的更新，其余槽位继承基准。失败时 out 和 info 都保持原值。
[[nodiscard]] bool DecodeSnapshotDelta(std::span<const std::uint8_t> packet, const NetWorldSnap* baseline,
    NetWorldSnap& out, SnapshotDeltaInfo& info);

// 将同一帧、同一基准的另一个独立数据报合入已解码的首包。info 来自 chunk 的解码结果。
[[nodiscard]] bool MergeSnapshotChunk(NetWorldSnap& frame, const NetWorldSnap& chunk,
    const SnapshotDeltaInfo& info);

} // namespace bf::net
