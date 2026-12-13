#include "building_support_solver.hpp"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace bf::baker {
// 烘焙器先拒绝过大的建筑，再按读取器的规则生成开局位图。
std::uint64_t PieceMask(std::size_t count) {
    if (count > bf_format::kMaxBuildingPieces) throw std::invalid_argument("more than 64 building pieces");
    return bf_format::PieceMask(count);
}
// 和核心共用同一次支撑检查，确保导出的每一块都能沿支撑关系追溯到地基。
std::uint64_t SupportedMask(std::uint64_t alive,const SupportGraph& graph) {
    return bf_format::SupportedMask(alive, graph.foundation_mask, graph.support_mask);
}
// 每个部件传入一个模拟坐标的包围盒。先找出接地的部件，再两两检查上下承托关系，返回的支撑表可以随地图一起保存。
SupportGraph SolveSupport(std::span<const Aabb> parts,float ground_y) {
    if (parts.empty() || parts.size() > bf_format::kMaxBuildingPieces || !std::isfinite(ground_y))
        throw std::invalid_argument("invalid building size/ground");
    SupportGraph graph;
    graph.alive_mask=PieceMask(parts.size());
    for (std::size_t i=0;i<parts.size();++i) {
        const auto& a=parts[i];
        if (!Finite(a.min)||!Finite(a.max)||a.max.x<=a.min.x||a.max.y<=a.min.y||a.max.z<=a.min.z)
            throw std::invalid_argument("invalid building AABB");
        if (a.min.y<ground_y-kSupportGap-1e-5f)
            throw std::invalid_argument("piece below foundation");
        if (std::abs(a.min.y-ground_y)<=kSupportGap+1e-5f)
            graph.foundation_mask|=UINT64_C(1)<<i;
        for (std::size_t j=0;j<parts.size();++j) {
            if (i==j) continue;
            const auto& b=parts[j];
            // 比较上下界之和等价于比较中心高度。只允许向更高处连边，避免同高部件互相支撑。
            // 俯视时，两块在 X、Z 两向都要有重叠才有承托面积。再检查上下表面高度差，排除只碰到侧壁的邻居。
            const float ox=std::min(a.max.x,b.max.x)-std::max(a.min.x,b.min.x);
            const float oz=std::min(a.max.z,b.max.z)-std::max(a.min.z,b.min.z);
            if (b.min.y+b.max.y>a.min.y+a.max.y &&
                std::abs(b.min.y-a.max.y)<=kSupportGap+1e-5f &&
                ox>1e-5f && oz>1e-5f)
                graph.support_mask[i]|=UINT64_C(1)<<j;
        }
    }
    // 没有地基或有部件一开始就够不到地基时拒绝导出。运行时假定完整建筑开局是稳定的。
    if (!graph.foundation_mask||SupportedMask(graph.alive_mask,graph)!=graph.alive_mask)
        throw std::invalid_argument("building has unsupported pieces");
    return graph;
}
} // namespace bf::baker
