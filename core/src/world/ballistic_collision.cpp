#include "ballistic_collision.hpp"

#include <Jolt/Jolt.h>
#include <Jolt/Math/Trigonometry.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace sim {
namespace {

constexpr float kMiss = std::numeric_limits<float>::infinity();

// 将三个坐标分量装入物理库的向量，供碰撞查询使用。这里没有换轴或改单位。
JPH::Vec3 Load(Vec3 value) { return {value.x, value.y, value.z}; }
// 从物理库向量取回三个分量，让碰撞结果可以作为模拟层自己的 Vec3 传出。
Vec3 Store(JPH::Vec3Arg value) { return {value.GetX(), value.GetY(), value.GetZ()}; }

bool IntersectsCylinder(JPH::Vec3Arg start, JPH::Vec3Arg direction, float radius, float height) {
    // 截取位于上下底面之间的线段，再求 XZ 平面上离轴最近的点。
    float lo = 0.0f;
    float hi = 1.0f;
    const float y = start.GetY();
    const float dy = direction.GetY();
    if (dy == 0.0f) {
        if (y < 0.0f || y > height) {
            return false;
        }
    } else {
        const float a = -y / dy;
        const float b = (height - y) / dy;
        lo = std::max(lo, std::min(a, b));
        hi = std::min(hi, std::max(a, b));
        if (lo > hi) {
            return false;
        }
    }
    const JPH::Vec3 horizontal(direction.GetX(), 0.0f, direction.GetZ());
    const JPH::Vec3 origin(start.GetX(), 0.0f, start.GetZ());
    const float length_sq = horizontal.LengthSq();
    const float closest = length_sq > 0.0f ? std::clamp(-origin.Dot(horizontal) / length_sq, lo, hi) : lo;
    return (origin + closest * horizontal).LengthSq() <= radius * radius;
}

float FirstRoot(JPH::Vec3Arg offset, JPH::Vec3Arg direction, float radius_sq) {
    const float length_sq = direction.LengthSq();
    if (length_sq == 0.0f) {
        return kMiss;
    }
    // 求射线到轴/球心的最近点，再从该点向入口回推。
    const float closest_t = -offset.Dot(direction) / length_sq;
    const float remaining = radius_sq - (offset + closest_t * direction).LengthSq();
    if (remaining < 0.0f) {
        return kMiss;
    }
    const float entry = closest_t - std::sqrt(remaining / length_sq);
    return entry >= 0.0f && entry <= 1.0f ? entry : kMiss;
}

// 胶囊由一个沿中心线的圆柱和两端半球构成。起点已在内部时距离比例为零，端点重合则退化为球，其余情况保留路径上最先接触的位置。
float IntersectCapsule(JPH::Vec3Arg start, JPH::Vec3Arg direction, JPH::Vec3Arg a,
                       JPH::Vec3Arg b, float radius) {
    const auto offset = start - a;
    const auto axis = b - a;
    const float axis_sq = axis.LengthSq();
    const float radius_sq = radius * radius;
    const float start_axis = axis_sq > 0.0f ? offset.Dot(axis) / axis_sq : 0.0f;
    if ((offset - std::clamp(start_axis, 0.0f, 1.0f) * axis).LengthSq() <= radius_sq) {
        return 0.0f;
    }
    if (axis_sq == 0.0f) {
        return FirstRoot(offset, direction, radius_sq);
    }
    const float travel_axis = direction.Dot(axis) / axis_sq;
    const float side = FirstRoot(offset - start_axis * axis, direction - travel_axis * axis, radius_sq);
    float body = kMiss;
    if (side != kMiss) {
        const float axis_at_hit = start_axis + side * travel_axis;
        if (axis_at_hit >= 0.0f && axis_at_hit <= 1.0f) {
            body = side;
        }
    }
    return std::min({body, FirstRoot(offset, direction, radius_sq),
                     FirstRoot(start - b, direction, radius_sq)});
}

} // namespace

// 评估某个游戏角色在过去两帧之间的姿势。先用包住全身的圆柱快速排除，再按部位查询；整个过程只读历史数据，无需移动当前角色。
HistoricalHit CastHistoricalPose(Vec3 start, Vec3 displacement, const HistoryPose& a,
                                   const HistoryPose& b, float alpha, const SimAnimLibrary& animations) {
    if (!a.alive) {
        return {};
    }
    const JPH::Vec3 from(a.pos_x, a.pos_y, a.pos_z);
    const JPH::Vec3 to(b.pos_x, b.pos_y, b.pos_z);
    // 前一帧的角色还在、后一帧已失活时只取前一帧姿态。若两帧位置相差超过 2 米则按跳变处理，避免在中间生成不存在的游戏角色。
    if (!b.alive) {
        alpha = 0.0f;
    } else if (alpha > 0.0f && (to - from).LengthSq() > 4.0f) {
        alpha = 1.0f;
    }
    const auto feet = from + alpha * (to - from);
    const auto segment_start = Load(start);
    const auto direction = Load(displacement);
    const float radius = std::max(a.cylinder_radius, b.cylinder_radius);
    const float height = std::max(a.cylinder_height, b.cylinder_height);
    if (!IntersectsCylinder(segment_start - feet, direction, radius, height)) {
        return {};
    }

    // 粗筛命中后才查姿态表，并将各骨骼的位置绕历史 yaw 旋转到世界空间。
    const auto delta_yaw = static_cast<std::int16_t>(b.yaw_q16 - a.yaw_q16);
    const float yaw = (float(a.yaw_q16) + alpha * float(delta_yaw)) * (2.0f * JPH::JPH_PI / 65536.0f);
    const float sine = JPH::Sin(yaw);
    const float cosine = JPH::Cos(yaw);
    const auto transform = [feet, sine, cosine](Vec3 p0, Vec3 p1, float weight) {
        const float x = std::lerp(p0.x, p1.x, weight);
        const float y = std::lerp(p0.y, p1.y, weight);
        const float z = std::lerp(p0.z, p1.z, weight);
        return feet + JPH::Vec3(x * cosine + z * sine, y, z * cosine - x * sine);
    };
    const auto& first = animations.Sample(static_cast<AnimId>(a.anim_id), a.anim_frame);
    const auto& second = animations.Sample(static_cast<AnimId>(b.anim_id), b.anim_frame);
    HistoricalHit best{.fraction = kMiss};
    for (std::size_t index = 0; index < kBonesPerPose; ++index) {
        const auto& p0 = first[index];
        const auto& p1 = second[index];
        const auto bone_a = transform(p0.a, p1.a, alpha);
        const auto bone_b = transform(p0.b, p1.b, alpha);
        const float fraction = IntersectCapsule(segment_start, direction, bone_a, bone_b,
                                                std::lerp(p0.radius, p1.radius, alpha));
        if (fraction < best.fraction) {
            const auto axis = bone_b - bone_a;
            const auto contact = segment_start + fraction * direction - bone_a;
            const float length_sq = axis.LengthSq();
            const float along = length_sq > 0.0f ? std::clamp(contact.Dot(axis) / length_sq, 0.0f, 1.0f) : 0.0f;
            best = {fraction, Store((contact - along * axis).NormalizedOr(JPH::Vec3::sAxisY())),
                    std::uint8_t(index == 0 ? 1 : index == 1 ? 2 : 3)};
        }
    }
    return best;
}

} // namespace sim
