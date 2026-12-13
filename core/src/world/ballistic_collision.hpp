#pragma once

// 服务端的历史姿态查询。客户端看到的画面可能比服务器晚几步，
// 这里借用两个时间点的角色记录来还原当时的姿势，查询期间不改动当前世界。
// 历史记录 a、b → 插值得到脚底和朝向 → 全身圆柱粗筛 → 查询动画中的骨骼胶囊。
// 胶囊可以想成一段两端带圆头的线段，动画表记录它的两个端点和半径。

#include "sim/ballistics.hpp"
#include "sim/sim_anim_library.hpp"

namespace sim {

// 先看 hit_zone，再读另外两项。起点就在形状内部时，fraction 为 0 也可能有接触。
struct HistoricalHit {
    float fraction = 0.0f;     // 沿本次线段走过的比例，0.5 表示中点
    Vec3 normal{};             // 接触面朝外的方向，供特效使用
    std::uint8_t hit_zone = 0; // 0 表示没有交点，1、2、3 分别对应头、躯干、四肢
};

// start 是起点，displacement 是从起点到终点的位移。alpha 表示时间在 a 和 b
// 之间的比例，0 对应 a，1 对应 b。它与结果中的空间比例 fraction 含义不同。
// animations 由世界持有，查询只借用其中的数据。
[[nodiscard]] HistoricalHit CastHistoricalPose(Vec3 start, Vec3 displacement,
    const HistoryPose& a, const HistoryPose& b, float alpha, const SimAnimLibrary& animations);

} // namespace sim
