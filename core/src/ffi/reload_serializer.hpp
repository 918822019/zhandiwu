#pragma once

// ============================================================================
// 文件导读：bf_core.dll 热重载内存存档的数据结构定义
// ----------------------------------------------------------------------------
// 小白理解：按 F5 热重载 DLL 时，旧 DLL 里的内存对象都会被销毁。为了让新 DLL
//   无缝接上玩家当前位置、预测历史和网络进度，需要先把关键数据打包进一块平坦的
//   纯二进制内存块（Header + Payload），交给宿主暂存后再由新 DLL 解包恢复。
// ============================================================================

#include "client_runtime.hpp"

#include <type_traits>

namespace sim::ffi {

// 热重载存档的文件头（固定 32 字节）：存放魔数、地图校验值、正文 CRC64、版本、槽号和坐标系。
// 新 DLL 解包前先逐项核对，避免不同地图、不同版本或损坏内存导致崩溃。
struct ReloadHeader {
    std::uint64_t magic;        // 固定标识 "SIM_STD1"，用于快速识别合法存档
    std::uint64_t map_crc;      // 地图 CRC64，必须与新实例当前加载的地图一致
    std::uint64_t payload_crc;  // 正文 Payload 的 CRC64 校验和，防止内存损坏
    std::uint32_t payload_size; // 正文字节大小，必须等于 sizeof(ReloadPayload)
    std::uint16_t version;      // 存档格式版本号
    std::uint8_t local_slot;    // 本机玩家槽号
    std::uint8_t coords;        // 输出坐标系枚举（SimCoordSystem）
};

// 热重载存档的正文：只保存可安全按字节拷贝（trivially copyable）的纯数据。
// Jolt 内部指针、渲染缓冲区、网络套接字以及本地单机权威世界本身都不在这里保存。
struct ReloadPayload {
    ClientData data;                             // 运行时缓存的快照、时间累加器、建筑掩码等
    sim::ClientPredictor::Checkpoint prediction; // 客户端预测器的 128 步环形历史与确认进度
    sim::SimWorld::LocalPhysicsState local_physics; // 本机角色在 Jolt 中的地面接触等物理内部状态
};

static_assert(std::is_trivially_copyable_v<ReloadPayload> && sizeof(ReloadHeader) == 32);
inline constexpr std::uint64_t kReloadMagic = UINT64_C(0x314454535F4D4953); // ASCII "SIM_STD1"
inline constexpr std::uint16_t kReloadVersion = 1;
inline constexpr std::size_t kReloadSize = sizeof(ReloadHeader) + sizeof(ReloadPayload);

} // namespace sim::ffi
