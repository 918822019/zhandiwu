#include "snapshot_delta_codec.hpp"
#include "angle_math.hpp"
#include "packet_format.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <bit>
#include <cmath>
#include <limits>
#include <numbers>

namespace bf::net {
namespace {

static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
static_assert(kMaxPlayers == 64 && kMaxBuildings == 16);
// 位图使稀疏快照也能按槽号顺序遍历。第 i 位为 0 时槽 i 没有记录。
struct PlayerIndex {
    std::array<const NetPlayerSnap*, kMaxPlayers> entries{};
    std::uint64_t present = 0;
    const NetPlayerSnap* operator[](std::size_t slot) const { return entries[slot]; }
};

// 一个 64 位掩码对应最多 64 个槽。调用者传入 0 到 63 的槽号，结果仅相应位为一。
constexpr std::uint64_t SlotBit(std::size_t slot) { return UINT64_C(1) << slot; }

enum Field : unsigned {
    Stance = 1u << 0, Health = 1u << 1, Anim = 1u << 2, AnimFrame = 1u << 3,
    Yaw = 1u << 4, Pitch = 1u << 5, Position = 1u << 6, Velocity = 1u << 7
};
constexpr unsigned kRoutineMotion = AnimFrame | Yaw | Position | Velocity;

// 先检查槽号和枚举、血量的范围，再检查三个坐标轴上的位置与速度都是有限数，防止后续量化把异常值当成正常状态。
bool ValidPlayer(const NetPlayerSnap& player) {
    if (player.slot_id >= kMaxPlayers || player.active > 1 || player.stance > 1 ||
        player.ground_status > 3 || player.health > 100) {
        return false;
    }
    for (std::size_t axis = 0; axis < 3; ++axis) {
        if (!std::isfinite(player.pos[axis]) || !std::isfinite(player.vel[axis])) {
            return false;
        }
    }
    return true;
}

// 把密集玩家数组整理成“槽号到记录指针”的索引，方便比较两个快照中的同一人。允许玩家数组顺序不同，但同槽出现两条记录会失败。
bool IndexPlayers(const NetWorldSnap* snapshot, PlayerIndex& players) {
    if (snapshot == nullptr) {
        return true;
    }
    if (snapshot->player_count > kMaxPlayers || snapshot->building_count > kMaxBuildings) {
        return false;
    }
    for (std::size_t i = 0; i < snapshot->player_count; ++i) {
        const auto& player = snapshot->players[i];
        if (!ValidPlayer(player) || players[player.slot_id] != nullptr) {
            return false;
        }
        players.entries[player.slot_id] = &player;
        players.present |= SlotBit(player.slot_id);
    }
    return true;
}

// AOI 表示接收者此刻更关心的范围。这里把周围 65 米和视线前方的锥形区域都列入高频更新范围，前方锥形区域不受 65 米距离限制。
struct Aoi {
    const NetPlayerSnap* receiver = nullptr;
    std::array<double, 3> forward{};
};

// 把接收者的量化角度换成弧度，计算朝向的单位向量，为后续按视锥分配更新频率做准备。缺少接收者记录时保留空指针。
Aoi MakeAoi(const NetPlayerSnap* receiver) {
    Aoi aoi{.receiver = receiver};
    if (receiver != nullptr) {
        constexpr double q16_radians = 2.0 * std::numbers::pi_v<double> / 65536.0;
        const double yaw = receiver->yaw_q16 * q16_radians;
        const double pitch = std::int16_t(receiver->pitch_q16) * q16_radians;
        const double horizontal = detail::AngleCos(pitch);
        aoi.forward = {detail::AngleSin(yaw) * horizontal, detail::AngleSin(pitch), detail::AngleCos(yaw) * horizontal};
    }
    return aoi;
}

// 对每个候选玩家算与接收者的距离和相对视线方向。没有可用相机位置时都当作近处，避免初次同步因缺少参照而跳过更新。
bool IsNear(const Aoi& aoi, const NetPlayerSnap& target) {
    if (aoi.receiver == nullptr) {
        return true;
    }
    const double x = double(target.pos[0]) - aoi.receiver->pos[0];
    const double y = double(target.pos[1]) - aoi.receiver->pos[1];
    const double z = double(target.pos[2]) - aoi.receiver->pos[2];
    const double distance_squared = x * x + y * y + z * z;
    constexpr double near_squared = double(kSnapshotNearDistanceMeters) * kSnapshotNearDistanceMeters;
    if (distance_squared <= near_squared) return true;
    // 只有远处目标需要判断前向半角 30 度，比较平方以避免逐槽位开方。
    const double facing = x * aoi.forward[0] + y * aoi.forward[1] + z * aoi.forward[2];
    return facing > 0.0 && facing * facing >= 0.75 * distance_squared;
}

// 出现或移除、激活状态改变、血量跨过零点以及本步开火优先。血量从 90 变成 80 仍是普通变化，可按原优先级发送。
bool IsUrgent(const NetPlayerSnap* older, const NetPlayerSnap* current, bool fired) {
    if (older == nullptr || current == nullptr) {
        return older != current;
    }
    return fired || older->active != current->active || (older->health == 0) != (current->health == 0);
}

// 位置或速度超出紧凑编码范围时，用完整 32 位浮点位型兜底；对应的 ReadFloat 还原原位型，避免强制截断。
bool WriteFloat(BitWriter& writer, float value) {
    return writer.WriteBits(std::bit_cast<std::uint32_t>(value), 32);
}

// 与 WriteFloat 对称，把线上 32 位原样解释为浮点数；直接做整数到浮点数的数值转换会得到另一位置或速度。
float ReadFloat(BitReader& reader) {
    return std::bit_cast<float>(std::uint32_t(reader.ReadBits(32)));
}

// 16 位字段发生回绕仍可传短差值。例如 65535 变 0 的差是 +1；差值装不下规定的有符号位宽时，写标志并改用完整新值。
bool WriteWrapped(BitWriter& writer, std::uint16_t current, std::uint16_t base, std::uint32_t bits) {
    const auto delta = std::int16_t(std::uint16_t(current - base));
    const auto limit = 1 << (bits - 1);
    const bool small = delta >= -limit && delta < limit;
    return writer.WriteBool(small) &&
           (small ? writer.WriteSignedBits(delta, bits) : writer.WriteBits(current, 16));
}

// 读取格式位后决定与基准相加还是直接读 16 位新值；最后保留低 16 位，因而跨越 65535 回到 0 与写端一致。
std::uint16_t ReadWrapped(BitReader& reader, std::uint16_t base, std::uint32_t bits) {
    if (reader.ReadBool()) {
        return std::uint16_t(base + reader.ReadSignedBits(bits));
    }
    return std::uint16_t(reader.ReadBits(16));
}

// 动画帧常常随模拟步号等速增长。如果新值恰好是基准加经过的步数，一个标志位就足够还原，否则用有回绕的差量编码。
bool WriteAnimationFrame(BitWriter& writer, std::uint16_t value, std::uint16_t base, std::uint32_t elapsed) {
    const bool predicted = value == std::uint16_t(base + elapsed);
    return writer.WriteBool(predicted) && (predicted || WriteWrapped(writer, value, base, 5));
}

// 若编码器标明动画按时间正常前进，用基准帧号加步数还原；其余情况按 5 位短差值或完整帧号解码。
std::uint16_t ReadAnimationFrame(BitReader& reader, std::uint16_t base, std::uint32_t elapsed) {
    return reader.ReadBool() ? std::uint16_t(base + elapsed) : ReadWrapped(reader, base, 5);
}

// 角度在 16 位圆周内循环。优先尝试“每步转量乘以间隔”，其次试短差值，更大的变化直接传绝对角。读取端依相同标志恢复，所有分支保留原量化角。
bool WriteAngle(BitWriter& writer, std::uint16_t value, std::uint16_t base, std::uint32_t elapsed) {
    const auto delta = std::int16_t(std::uint16_t(value - base));
    const auto ticks = std::int64_t(elapsed);
    const auto per_tick = ticks > 0 ? delta / ticks : 0;
    const bool steady = ticks > 0 && delta == per_tick * ticks && per_tick >= -32 && per_tick <= 31;
    if (steady) {
        return writer.WriteBool(true) && writer.WriteSignedBits(per_tick, 6);
    }
    const bool small = delta >= -32 && delta <= 31;
    if (small) {
        return writer.WriteBits(2, 2) && writer.WriteSignedBits(delta, 6);
    }
    const bool medium = delta >= -128 && delta <= 127;
    return writer.WriteBits(medium ? 4 : 0, 3) &&
           (medium ? writer.WriteSignedBits(delta, 8) : writer.WriteBits(value, 16));
}

// 逐位读取模式标志。匀速模式必须使用包头对应的步数间隔还原总转角；其他模式只用短差值或直接采用新绝对角。
std::uint16_t ReadAngle(BitReader& reader, std::uint16_t base, std::uint32_t elapsed) {
    if (reader.ReadBool()) {
        return std::uint16_t(std::int64_t(base) + reader.ReadSignedBits(6) * elapsed);
    }
    if (reader.ReadBool()) {
        return std::uint16_t(base + reader.ReadSignedBits(6));
    }
    return reader.ReadBool() ? std::uint16_t(base + reader.ReadSignedBits(8)) :
                               std::uint16_t(reader.ReadBits(16));
}

double PredictVelocity(float base_velocity, float base_position, float reconstructed_position,
                       std::uint32_t elapsed) {
    // 匀加速条件下 v1 = 2*(p1-p0)/dt - v0。发送端使用接收端会还原的 p1。
    return 120.0 * (double(reconstructed_position) - base_position) / double(elapsed) - base_velocity;
}

// 发包与收包必须按相同顺序舍入。从整数恢复浮点能避免把 -0.0 当作有符号整数传递。
float RestorePosition(float base, std::int64_t millimeters) {
    return float(double(base) + double(millimeters) * 0.001);
}

float RestoreVelocity(double base, std::int64_t delta) {
    return float(base + double(delta) * 0.01);
}

// 先试相对推算速度的微小残差，再试比基准速度多了多少；都装不下时退回量化的绝对速度或完整浮点。这些档位是为了让小变化少占位。
bool WriteVelocity(BitWriter& writer, float current, float base, bool predict, double estimate,
                   float& restored) {
    if (predict) {
        const double residual = std::round((double(current) - estimate) * 100.0);
        const bool small = residual >= -4.0 && residual <= 3.0;
        if (!writer.WriteBool(small)) {
            return false;
        }
        if (small) {
            restored = RestoreVelocity(estimate, std::int64_t(residual));
            return writer.WriteSignedBits(std::int64_t(residual), 3);
        }
    }
    const double delta = std::round((double(current) - base) * 100.0);
    if (delta >= -128.0 && delta <= 127.0) {
        const bool small = delta >= -32.0 && delta <= 31.0;
        restored = RestoreVelocity(base, std::int64_t(delta));
        return writer.WriteBits(small ? 0u : 1u, 2) && writer.WriteSignedBits(std::int64_t(delta), small ? 6u : 8u);
    }
    const double absolute = std::round(double(current) * 100.0);
    const bool compact = absolute >= -32768.0 && absolute <= 32767.0;
    restored = compact ? RestoreVelocity(0.0, std::int64_t(absolute)) : current;
    return writer.WriteBits(compact ? 2 : 3, 2) &&
           (compact ? writer.WriteSignedBits(std::int64_t(absolute), 16) : WriteFloat(writer, current));
}

// 接收方依标志选择加残差、加相对速度差或读取绝对速度。残差单位为 0.01 米/秒，数值或缓冲越界就返回失败。
bool ReadVelocity(BitReader& reader, float& velocity, bool predict, double estimate) {
    if (predict && reader.ReadBool()) {
        const double corrected = estimate + double(reader.ReadSignedBits(3)) * 0.01;
        constexpr double limit = std::numeric_limits<float>::max();
        if (reader.Overflow() || corrected < -limit || corrected > limit) {
            return false;
        }
        velocity = float(corrected);
        return true;
    }
    const auto mode = reader.ReadBits(2);
    if (mode < 2) {
        velocity = RestoreVelocity(velocity, reader.ReadSignedBits(mode == 0 ? 6 : 8));
    } else {
        velocity = mode == 2 ? RestoreVelocity(0.0, reader.ReadSignedBits(16)) : ReadFloat(reader);
    }
    return !reader.Overflow();
}

// 先在小缓冲区编码一名玩家与基准的差异，得到实际占用位数。字段标志说明本包带了什么，其他字段可以从双方相同的基准帧继承。
bool EncodeSlot(const NetPlayerSnap* older, const NetPlayerSnap* current, bool fired,
                std::uint32_t elapsed, std::span<std::uint8_t> bytes, std::size_t& bits, NetPlayerSnap& restored) {
    BitWriter writer(bytes.data(), bytes.size());
    // 当前槽为空时只写一个“不存在”标志；收到这一位后，解码器就能移除旧玩家，无需为它写血量和位置。
    if (current == nullptr) {
        if (!writer.WriteBool(false)) {
            return false;
        }
        bits = writer.BitsWritten();
        return true;
    }
    // 非浮点字段写入和读出都无损。坐标和速度按下面的量化分支修正为接收者真正看见的值。
    restored = *current;
    constexpr NetPlayerSnap zero{};
    const auto& base = older != nullptr ? *older : zero;
    std::array<std::int64_t, 3> millimeters{};
    unsigned velocity_axes = older == nullptr ? 7u : 0u;
    bool position_changed = older == nullptr;
    bool position_fits = older != nullptr;
    for (std::size_t axis = 0; older != nullptr && axis < 3; ++axis) {
        // 坐标单位是米。若基准为 1.0000 米、现值为 1.0124 米，差量四舍五入为 12 毫米，对端还原约 1.012 米。若任一轴超出短编码范围，则三轴都改传浮点绝对位置。
        const double displacement = double(current->pos[axis]) - base.pos[axis];
        if (position_fits) {
            position_fits = displacement >= -4.095 && displacement <= 4.095;
            if (position_fits) {
                millimeters[axis] = std::int64_t(std::round(displacement * 1000.0));
                position_changed |= millimeters[axis] != 0;
            } else {
                position_changed = true;
            }
        }
        // 速度变化不足半个量化单位时，接收者继续用旧值。恰好一半时仍向远离零的方向舍入。
        if (std::abs((double(current->vel[axis]) - base.vel[axis]) * 100.0) >= 0.5) {
            velocity_axes |= 1u << axis;
        } else {
            restored.vel[axis] = base.vel[axis];
        }
    }
    if (!position_changed) std::copy_n(base.pos, 3, restored.pos);
    // 首次出现的玩家没有可继承的旧值，八组字段全部标记。若已有玩家的字段都没变且本步没有开火，这个槽不必占用包内空间。
    unsigned flags = older == nullptr ? 0xffu : 0u;
    if (current->active != base.active || current->stance != base.stance ||
        current->ground_status != base.ground_status) {
        flags |= Stance;
    }
    if (current->health != base.health)       { flags |= Health; }
    if (current->anim_id != base.anim_id)     { flags |= Anim; }
    if (current->anim_frame != base.anim_frame) { flags |= AnimFrame; }
    if (current->yaw_q16 != base.yaw_q16)    { flags |= Yaw; }
    if (current->pitch_q16 != base.pitch_q16) { flags |= Pitch; }
    if (position_changed)                   { flags |= Position; }
    if (velocity_axes != 0)                 { flags |= Velocity; }
    if (flags == 0 && !fired) {
        bits = 0;
        return true;
    }

    // 经常一起变化的移动字段共用一个短标志，只另报俯仰角是否变化；其余组合写完整八位，解码端据此决定接下来要读哪些字段。
    const bool routine = (flags & ~Pitch) == kRoutineMotion;
    if (!writer.WriteBool(true) || !writer.WriteBool(fired) || !writer.WriteBool(routine) ||
        !(routine ? writer.WriteBool((flags & Pitch) != 0) : writer.WriteBits(flags, 8))) {
        return false;
    }
    const auto posture = current->active | (current->stance << 1) | (current->ground_status << 2);
    if (((flags & Stance) != 0 && !writer.WriteBits(posture, 4)) ||
        ((flags & Health) != 0 && !writer.WriteBits(current->health, 7)) ||
        ((flags & Anim) != 0 && !writer.WriteBits(current->anim_id, 8)) ||
        ((flags & AnimFrame) != 0 && !WriteAnimationFrame(writer, current->anim_frame, base.anim_frame, elapsed)) ||
        ((flags & Yaw) != 0 && !WriteAngle(writer, current->yaw_q16, base.yaw_q16, elapsed)) ||
        ((flags & Pitch) != 0 && !WriteAngle(writer, current->pitch_q16, base.pitch_q16, elapsed))) {
        return false;
    }
    if ((flags & Position) != 0) {
        if (!writer.WriteBool(position_fits)) {
            return false;
        }
        for (std::size_t axis = 0; axis < 3; ++axis) {
            if (position_fits) restored.pos[axis] = RestorePosition(base.pos[axis], millimeters[axis]);
            if (!(position_fits ? writer.WriteSignedBits(millimeters[axis], 13) :
                                  WriteFloat(writer, current->pos[axis]))) {
                return false;
            }
        }
    }
    if ((flags & Velocity) != 0) {
        const bool routine_axes = velocity_axes == 5 || velocity_axes == 7;
        if (!writer.WriteBool(routine_axes) ||
            !(routine_axes ? writer.WriteBool(velocity_axes == 7) : writer.WriteBits(velocity_axes, 3))) {
            return false;
        }
        const bool predict = older != nullptr && elapsed >= 1 && elapsed <= 32 && (flags & Position) != 0;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            if ((velocity_axes & (1u << axis)) != 0) {
                // 估算速度时使用接收端能还原的位置。比如发送端原始坐标比毫米舍入值高一点，也不能把那点精度带进预测，否则两端算出的速度起点不同。
                const double estimate = predict ? PredictVelocity(base.vel[axis], base.pos[axis], restored.pos[axis], elapsed) : 0.0;
                if (!WriteVelocity(writer, current->vel[axis], base.vel[axis], predict, estimate, restored.vel[axis])) {
                    return false;
                }
            }
        }
    }
    bits = writer.BitsWritten();
    return true;
}

// 先看该槽是否还存在；移除玩家无需再读姿态、坐标等字段。新增槽位没有基准，必须带齐字段；已有槽位则先复制旧值，再按位图逐项覆盖。
bool DecodeSlot(BitReader& reader, std::uint8_t slot, const NetPlayerSnap* older,
                std::uint32_t elapsed, NetPlayerSnap& player, bool& present, bool& fired) {
    present = reader.ReadBool();
    if (!present) {
        return !reader.Overflow() && older != nullptr;
    }
    fired = reader.ReadBool();
    // 常见移动格式只额外读一位俯仰标志，普通格式则读取完整字段表。走错分支时，后续所有字段的位边界都会错开。
    const auto flags = reader.ReadBool() ? kRoutineMotion | (reader.ReadBool() ? Pitch : 0u) :
                                          unsigned(reader.ReadBits(8));
    if (reader.Overflow() || (older == nullptr && flags != 0xffu) || (flags == 0 && !fired)) {
        return false;
    }
    player = older != nullptr ? *older : NetPlayerSnap{};
    player.slot_id = slot;
    if ((flags & Stance) != 0) {
        const auto posture = std::uint8_t(reader.ReadBits(4));
        player.active = posture & 1u;
        player.stance = (posture >> 1) & 1u;
        player.ground_status = posture >> 2;
    }
    if ((flags & Health) != 0)    { player.health = std::uint8_t(reader.ReadBits(7)); }
    if ((flags & Anim) != 0)      { player.anim_id = std::uint8_t(reader.ReadBits(8)); }
    if ((flags & AnimFrame) != 0) { player.anim_frame = ReadAnimationFrame(reader, player.anim_frame, elapsed); }
    if ((flags & Yaw) != 0)       { player.yaw_q16 = ReadAngle(reader, player.yaw_q16, elapsed); }
    if ((flags & Pitch) != 0)     { player.pitch_q16 = ReadAngle(reader, player.pitch_q16, elapsed); }
    if ((flags & Position) != 0) {
        const bool delta = reader.ReadBool();
        // 增量位置必须有旧坐标可加。13 位有符号数虽能表示 -4096，但协议只允许 -4095 到 4095 毫米，读到多出的数值应拒绝这条记录。
        if (delta && older == nullptr) {
            return false;
        }
        for (auto& coordinate : player.pos) {
            if (!delta) {
                coordinate = ReadFloat(reader);
            } else {
                const auto millimeters = reader.ReadSignedBits(13);
                if (millimeters == -4096) {
                    return false;
                }
                coordinate = RestorePosition(coordinate, millimeters);
            }
        }
    }
    if ((flags & Velocity) != 0) {
        const auto axes = reader.ReadBool() ? (reader.ReadBool() ? 7u : 5u) : unsigned(reader.ReadBits(3));
        // 更新速度却没有指定轴是不合法的；新玩家需要三根轴齐全，已有玩家没更新的分量继续沿用旧值。
        if (axes == 0 || (older == nullptr && axes != 7)) {
            return false;
        }
        const bool predict = older != nullptr && elapsed >= 1 && elapsed <= 32 && (flags & Position) != 0;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            if ((axes & (1u << axis)) != 0) {
                const double estimate = predict ? PredictVelocity(player.vel[axis], older->pos[axis], player.pos[axis], elapsed) : 0.0;
                if (!ReadVelocity(reader, player.vel[axis], predict, estimate)) {
                    return false;
                }
            }
        }
    }
    // 位流可能在最后一个字段才耗尽，坐标等数据也可能超出允许范围。两项最终检查都通过，调用方才接受这个槽。
    return !reader.Overflow() && ValidPlayer(player);
}

// 对比当前与基准中每栋楼的部件位图。返回的 16 位结果只标记需发送的楼号，初次同步及新出现的建筑都必须标上。
std::uint16_t ChangedBuildings(const NetWorldSnap* baseline, const NetWorldSnap& current) {
    std::uint16_t changed = 0;
    for (std::size_t index = 0; index < current.building_count; ++index) {
        if (baseline == nullptr || index >= baseline->building_count ||
            current.building_alive_masks[index] != baseline->building_alive_masks[index]) {
            changed |= std::uint16_t(1u << index);
        }
    }
    return changed;
}

bool ReadBuildings(BitReader& reader, const NetWorldSnap* baseline, NetWorldSnap& snapshot) {
    const auto old_count = baseline == nullptr ? 0u : baseline->building_count;
    const auto count = snapshot.building_count;
    const bool changed = reader.ReadBool();
    const auto mask = changed ? std::uint32_t(reader.ReadBits(16)) : 0u;
    const auto allowed = (1u << count) - 1u;
    // 两层位图表达不同对象：16 位 mask 的第 i 位说的是第 i 栋楼是否有新数据；后续 64 位值才表示这栋楼里哪些部件还在。新出现的楼必须附上部件位图。
    const auto new_entries = count > old_count ? allowed & ~((1u << old_count) - 1u) : 0u;
    if (reader.Overflow() || (mask & ~allowed) != 0 || (mask & new_entries) != new_entries ||
        changed != (mask != 0 || old_count != count)) {
        return false;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if ((mask & (1u << i)) != 0) {
            snapshot.building_alive_masks[i] = reader.ReadBits(64);
        } else {
            snapshot.building_alive_masks[i] = baseline->building_alive_masks[i];
        }
    }
    return !reader.Overflow();
}

// 主位流可能从一个字节的中间开始。按 64 位成组追加，最后一组只拷贝确实写入过的字节。
// memcpy 允许地址未对齐，低位在前的字节顺序与 BitWriter 相同。
bool WriteEncodedSlot(BitWriter& writer, const std::uint8_t* bytes, std::size_t bits) {
    while (bits != 0) {
        const auto width = std::uint32_t(std::min<std::size_t>(bits, 64));
        const auto count = (width + 7) / 8;
        std::uint64_t block = 0;
        if constexpr (std::endian::native == std::endian::little) {
            std::memcpy(&block, bytes, count);
        } else {
            for (std::uint32_t i = 0; i < count; ++i) block |= std::uint64_t(bytes[i]) << (8 * i);
        }
        if (!writer.WriteBits(block, width)) return false;
        bits -= width;
        bytes += count;
    }
    return true;
}

// 预览与完整解码共用同一入口，先验证信封和校验和。成功后 reader 停在玩家数据开头，
// 预览者可只拿包头选基准帧，完整解码则从这里接着读，不必从头再解析一次。
bool OpenSnapshotPacket(std::span<const std::uint8_t> packet, BitReader& reader, SnapshotDeltaHeader& header) {
    if (!detail::OpenPacket(packet, WireMsgType::DeltaWorldSnapshot, reader)) {
        return false;
    }
    header.server_tick = std::uint32_t(reader.ReadBits(32));
    header.ack_client_tick = std::uint32_t(reader.ReadBits(32));
    header.delta.has_baseline = reader.ReadBool();
    if (header.delta.has_baseline) {
        header.delta.baseline_server_tick = std::uint32_t(reader.ReadBits(32));
    }
    header.building_count = std::uint32_t(reader.ReadBits(5));
    header.delta.updated_slot_mask = reader.ReadBits(64);
    return !reader.Overflow() && header.building_count <= kMaxBuildings;
}

} // namespace

std::size_t EncodeSnapshotDelta(const NetWorldSnap* baseline, const NetWorldSnap& current,
    const SnapshotEncodeOptions& options, std::span<std::uint8_t> packet, SnapshotDeltaInfo& info) {
    SnapshotDeltaBatch batch;
    return batch.Prepare(baseline, current, options) ? batch.Next(packet, info) : 0;
}

bool SnapshotDeltaBatch::Prepare(const NetWorldSnap* baseline, const NetWorldSnap& current,
                                 const SnapshotEncodeOptions& options) {
    ready_ = false;
    PlayerIndex from, to;
    if (options.receiver_slot_id >= kMaxPlayers || !IndexPlayers(baseline, from) ||
        !IndexPlayers(&current, to) || (options.fired_slot_mask & ~to.present) != 0) return false;
    changed_buildings_ = ChangedBuildings(baseline, current);
    const auto old_count = baseline == nullptr ? 0u : baseline->building_count;
    write_buildings_ = changed_buildings_ != 0 || current.building_count != old_count;
    has_baseline_ = baseline != nullptr;
    baseline_tick_ = has_baseline_ ? baseline->server_tick : 0u;
    fired_ = options.fired_slot_mask;
    frame_.server_tick = current.server_tick;
    frame_.ack_client_tick = current.ack_client_tick;
    frame_.building_count = current.building_count;
    std::copy_n(current.building_alive_masks, current.building_count, frame_.building_alive_masks);
    frame_.player_count = 0;
    priorities_.fill(0);

    const auto aoi = MakeAoi(to[options.receiver_slot_id]);
    const auto elapsed = has_baseline_ ? current.server_tick - baseline_tick_ : 0u;
    // 新旧快照取并集才能看到离场通知。遍历时从最低位开始，历史里的玩家自然按槽号升序排列。
    for (auto remaining = (to.present | from.present) & ~options.already_sent_slot_mask;
         remaining != 0; remaining &= remaining - 1) {
        const auto slot = std::size_t(std::countr_zero(remaining));
        const auto bit = SlotBit(slot);
        const bool fired = (fired_ & bit) != 0;
        const auto* player = to[slot];
        const auto* older = from[slot];
        const bool urgent = IsUrgent(older, player, fired);
        // 紧急变化一定排第一档，无需再算视锥。轮空的远处玩家仍保留旧基准。
        const bool near = !urgent && IsNear(aoi, *player);
        if (!urgent && !near && (std::uint64_t(current.server_tick) + slot) % 3 != 0) {
            frame_.players[frame_.player_count++] = *older;
            continue;
        }
        if (!EncodeSlot(older, player, fired, elapsed, slots_[slot], bits_[slot],
                        frame_.players[frame_.player_count])) return false;
        if (player != nullptr) ++frame_.player_count;
        if (bits_[slot] != 0) priorities_[urgent ? 0u : near ? 1u : 2u] |= bit;
    }
    ready_ = true;
    return true;
}

std::size_t SnapshotDeltaBatch::Next(std::span<std::uint8_t> packet, SnapshotDeltaInfo& info) {
    if (!ready_) return 0;
    const auto payload = detail::WritablePayload(packet);
    const std::size_t header_bits = detail::kEnvelopeBits + 64 + 1 + (has_baseline_ ? 32u : 0u) + 5 + 64;
    const std::size_t building_bits = 1 + (write_buildings_ ? 16 + 64 * std::popcount(changed_buildings_) : 0);
    if (header_bits + building_bits > payload.size() * 8) return 0;
    std::size_t budget = payload.size() * 8 - header_bits - building_bits;
    std::uint64_t selected = 0;
    // deferred 只记本轮已编码却因剩余空间不足而放不下的槽位。因远处降频而跳过的槽位不在这里，两者都可能在以后的广播中出现。
    std::uint64_t deferred = 0;
    // 包长有上限，先安排紧急变化，再安排近处或前方角色，最后是其他角色；一个槽位的差异整个放得下才选择，多余部分记作 deferred。
    for (auto priority : priorities_) {
        while (priority != 0) {
            const auto slot = std::size_t(std::countr_zero(priority));
            const auto bit = SlotBit(slot);
            priority &= priority - 1;
            if (bits_[slot] <= budget) {
                selected |= bit;
                budget -= bits_[slot];
            } else {
                deferred |= bit;
            }
        }
    }
    if (selected == 0 && deferred != 0) {
        return 0; // 缓冲区不足以容纳任何候选槽位，避免无法推进的分包。
    }
    BitWriter writer(payload.data(), payload.size());
    if (!detail::WriteEnvelope(writer, WireMsgType::DeltaWorldSnapshot) ||
        !writer.WriteBits(frame_.server_tick, 32) || !writer.WriteBits(frame_.ack_client_tick, 32) ||
        !writer.WriteBool(has_baseline_) ||
        (has_baseline_ && !writer.WriteBits(baseline_tick_, 32)) ||
        !writer.WriteBits(frame_.building_count, 5) || !writer.WriteBits(selected, 64)) {
        return 0;
    }
    for (auto remaining = selected; remaining != 0; remaining &= remaining - 1) {
        const auto slot = std::size_t(std::countr_zero(remaining));
        if (!WriteEncodedSlot(writer, slots_[slot].data(), bits_[slot])) return 0;
    }
    if (!writer.WriteBool(write_buildings_) || (write_buildings_ && !writer.WriteBits(changed_buildings_, 16))) {
        return 0;
    }
    for (std::uint32_t remaining = changed_buildings_; remaining != 0; remaining &= remaining - 1) {
        if (!writer.WriteBits(frame_.building_alive_masks[std::countr_zero(remaining)], 64)) return 0;
    }
    const auto size = detail::FinishPacket(writer, packet);
    if (size != 0) {
        info = {selected, fired_ & selected, deferred, baseline_tick_, has_baseline_};
        // 写完整片之后才消费对应槽位。即使空间太小导致本次写入失败，仍能用更大的缓冲重试。
        for (auto& mask : priorities_) mask &= deferred;
        ready_ = deferred != 0;
    }
    return size;
}

// 只验证信封、校验和及头部即可查出依赖的基准编号，让调用者先选正确历史帧。完整角色和建筑内容仍须交给 DecodeSnapshotDelta 检查。
bool InspectSnapshotDelta(std::span<const std::uint8_t> packet, SnapshotDeltaHeader& header) {
    SnapshotDeltaReader reader;
    if (!reader.Open(packet)) return false;
    header = reader.Header();
    return true;
}

bool DecodeSnapshotDelta(std::span<const std::uint8_t> packet, const NetWorldSnap* baseline,
    NetWorldSnap& out, SnapshotDeltaInfo& info) {
    SnapshotDeltaReader reader;
    return reader.Open(packet) && reader.Decode(baseline, out, info);
}

bool SnapshotDeltaReader::Open(std::span<const std::uint8_t> packet) {
    header_ = {};
    valid_ = OpenSnapshotPacket(packet, reader_, header_);
    return valid_;
}

// 接收端用包头的基准帧号核对历史，按槽位合并更新与旧值，再核对包尾。只有全部合法才把临时结果交给调用方。
bool SnapshotDeltaReader::Decode(const NetWorldSnap* baseline, NetWorldSnap& out, SnapshotDeltaInfo& info) const {
    if (!valid_) return false;
    auto reader = reader_;
    const auto& header = header_;
    NetWorldSnap next{};
    auto decoded = header.delta;
    next.server_tick = header.server_tick;
    next.ack_client_tick = header.ack_client_tick;
    next.building_count = header.building_count;
    // 带基准的包要求相同步号的旧快照。未带基准时则明确清掉传入指针，以免把上一帧里已经不存在的玩家混进新世界。
    if (decoded.has_baseline) {
        if (baseline == nullptr || decoded.baseline_server_tick != baseline->server_tick) {
            return false;
        }
    } else {
        baseline = nullptr;
    }
    PlayerIndex from{};
    if (!IndexPlayers(baseline, from)) {
        return false;
    }
    const auto elapsed = baseline == nullptr ? 0u : header.server_tick - baseline->server_tick;
    for (auto remaining = from.present | decoded.updated_slot_mask; remaining != 0; remaining &= remaining - 1) {
        const auto slot = std::size_t(std::countr_zero(remaining));
        const auto bit = SlotBit(slot);
        // “本包没有更新槽位 5”意味着沿用基准里槽位 5 的值。删除玩家需要显式给出更新并编码 present=false；初次同步没有基准时，未列出的槽位自然为空。
        if ((decoded.updated_slot_mask & bit) == 0) {
            next.players[next.player_count++] = *from[slot];
            continue;
        }
        auto& updated = next.players[next.player_count];
        bool present = false;
        bool fired = false;
        if (!DecodeSlot(reader, std::uint8_t(slot), from[slot], elapsed, updated, present, fired)) {
            return false;
        }
        if (present) {
            ++next.player_count;
        }
        if (fired) {
            decoded.fired_slot_mask |= bit;
        }
    }
    // 所有玩家之后还有建筑数据和包尾约束。只有这里也通过，才把临时的 next 和解码信息交给调用者，失败时不会留下半份更新。
    if (!ReadBuildings(reader, baseline, next) || !detail::AtPacketEnd(reader)) {
        return false;
    }
    out = next;
    info = decoded;
    return true;
}

bool MergeSnapshotChunk(NetWorldSnap& frame, const NetWorldSnap& chunk, const SnapshotDeltaInfo& info) {
    PlayerIndex assembled{}, patch{};
    if (frame.server_tick != chunk.server_tick || frame.ack_client_tick != chunk.ack_client_tick ||
        frame.building_count != chunk.building_count || !IndexPlayers(&frame, assembled) ||
        !IndexPlayers(&chunk, patch) ||
        !std::equal(frame.building_alive_masks, frame.building_alive_masks + frame.building_count,
                    chunk.building_alive_masks)) {
        return false;
    }
    NetWorldSnap merged{};
    merged.server_tick = frame.server_tick;
    merged.ack_client_tick = frame.ack_client_tick;
    merged.building_count = frame.building_count;
    std::copy_n(frame.building_alive_masks, frame.building_count, merged.building_alive_masks);
    const auto present = (assembled.present & ~info.updated_slot_mask) | (patch.present & info.updated_slot_mask);
    for (auto remaining = present; remaining != 0; remaining &= remaining - 1) {
        const auto slot = std::size_t(std::countr_zero(remaining));
        // 同一基准分别解出两块后，每块看似都是一份世界，里面却可能夹有从旧基准继承的值。这里只用第二块明确更新的槽位覆盖，保留第一块已更新的其他玩家。
        const auto* player = (info.updated_slot_mask & SlotBit(slot)) != 0 ? patch[slot] : assembled[slot];
        merged.players[merged.player_count++] = *player;
    }
    frame = merged;
    return true;
}

} // namespace bf::net
