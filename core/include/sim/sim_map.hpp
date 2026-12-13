#pragma once

// ============================================================================
// 文件导读：模拟地图内存结构（SimMap）与 SMAP v1/v2 解析声明
// ----------------------------------------------------------------------------
// 小白理解：描述一张地图的所有物理碰撞（静态墙体、可破坏建筑的 64 位支撑掩码）
//   以及 v2 附带的战术布局（据点旗帜、两队出生区与单机出生点），单位均为米（Y 朝上）。
// ============================================================================

#include "sim/types.hpp"
#include "sim_ffi.h"

#include <array>

namespace sim {

inline constexpr std::size_t kMaxBuildings = SIM_MAX_BUILDINGS;
inline constexpr std::size_t kMaxBuildingPieces = 64;
// 下标选择建筑，64 位整数中的每一位选择一个构件。客户端和服务器用相同编号，才能把“哪一块还存在”应用到同一面墙。
using BuildingMasks = std::array<std::uint64_t, kMaxBuildings>;

// SMAP 小端。头部为 "SMAP"、u16 version=1 或 2、u16 reserved=0、u64 CRC-64/ECMA-182
// （覆盖全部负载）。负载先写 u16 静态几何数、u16 建筑数，再写静态几何和各栋建筑。
// 建筑依次写 u8 块数、u64 foundation_mask、64 个 u64 support_mask，再写各块几何。
// 几何 tag=0 写 center XYZ、half_extent XYZ、绕 Z 轴角度（度），均为 f32。
// 几何 tag=1 写 center XYZ（f32）、u8 顶点数，再写局部顶点 XYZ（f32），凸包由顶点生成。
inline constexpr std::size_t kMaxMapStaticGeometry = 128;
inline constexpr std::size_t kMaxHullVertices = 32;

// v2 把战术信息接在原有几何之后。所有位置都用模拟坐标（米，Y 朝上）。
struct MapFlag {
    char name[17]{}; // 文件最多写 16 字节，额外留一个位置放字符串结束符
    Vec3 center{};
    float radius_m = 6.0f;
};

struct MapSpawnZone {
    std::uint8_t team = 0;
    Vec3 center{};
    Vec3 half_extent{}; // 从区域中心到各个面的距离
};

struct MapSpawnPoint {
    std::uint8_t team = 0;
    Vec3 position{};
};

// 世界只需保存这份小表，无需在对局期间保留整张地图的解码缓冲。
// 数组按最大容量预留，读取时只看各自的 count 项。v1 没有尾块，三项计数都为零。
struct MapMetadata {
    std::uint16_t format_version = 1;
    char theme_id[65]{};
    char default_mode[65]{};
    std::array<MapFlag, SIM_MAX_FLAGS> flags{};
    std::uint8_t flag_count = 0;
    std::array<MapSpawnZone, 16> spawn_zones{};
    std::uint8_t spawn_zone_count = 0;
    std::array<MapSpawnPoint, kMaxPlayers> local_spawns{};
    std::uint8_t local_spawn_count = 0;
};

// 同一份描述供内置 Jolt 碰撞与沙盘绘制使用。
inline constexpr std::array<SceneBox, 12> kTestGatehouse = [] {
    std::array<SceneBox, 12> pieces{};
    pieces[0] = {{16.55f, 1.10f, 8.0f}, {0.44f, 1.10f, 0.44f}, 0.0f};
    pieces[1] = {{19.45f, 1.10f, 8.0f}, {0.44f, 1.10f, 0.44f}, 0.0f};
    pieces[2] = {{18.00f, 2.36f, 8.0f}, {1.91f, 0.16f, 0.44f}, 0.0f};
    for (std::size_t i = 0; i < 9; ++i) {
        pieces[i + 3] = {{16.32f + 0.42f * float(i), 2.83f, 8.0f}, {0.209f, 0.31f, 0.36f}, 0.0f};
    }
    return pieces;
}();

} // namespace sim
