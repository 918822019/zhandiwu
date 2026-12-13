#include "client_vault_hint.hpp"
#include "assets/map_collision.hpp"
#include "world/character_locomotion.hpp"

#include <Jolt/Math/Trigonometry.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/TransformedShape.h>

#include <memory>
#include <stdexcept>

namespace sim {

// 翻越提示使用预先建好的碰撞形状。每次查询仍要检查当前墙体是否存在，因为回滚后墙体可能恢复。
struct ClientVaultHint::Obstacle {
    JPH::TransformedShape shape;
    JPH::AABox bounds;
    std::size_t building;
    std::uint64_t piece_bit;

    // 先用包住整个障碍的长方体排除远处物件。piece_bit 为零表示固定地形，建筑构件还要看对应位是否仍然存在。
    bool Overlaps(const JPH::AABox& box, const BuildingMasks& masks) const {
        return bounds.Overlaps(box) && (!piece_bit || (masks[building] & piece_bit));
    }
};

// 把地图中的盒子和凸包预先变成放在世界坐标中的碰撞形状；每帧显示翻越提示时就不必重新解析地图。
ClientVaultHint::ClientVaultHint(std::span<const std::byte> bytes) {
    auto map = std::make_unique<MapData>();
    if (bytes.empty()) SetDefaultMap(*map, true);
    else if (!ParseMap(*map, bytes)) throw std::invalid_argument("Invalid SMAP map");

    // 每个静态物体和每块建筑各用一个位置，建图时一次预留，之后只读。
    auto count = map->geometry_count;
    for (std::size_t i = 0; i < map->building_count; ++i) {
        count += map->buildings[i].piece_count;
    }
    obstacles_.reserve(count);

    const auto add = [&](const MapGeometry& geometry, std::size_t building, std::uint64_t bit) {
        const auto& box = geometry.box;
        const auto shape = MakeMapShape(geometry);
        const auto rotation = JPH::Quat::sRotation(JPH::Vec3::sAxisZ(), JPH::DegreesToRadians(box.rotation_z_degrees));
        const JPH::RVec3 origin(box.center.x, box.center.y, box.center.z);
        const JPH::TransformedShape placed(origin + rotation * shape->GetCenterOfMass(), rotation, shape, {});
        obstacles_.push_back({placed, placed.GetWorldSpaceBounds(), building, bit});
    };
    for (std::size_t i = 0; i < map->geometry_count; ++i) add(map->geometry[i], 0, 0);
    for (std::size_t i = 0; i < map->building_count; ++i) {
        for (std::size_t p = 0; p < map->buildings[i].piece_count; ++p) {
            add(map->buildings[i].pieces[p], i, UINT64_C(1) << p);
        }
    }
}

ClientVaultHint::~ClientVaultHint() = default;

// 蹲姿也能起跳。和移动逻辑一样，脚下必须有支撑，正在滑铲或翻越时不能再次起跳。
bool ClientVaultHint::CanVault(const CharacterState& state, const BuildingMasks& masks) const {
    if (!state.active || !state.health || !state.is_supported ||
        state.tactical.slide_ticks || state.tactical.vault_ticks) return false;

    // 每次都从完整射线开始，后面的物体只有更近时才能替换已有结果。
    const auto cast = [&](JPH::Vec3Arg start, JPH::Vec3Arg delta) {
        const auto bounds = JPH::AABox::sFromTwoPoints(start, start + delta);
        JPH::RayCastResult hit;
        world_detail::VaultHit nearest;
        for (std::size_t i = 0; i < obstacles_.size(); ++i) {
            const auto& obstacle = obstacles_[i];
            if (obstacle.Overlaps(bounds, masks) && obstacle.shape.CastRay({start, delta}, hit))
                nearest = {i, hit.mFraction};
        }
        return nearest;
    };

    // 与角色移动共用墙面、墙顶、蹲姿空间三项检查。实际能否翻越仍由模拟决定。
    constexpr float radius = WorldConfig{}.capsule_radius;
    const float yaw = state.yaw_q16 * (2.0f * JPH::JPH_PI / 65536.0f);
    const JPH::Vec3 pos(state.position.x, state.position.y, state.position.z);
    const JPH::Vec3 dir(JPH::Sin(yaw), 0, JPH::Cos(yaw));
    constexpr float half_height = kCrouchedCapsuleHeight * 0.5f;
    const JPH::CapsuleShape crouched(half_height - radius, radius);
    const auto blocked = [&](JPH::Vec3Arg foot) {
        const auto center = foot + JPH::Vec3(0, half_height + 0.02f, 0); // 加上角色外层的 2 厘米间隙。
        const JPH::Vec3 extent(radius, half_height, radius);
        const JPH::AABox bounds(center - extent, center + extent);
        for (const auto& obstacle : obstacles_) {
            if (!obstacle.Overlaps(bounds, masks)) continue;
            JPH::ClosestHitCollisionCollector<JPH::CollideShapeCollector> hits;
            obstacle.shape.CollideShape(&crouched, JPH::Vec3::sReplicate(1.0f),
                JPH::RMat44::sTranslation(center), {}, foot, hits);
            if (hits.HadHit() && hits.mHit.mPenetrationDepth > 0.001f) return true;
        }
        return false;
    };
    Vec3 landing{};
    return world_detail::VaultRoute(pos, dir, radius, cast, blocked, landing);
}

} // namespace sim
