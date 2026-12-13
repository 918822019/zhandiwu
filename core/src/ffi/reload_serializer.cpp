// ============================================================================
// 文件导读：bf_core.dll 热重载时的状态打包（Serialize）与解包恢复（Deserialize）
// ----------------------------------------------------------------------------
// 调用流程：
//   1. 宿主先调 SerializeSize() 申请内存 -> 调旧 DLL 的 Serialize() 写出状态。
//   2. 宿主卸载旧 DLL、加载新 DLL、创建同地图新实例，并把仍在用的网络连接挂上去。
//   3. 宿主调新 DLL 的 Deserialize() 校验并还原状态；若失败则回退到旧 DLL。
// ============================================================================
#include "reload_serializer.hpp"
#include "bf_format/crc64.hpp"
#include "coord_export.hpp"

#include <cmath>
#include <cstring>

using namespace sim::ffi;

// 返回热重载所需的固定字节数（头部 32 字节 + 正文大小）。
std::size_t SimClientRuntime::SerializeSize() const {
    return kReloadSize;
}

// 将旧实例的运行数据、预测历史与本机 Jolt 物理接触状态打包进宿主缓冲区，并附上带 CRC64 的头部。
bool SimClientRuntime::Serialize(void* out, std::size_t capacity) const {
    if (out == nullptr || capacity < kReloadSize) {
        return false;
    }
    // 第 1 步：收集纯数据快照、预测器检查点和 Jolt 本地物理接触状态。
    ReloadPayload payload{};
    payload.data = data;
    payload.prediction = predictor.GetCheckpoint();
    world.SaveLocalPhysics(local_slot, payload.local_physics);
    if (!world.IsValidLocalPhysics(local_slot, payload.local_physics)) {
        return false;
    }
    // 第 2 步：先拷贝正文，再基于正文计算 CRC64 写入 32 字节保护头。
    auto* bytes = static_cast<std::byte*>(out);
    std::memcpy(bytes + sizeof(ReloadHeader), &payload, sizeof(payload));
    const ReloadHeader header{kReloadMagic, world.GetMapCRC64(),
        bf_format::Crc64({bytes + sizeof(ReloadHeader), sizeof(payload)}),
        std::uint32_t(sizeof(payload)), kReloadVersion, local_slot, std::uint8_t(coords)};
    std::memcpy(bytes, &header, sizeof(header));
    return true;
}

// 校验并恢复热重载内存块。严格遵循“先全量校验、全部合法后才修改当前实例”的原则，避免半恢复状态。
bool SimClientRuntime::Deserialize(const void* in, std::size_t length) {
    if (in == nullptr || length != kReloadSize) {
        return false;
    }
    // 第 1 步：校验头部魔数、版本、正文大小、地图 CRC64、槽号、坐标系以及正文 CRC64。
    const auto* bytes = static_cast<const std::byte*>(in);
    ReloadHeader header{};
    std::memcpy(&header, bytes, sizeof(header));
    if (header.magic != kReloadMagic || header.version != kReloadVersion || header.payload_size != sizeof(ReloadPayload) ||
        header.map_crc != world.GetMapCRC64() || header.local_slot != local_slot ||
        header.coords != coords ||
        header.payload_crc != bf_format::Crc64({bytes + sizeof(header), sizeof(ReloadPayload)})) {
        return false;
    }
    // 第 2 步：校验正文里的数值范围（防止 NaN、越界计数、非法时间步长或非法的建筑掩码）。
    ReloadPayload payload{};
    std::memcpy(&payload, bytes + sizeof(header), sizeof(payload));
    const auto& checkpoint = payload.prediction;
    const auto& saved = payload.data;
    if (!world.IsValidLocalPhysics(local_slot, payload.local_physics) ||
        !IsFinite(checkpoint.current.position) || !IsFinite(checkpoint.current.linear_velocity) ||
        checkpoint.last_ack_tick > checkpoint.current.tick ||
        saved.pending_fx_count > saved.pending_fx.size() || saved.latest.player_count > SIM_MAX_PLAYERS ||
        saved.latest.projectile_count > SIM_MAX_PROJECTILES ||
        !std::isfinite(saved.accumulator) || saved.accumulator < 0.0f ||
        saved.accumulator >= sim::SimWorld::kFixedDeltaTime ||
        !world.CanApplyBuildingMasks(saved.latest_masks) ||
        !world.CanApplyBuildingMasks(saved.rendered_masks)) {
        return false;
    }
    for (const auto& frame : checkpoint.frames) {
        if (!world.CanApplyBuildingMasks(frame.building_masks)) {
            return false;
        }
    }
    // 第 3 步：全部检查通过后正式写回物理世界、预测器与运行时缓存。
    if (saved.tactical) world.EnableTacticalGameplay();
    predictor.RestoreCheckpoint(checkpoint);
    world.RestoreLocalPhysics(local_slot, payload.local_physics);
    data = saved;
    // 宿主在恢复前已经重新挂上连接；若存档里已有快照或预测进度，就沿用既有状态，跳过首次握手初始化。
    network_initialized = network.poll && (data.received || checkpoint.current.tick != 0);
    return true;
}
