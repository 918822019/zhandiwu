#pragma once
#include "baker_math_convert.hpp"
#include "bf_format/smap_format.hpp"
#include <array>
#include <span>

namespace bf::baker {
// 上下构件表面之间可容许 0.08 米的高度差，避免微小的美术拼接缝隙被认作没有支撑。
constexpr float kSupportGap=0.08f;
// 用一个 64 位整数表示最多 64 个部件。alive_mask 第 i 位为 1 表示部件 i 存在；foundation_mask 标出接地部件。
// 邻接表固定 64 行，每行 64 位。第 i 行的第 j 位为 1 表示 i 托住 j，方向从下往上。
// 位从右往左由 0 开始编号。比如第 0 行为 0b110，表示 0 号件同时托住 1 号和 2 号件。
// SMAP 保存地基掩码和完整的 64 行（未用行全零）。开局的 alive_mask 可由构件数重建。
struct SupportGraph {
    std::uint64_t alive_mask{}, foundation_mask{};
    std::array<std::uint64_t, bf_format::kMaxBuildingPieces> support_mask{};
};
// 将前 count 个编号全标为存在，例如 3 件对应 0b111。每栋楼各自从 0 编号。
std::uint64_t PieceMask(std::size_t count);
// 沿支撑边从尚存地基向上找，返回仍有支撑的集合。alive & ~结果 就是还在却悬空的部分。
std::uint64_t SupportedMask(std::uint64_t alive, const SupportGraph& graph);
// parts 按写入地图的顺序排列，ground_y 是地面在模拟 Y 轴上的高度（米）。初始悬空会导致烘焙失败。
SupportGraph SolveSupport(std::span<const Aabb> parts, float ground_y=0.0f);
} // namespace bf::baker
