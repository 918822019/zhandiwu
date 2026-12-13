#pragma once

// 这份内部地图结构由模拟核心和调试查看器共用，保留它可让两边读到相同的场景。
// SMAP 文件 → ParseMap ──────┐
// 内置场景 → SetDefaultMap ──┴→ MapData → 创建碰撞体或绘制场景
// 新手可先看 MapData，再顺着 geometry、buildings 两个数组看单个物体如何表示。

#include "sim/sim_map.hpp"
#include "bf_format/smap_format.hpp"

#include <span>

namespace sim {

// 运行时只保留碰撞需要的数据。盒子读中心、半尺寸和旋转；凸包读中心和局部顶点，由 Jolt 建形状。
struct MapGeometry {
    SceneBox box{}; // 两种形状共用中心和旋转角，盒子的半尺寸是从中心量到边界的距离
    std::array<Vec3, kMaxHullVertices> vertices{}; // 相对中心的局部顶点，只有前 vertex_count 项有效
    std::uint8_t vertex_count = 0; // 0 表示盒子，有顶点时用包住这些点的凸包
};

// support_mask[i] 中置 1 的位表示第 i 块能直接支撑哪些块，foundation_mask 标出支撑搜索的起点。
// 编号从 0 开始。例如 support_mask[0] 为二进制 0100，表示第 0 块直接支撑第 2 块。
// 这里保存整栋楼的原始结构。游戏中哪些构件仍存在，由各个世界的 alive_masks 单独记录。
struct MapBuilding {
    std::array<MapGeometry, kMaxBuildingPieces> pieces{};
    std::array<std::uint64_t, kMaxBuildingPieces> support_mask{};
    std::uint64_t foundation_mask = 0;
    std::uint8_t piece_count = 0;
};

// 一次解码的暂存区。固定数组给出容量，geometry_count 和 building_count 才表示本图实际使用的条目数。
// 继承的 MapMetadata 保存主题、模式、旗点与出生信息，下面的数组保存两种版本共用的几何。
struct MapData : MapMetadata {
    std::array<MapGeometry, kMaxMapStaticGeometry> geometry{}; // 普通静态场景
    std::array<MapBuilding, kMaxBuildings> buildings{}; // 可逐块移除的建筑
    std::size_t geometry_count = 0;
    std::size_t building_count = 0;
    std::uint64_t crc64 = 0; // 初始地图校验值，联机时用于核对地图
};

// 与烘焙器共用同一套位图规则，编号从最低位开始。
constexpr std::uint64_t PieceMask(std::size_t count) {
    return bf_format::PieceMask(count);
}

// candidates 标记本次还在的构件。返回值只保留能从现存地基沿支撑关系走到的部分。
[[nodiscard]] std::uint64_t SupportedMask(std::uint64_t candidates, std::uint64_t foundation_mask,
    const std::array<std::uint64_t, kMaxBuildingPieces>& support_mask);
// 两个入口都应传入空白 MapData。course 为真时加入练习场，基础地面由世界另建。
void SetDefaultMap(MapData& map, bool course);
// bytes 只在解析期间借用。返回 false 可能已经写入部分数据，调用方应丢弃本次结果。
[[nodiscard]] bool ParseMap(MapData& map, std::span<const std::byte> bytes);

} // namespace sim
