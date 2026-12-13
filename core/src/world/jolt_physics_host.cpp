#include "jolt_physics_host.hpp"
#include "assets/map_collision.hpp"

#include <Jolt/Core/Factory.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/CollisionDispatch.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/RegisterTypes.h>

#include <algorithm>
#include <bit>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace sim::world_detail {
namespace {

// 接管 Jolt 内部调试输出日志（统一转发到标准错误流 stderr）
void TraceImpl(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    char buffer[1024];
    std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    std::fprintf(stderr, "[Jolt] %s\n", buffer);
}

#ifdef JPH_ENABLE_ASSERTS
// 接管 Jolt 内部断言失败回调（仅在开启 JPH_ENABLE_ASSERTS 的 Debug 构建下生效）
// 返回 true 表示触发调试器断点（Breakpoint）
bool AssertFailedImpl(const char* expression, const char* message, const char* file, JPH::uint line) {
    std::fprintf(
        stderr,
        "[Jolt Assert] %s:%u: (%s) %s\n",
        file,
        line,
        expression,
        message != nullptr ? message : ""
    );
    return true;
}
#endif

} // namespace

// ============================================================================
// Jolt 全局运行时守卫（引用计数 RAII）
//
// 为什么需要它？
// 1. Jolt 不使用 C++ 静态全局变量做隐式初始化，必须手动初始化内存分配器与类型工厂（Factory）。
// 2. 使用引用计数（ref_count_）可以安全支持同一进程内并存或先后创建多个 SimWorld 实例
//    （例如：一边跑主世界，一边开第二个世界做确定性重放校验），只有最后一个实例析构时才卸载全局工厂。
// ============================================================================
JoltRuntime::JoltRuntime() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ref_count_++ == 0) {
        // 1. 注册 Jolt 默认内存分配器（malloc / aligned_alloc 封装）
        //    注意：必须在创建任何 Jolt 对象（如 TempAllocatorImpl）之前调用！
        JPH::RegisterDefaultAllocator();

        // 2. 绑定日志与断言处理函数
        JPH::Trace = TraceImpl;
        JPH_IF_ENABLE_ASSERTS(JPH::AssertFailed = AssertFailedImpl;)

        // 3. 创建全局 RTTI 类型工厂并注册所有内置碰撞形状（Box、Capsule 等）
        JPH::Factory::sInstance = new JPH::Factory();
        JPH::RegisterTypes();
    }
}

JoltRuntime::~JoltRuntime() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (--ref_count_ == 0) {
        // 当所有物理世界都销毁后，反注册类型并释放全局工厂内存
        JPH::UnregisterTypes();
        delete JPH::Factory::sInstance;
        JPH::Factory::sInstance = nullptr;
    }
}

void FixedCharacterVsCharacterCollision::CollideCharacter(
    const JPH::CharacterVirtual* self, JPH::RMat44Arg transform,
    const JPH::CollideShapeSettings& settings, JPH::RVec3Arg base,
    JPH::CollideShapeCollector& collector) const {
    if ((active_mask_ & (active_mask_ - 1)) == 0) {
        return;
    }
    const auto* shape = self->GetShape();
    const auto local = transform.PostTranslated(-base).ToMat44();
    auto bounds = shape->GetWorldSpaceBounds(local, kScale);
    bounds.ExpandBy(JPH::Vec3::sReplicate(settings.mMaxSeparationDistance +
                                         self->GetCharacterPadding()));
    auto pair_settings = settings;
    // 每次取最右边的 1，保证仍按原来的槽号从小到大处理接触。
    for (auto mask = Candidates(base, bounds); mask; mask &= mask - 1) {
        const auto* other = characters_[std::countr_zero(mask)];
        if (other == self) continue;
        if (collector.ShouldEarlyOut()) break;
        pair_settings.mMaxSeparationDistance = settings.mMaxSeparationDistance + other->GetCharacterPadding();
        collector.SetUserData(reinterpret_cast<JPH::uint64>(other));
        JPH::CollisionDispatch::sCollideShapeVsShape(
            shape, other->GetShape(), kScale, kScale, local,
            other->GetCenterOfMassTransform().PostTranslated(-base).ToMat44(),
            {}, {}, pair_settings, collector);
    }
    collector.SetUserData(0);
}

void FixedCharacterVsCharacterCollision::CastCharacter(
    const JPH::CharacterVirtual* self, JPH::RMat44Arg transform,
    JPH::Vec3Arg direction, const JPH::ShapeCastSettings& settings,
    JPH::RVec3Arg base, JPH::CastShapeCollector& collector) const {
    if ((active_mask_ & (active_mask_ - 1)) == 0) {
        return;
    }
    const auto local = transform.PostTranslated(-base).ToMat44();
    const JPH::ShapeCast cast(self->GetShape(), kScale, local, direction);
    const auto travel = direction * std::max(1.0f, collector.GetEarlyOutFraction());
    auto bounds = cast.mShapeWorldBounds;
    bounds.Encapsulate(JPH::AABox{bounds.mMin + travel, bounds.mMax + travel});
    bounds.ExpandBy(JPH::Vec3::sReplicate(2.0f * self->GetCharacterPadding()));
    for (auto mask = Candidates(base, bounds); mask; mask &= mask - 1) {
        const auto* other = characters_[std::countr_zero(mask)];
        if (other == self) continue;
        if (collector.ShouldEarlyOut()) break;
        collector.SetUserData(reinterpret_cast<JPH::uint64>(other));
        JPH::CollisionDispatch::sCastShapeVsShapeWorldSpace(
            cast, settings, other->GetShape(), kScale, {},
            other->GetCenterOfMassTransform().PostTranslated(-base).ToMat44(), {}, {}, collector);
    }
    collector.SetUserData(0);
}

std::uint64_t FixedCharacterVsCharacterCollision::Candidates(
    JPH::RVec3Arg base, const JPH::AABox& bounds) const {
    using JPH::Vec4;
    using JPH::UVec4;
    const auto base_x = Vec4::sReplicate(base.GetX()), base_z = Vec4::sReplicate(base.GetZ());
    const auto min_x = Vec4::sReplicate(bounds.mMin.GetX()), max_x = Vec4::sReplicate(bounds.mMax.GetX());
    const auto min_z = Vec4::sReplicate(bounds.mMin.GetZ()), max_z = Vec4::sReplicate(bounds.mMax.GetZ());
    std::uint64_t result = 0;
    std::size_t i = 0;
    for (auto remaining = active_mask_; remaining; remaining >>= 4, ++i) {
        const auto& group = groups_[i];
        // 保持先减原点、再与边界比较的运算顺序，恰好贴边的角色也要交给 Jolt 确认。
        const auto dx = group.x - base_x, dz = group.z - base_z;
        const auto x = UVec4::sAnd(Vec4::sGreaterOrEqual(dx, min_x - group.radius),
                                   Vec4::sLessOrEqual(dx, max_x + group.radius));
        const auto z = UVec4::sAnd(Vec4::sGreaterOrEqual(dz, min_z - group.radius),
                                   Vec4::sLessOrEqual(dz, max_z + group.radius));
        result |= static_cast<std::uint64_t>(UVec4::sAnd(x, z).GetTrues()) << (4 * i);
    }
    return result & active_mask_;
}

// 先读地图，再按文件顺序创建刚体。读取完毕即可释放原始字节和临时几何数组。
JoltPhysicsHost::JoltPhysicsHost(const WorldConfig& config, std::span<const std::byte> bytes) {
    const auto map = std::make_unique<MapData>();
    if (bytes.empty()) {
        SetDefaultMap(*map, config.test_scene);
    } else if (!ParseMap(*map, bytes)) {
        throw std::invalid_argument("Invalid SMAP map");
    }
    map_crc = map->crc64;
    // 只复制 MapData 中的元数据部分，几何数据在 LoadScene 建好物理对象后即可释放。
    map_info = *map;

    constexpr JPH::uint kMaxBodies = 2048;
    constexpr JPH::uint kNumBodyMutexes = 0; // 传 0 使用 Jolt 默认互斥槽数量
    constexpr JPH::uint kMaxBodyPairs = 1024;
    constexpr JPH::uint kMaxContactConstraints = 1024;

    physics_system.Init(
        kMaxBodies,
        kNumBodyMutexes,
        kMaxBodyPairs,
        kMaxContactConstraints,
        bp_layer_interface,
        obj_vs_bp_filter,
        obj_pair_filter
    );

    // Jolt 默认采用右手坐标系，Y 轴朝上（重力沿 -Y 方向）
    physics_system.SetGravity(JPH::Vec3(0.0f, -9.81f, 0.0f));
    LoadScene(*map);
}

void JoltPhysicsHost::LoadScene(const MapData& map) {
    // --------------------------------------------------------------------
    // 1. 创建平整的静态地面碰撞体（顶面严格对齐 Y = 0.0）
    // --------------------------------------------------------------------
    // BoxShapeSettings 参数是“半尺寸（Half Extent）”：长宽各 400m（半长 200m），厚度 2m（半高 1m）
    JPH::BoxShapeSettings floor_shape_settings(JPH::Vec3(200.0f, 1.0f, 200.0f));
    // SetEmbedded() 标记该 Settings 对象位于栈上，防止 Jolt 引用计数归零时对其调用 delete
    floor_shape_settings.SetEmbedded();
    JPH::ShapeRefC floor_shape = floor_shape_settings.Create().Get();

    // 将厚度 2m（半高 1m）的地面中心放在 (0, -1, 0)，其上表面恰好位于 -1.0 + 1.0 = 0.0m
    JPH::BodyCreationSettings floor_settings(
        floor_shape,
        JPH::RVec3(0.0f, -1.0f, 0.0f),
        JPH::Quat::sIdentity(),
        JPH::EMotionType::Static,
        Layers::NON_MOVING
    );
    JPH::BodyInterface& body_interface = physics_system.GetBodyInterface();
    floor_id = body_interface.CreateAndAddBody(floor_settings, JPH::EActivation::DontActivate);

    static_count = map.geometry_count;
    for (std::size_t i = 0; i < static_count; ++i) {
        scene_ids[i] = CreateGeometry(map.geometry[i], 0);
    }
    building_count = map.building_count;
    for (std::size_t i = 0; i < building_count; ++i) {
        const auto& source = map.buildings[i];
        auto& building = buildings[i];
        building.piece_count = source.piece_count;
        building.foundation_mask = source.foundation_mask;
        building.support_mask = source.support_mask;
        for (std::size_t piece = 0; piece < building.piece_count; ++piece) {
            // 0 保留给普通环境，非零值编码建筑及块号。
            building.bodies[piece] = CreateGeometry(source.pieces[piece], 1 + i * kMaxBuildingPieces + piece);
        }
        alive_masks[i] = PieceMask(building.piece_count);
    }

    // 批量添加完静态几何体后整理一次 BroadPhase 四叉树，加快后续射线与扫掠查询速度
    physics_system.OptimizeBroadPhase();
}

// 地图的盒子和凸包都转成静态刚体。凸包若不能从顶点建成有效形状就放弃加载，避免让碰撞与烘焙数据悄悄不一致。
JPH::BodyID JoltPhysicsHost::CreateGeometry(const MapGeometry& geometry, std::uint64_t user_data) {
    const auto& box = geometry.box;
    const auto shape = MakeMapShape(geometry);
    JPH::BodyCreationSettings settings(shape, {box.center.x, box.center.y, box.center.z},
        JPH::Quat::sRotation(JPH::Vec3::sAxisZ(), JPH::DegreesToRadians(box.rotation_z_degrees)),
        JPH::EMotionType::Static, Layers::NON_MOVING);
    settings.mUserData = user_data;
    return physics_system.GetBodyInterface().CreateAndAddBody(settings, JPH::EActivation::DontActivate);
}

JoltPhysicsHost::~JoltPhysicsHost() {
    for (std::size_t index = 0; index < building_count; ++index) {
        SetAliveMask(index, 0);
        for (std::size_t piece = 0; piece < buildings[index].piece_count; ++piece) {
            physics_system.GetBodyInterface().DestroyBody(buildings[index].bodies[piece]);
        }
    }
    for (std::size_t i = 0; i < static_count; ++i) {
        const auto id = scene_ids[i];
        physics_system.GetBodyInterface().RemoveBody(id);
        physics_system.GetBodyInterface().DestroyBody(id);
    }

    // 地面刚体由 PhysicsSystem 管理，需先从世界移除再销毁回收
    if (!floor_id.IsInvalid()) {
        JPH::BodyInterface& body_interface = physics_system.GetBodyInterface();
        body_interface.RemoveBody(floor_id);
        body_interface.DestroyBody(floor_id);
    }
}

// 把游戏中的构件状态同步到物理世界。只处理位图里变化的位，对应刚体可移出或重新加入，用于破坏与回档。
void JoltPhysicsHost::SetAliveMask(std::size_t index, std::uint64_t mask) {
    const auto& building = buildings[index];
    auto& bodies = physics_system.GetBodyInterface();
    auto removed = alive_masks[index] & ~mask;
    auto added = mask & ~alive_masks[index];
    while (removed != 0) {
        bodies.RemoveBody(building.bodies[std::countr_zero(removed)]);
        removed &= removed - 1;
    }
    while (added != 0) {
        bodies.AddBody(building.bodies[std::countr_zero(added)], JPH::EActivation::DontActivate);
        added &= added - 1;
    }
    alive_masks[index] = mask;
}

// 先验范围再验支撑。位图不能引用地图上不存在的块；所有标为存活的块还必须能沿支撑关系追到地基。
bool JoltPhysicsHost::CanApplyBuildingMasks(const BuildingMasks& masks) const {
    for (std::size_t index = 0; index < masks.size(); ++index) {
        const auto count = index < building_count ? buildings[index].piece_count : 0;
        if ((masks[index] & ~PieceMask(count)) != 0) {
            return false;
        }
        if (masks[index] != 0 && SupportedMask(masks[index], buildings[index].foundation_mask,
                                             buildings[index].support_mask) != masks[index]) {
            return false;
        }
    }
    return true;
}

// 先检查整组位图，确认每一栋楼的构件编号和地基支撑都有效，再仅增删发生改变的碰撞体。整组无效时场景维持原状。
void JoltPhysicsHost::ApplyBuildingMasks(const BuildingMasks& masks) {
    if (!CanApplyBuildingMasks(masks)) {
        return;
    }
    for (std::size_t i = 0; i < building_count; ++i) {
        if (alive_masks[i] != masks[i]) {
            SetAliveMask(i, masks[i]);
        }
    }
}

void JoltPhysicsHost::ResetBuildings() {
    for (std::size_t i = 0; i < building_count; ++i) {
        // 复位沿用原来的刚体编号，只把这栋楼所有合法位重新置为存在，原先移出碰撞世界的刚体即可再次加入。
        SetAliveMask(i, PieceMask(buildings[i].piece_count));
    }
    BeginTick();
}

std::uint64_t JoltPhysicsHost::Collapse(std::size_t index, std::size_t piece) {
    const auto previous = alive_masks[index];
    const auto& building = buildings[index];
    // 一栋楼最多 64 块，整数的第 i 位就是第 i 块的开关。先关掉当前这块。
    // SupportedMask 用位图实现广度优先搜索（BFS）的可达性判断。把仍在的地基放入
    // 待查集合，逐块加入它能支撑且未访问的邻居。最后没能从地基走到的块一起移除。
    // 例如两根柱子都托住同一块板，只移除其中一根时，另一根仍能让这块板保留。
    const auto reachable = SupportedMask(previous & ~(UINT64_C(1) << piece),
                                         building.foundation_mask, building.support_mask);
    if (previous == reachable) {
        return 0;
    }
    SetAliveMask(index, reachable);
    // 同一栋楼本步可以连续受影响。按楼号找到第一次变化的记录，保留步初位图，把新结果合并到步末位图中。
    auto* end = destruction.data() + destruction_count;
    auto* diff = std::find_if(destruction.data(), end, [index](const SimDestructionDiff& item) {
        return item.building_id == index;
    });
    if (diff == end) {
        ++destruction_count;
        *diff = {};
        diff->building_id = std::uint16_t(index);
        diff->prev_alive_mask = previous;
    }
    diff->new_alive_mask = reachable;
    diff->collapsed_piece_mask = diff->prev_alive_mask & ~reachable;
    diff->newly_collapsed_count = std::uint16_t(std::popcount(diff->collapsed_piece_mask));
    return previous & ~reachable;
}

std::uint64_t JoltPhysicsHost::NearestVisiblePiece(Vec3 center, float radius) const {
    // 先用包围盒量最短距离，再沿构件方向查第一处真实表面，避免隔着不可破坏的墙拆楼。
    const JPH::RVec3 origin(center.x, center.y, center.z);
    float best = radius * radius;
    std::uint64_t tag = 0;
    for (std::size_t i = 0; i < building_count; ++i) {
        for (auto mask = alive_masks[i]; mask; mask &= mask - 1) {
            const auto id = buildings[i].bodies[std::countr_zero(mask)];
            JPH::Vec3 delta;
            {
                const JPH::BodyLockRead lock(physics_system.GetBodyLockInterface(), id);
                if (!lock.Succeeded()) continue;
                const auto& body = lock.GetBody();
                if (body.GetWorldSpaceBounds().GetSqDistanceTo(origin) > best) continue;
                delta = body.GetCenterOfMassPosition() - origin;
            }
            JPH::RayCastResult hit;
            if (!physics_system.GetNarrowPhaseQuery().CastRay({origin, delta}, hit) || hit.mBodyID != id)
                continue;
            const float d = (delta * hit.mFraction).LengthSq();
            if (d > best || (d == best && tag)) continue;
            best = d;
            tag = physics_system.GetBodyInterface().GetUserData(id);
        }
    }
    return tag;
}

JPH::RVec3 JoltPhysicsHost::PieceCenter(std::size_t index, std::size_t piece) const {
    // 移出场景的刚体仍然保留到世界销毁，因此可以查询它原来的位置。
    return physics_system.GetBodyInterface().GetPosition(buildings[index].bodies[piece]);
}

} // namespace sim::world_detail
