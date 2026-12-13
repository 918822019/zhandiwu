#pragma once

#include "assets/map_data.hpp"

// Jolt.h 必须先于其他 Jolt 头。相同输入和相同初态要得到逐位相同的结果。
// 融合乘加会少做一次浮点舍入。即使只差最后一位，重演多步后也可能改变碰撞结果。
#include <Jolt/Jolt.h>
#if !defined(JPH_CROSS_PLATFORM_DETERMINISTIC) || defined(JPH_USE_FMADD)
#error "SimWorld requires deterministic Jolt without FMADD"
#endif
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Character/CharacterVirtual.h>
#include <Jolt/Physics/PhysicsSystem.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <mutex>
#include <span>

namespace sim::world_detail {

// 一圈用 65536 个整数刻度表示。乘以下面的常量可转回弧度。
inline constexpr float kQ16Radians = 2.0f * JPH::JPH_PI / 65536.0f;

// 用差值平方和比较两点远近。开方不会改变距离的顺序，选择最近目标时可省去这一步。
inline float DistanceSq(Vec3 a, Vec3 b) {
    const float x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return x * x + y * y + z * z;
}

// 从物理库向量取出三个分量传给模拟层，单位和坐标轴保持不变。
inline Vec3 ToSimVec(JPH::Vec3Arg value) {
    return {value.GetX(), value.GetY(), value.GetZ()};
}

// 按 X、Y、Z 顺序把核心向量复制到调用者的三元素数组，坐标系和数值保持不变，UE 显示所需的换轴另在导出时处理。
inline void WriteXYZ(float (&out)[3], Vec3 vector) {
    out[0] = vector.x;
    out[1] = vector.y;
    out[2] = vector.z;
}

// 所有世界共用进程内的一份 Jolt 类型工厂。首次构造时登记，最后一个世界退出时释放。
class JoltRuntime {
public:
    JoltRuntime();
    ~JoltRuntime();
    JoltRuntime(const JoltRuntime&) = delete;
    JoltRuntime& operator=(const JoltRuntime&) = delete;

private:
    inline static std::mutex mutex_{};
    inline static std::uint32_t ref_count_ = 0;
};

// ============================================================================
// Jolt 两级碰撞过滤配置
//
// Jolt 将碰撞过滤拆为两级以兼顾性能与灵活性：
// - 第一级：BroadPhaseLayer（粗测加速层），每一层对应一棵独立的四叉树包围盒加速结构。
//           把“静态地形”与“动态物体”分在两棵树里，静态树建好后就无需每帧更新。
// - 第二级：ObjectLayer（逻辑对象层），在粗测包围盒重叠后，精细裁定两个具体层是否碰撞。
// ============================================================================
namespace Layers {
inline constexpr JPH::ObjectLayer NON_MOVING = 0; // 静态物体层（如地面、墙体）
inline constexpr JPH::ObjectLayer MOVING = 1;     // 动态物体层（如角色查询、可动物体）
inline constexpr JPH::ObjectLayer NUM_LAYERS = 2;
} // namespace Layers

namespace BroadPhaseLayers {
inline constexpr JPH::BroadPhaseLayer NON_MOVING(0); // 静态四叉树（第 0 号树）
inline constexpr JPH::BroadPhaseLayer MOVING(1);     // 动态四叉树（第 1 号树）
inline constexpr JPH::uint NUM_LAYERS = 2;
} // namespace BroadPhaseLayers

// [精测过滤器] 当两个物体的包围盒已重叠时，判断它们的 ObjectLayer 是否允许发生碰撞
class ObjectLayerPairFilterImpl final : public JPH::ObjectLayerPairFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer obj1, JPH::ObjectLayer obj2) const override {
        switch (obj1) {
        case Layers::NON_MOVING:
            return obj2 == Layers::MOVING; // 静态物体只跟动态物体碰撞（静态地面之间绝不互撞）
        case Layers::MOVING:
            return true;                   // 动态物体与所有层（静态地形 + 其他动态物体）都碰撞
        default:
            JPH_ASSERT(false);
            return false;
        }
    }
};

// [层映射接口] 定义每个 ObjectLayer 应该放进哪一棵 BroadPhase 四叉树里
class BPLayerInterfaceImpl final : public JPH::BroadPhaseLayerInterface {
public:
    // 静态地形和移动物体进入不同的粗筛层，Jolt 可以先排除整组无关物体再做逐个碰撞测试。
    BPLayerInterfaceImpl() {
        object_to_broad_phase_[Layers::NON_MOVING] = BroadPhaseLayers::NON_MOVING;
        object_to_broad_phase_[Layers::MOVING] = BroadPhaseLayers::MOVING;
    }

    // 告诉 Jolt 要为多少个粗筛层建立空间索引，数量须能容纳映射表中的全部层号。
    JPH::uint GetNumBroadPhaseLayers() const override {
        return BroadPhaseLayers::NUM_LAYERS;
    }

    // 按物体的逻辑层查出粗筛层。断言用于尽早发现传入的层号越界。
    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer layer) const override {
        JPH_ASSERT(layer < Layers::NUM_LAYERS);
        return object_to_broad_phase_[layer];
    }

#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    // 当 Jolt 开启内置性能剖析器宏时，基类会将此接口声明为纯虚函数，必须实现以供调试器显示层名
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer layer) const override {
        switch (static_cast<JPH::BroadPhaseLayer::Type>(layer)) {
        case static_cast<JPH::BroadPhaseLayer::Type>(BroadPhaseLayers::NON_MOVING):
            return "NON_MOVING";
        case static_cast<JPH::BroadPhaseLayer::Type>(BroadPhaseLayers::MOVING):
            return "MOVING";
        default:
            JPH_ASSERT(false);
            return "INVALID";
        }
    }
#endif

private:
    JPH::BroadPhaseLayer object_to_broad_phase_[Layers::NUM_LAYERS];
};

// [粗测剪枝过滤器] 决定某个 ObjectLayer 发起检测时，需要去遍历哪几棵 BroadPhase 四叉树
class ObjectVsBroadPhaseLayerFilterImpl final : public JPH::ObjectVsBroadPhaseLayerFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer layer1, JPH::BroadPhaseLayer layer2) const override {
        switch (layer1) {
        case Layers::NON_MOVING:
            return layer2 == BroadPhaseLayers::MOVING; // 静态物体只需检测动态四叉树
        case Layers::MOVING:
            return true;                               // 动态物体需要同时检测静态树和动态树
        default:
            JPH_ASSERT(false);
            return false;
        }
    }
};

// 非空项是可以参与碰撞的存活槽位，查询顺序与权威步进顺序一致。
class FixedCharacterVsCharacterCollision final : public JPH::CharacterVsCharacterCollision {
public:
    // 每个槽号对应一位。离场就清掉这一位，留下的旧坐标不会进入碰撞计算。
    void SetSlot(std::size_t slot_id, JPH::CharacterVirtual* character) {
        characters_[slot_id] = character;
        const auto bit = std::uint64_t{1} << slot_id;
        if (character) {
            active_mask_ |= bit;
            UpdateBounds(slot_id, *character);
        } else {
            active_mask_ &= ~bit;
        }
    }

    // 一次只移动一个角色。移动结束立即同步位置和姿态，让下一位玩家看见本步的最新结果。
    void UpdateBounds(std::size_t slot_id, const JPH::CharacterVirtual& character) {
        auto& group = groups_[slot_id / 4];
        const auto index = static_cast<JPH::uint>(slot_id % 4);
        const auto pos = character.GetPosition();
        group.x[index] = pos.GetX();
        group.z[index] = pos.GetZ();
        group.radius[index] = character.GetShape()->GetInnerRadius();
    }

    // 原地查询用于站起和刷新接触等情况。沿槽表排除自己、空位和水平方向离得太远的角色，再由 Jolt 比较两个实际形状。
    void CollideCharacter(const JPH::CharacterVirtual* self, JPH::RMat44Arg transform,
                          const JPH::CollideShapeSettings& settings, JPH::RVec3Arg base,
                          JPH::CollideShapeCollector& collector) const override;

    // 扫掠查询要检查一路经过的空间。包围盒同时罩住起点与平移后的终点，可筛掉不会挡在本次移动路径上的角色。
    void CastCharacter(const JPH::CharacterVirtual* self, JPH::RMat44Arg transform,
                       JPH::Vec3Arg direction, const JPH::ShapeCastSettings& settings,
                       JPH::RVec3Arg base, JPH::CastShapeCollector& collector) const override;

private:
    // 同一方向的数据放在一起，一次比较四个人。只有落在查询范围内才需要读取完整的角色对象。
    struct Group {
        JPH::Vec4 x = JPH::Vec4::sZero();
        JPH::Vec4 z = JPH::Vec4::sZero();
        JPH::Vec4 radius = JPH::Vec4::sZero();
    };
    std::uint64_t Candidates(JPH::RVec3Arg base, const JPH::AABox& bounds) const;

    inline static const JPH::Vec3 kScale = JPH::Vec3::sReplicate(1.0f);
    std::array<JPH::CharacterVirtual*, kMaxPlayers> characters_{};
    static_assert(kMaxPlayers <= 64);
    std::array<Group, (kMaxPlayers + 3) / 4> groups_{};
    std::uint64_t active_mask_ = 0;
};

// 一个世界只创建一个物理场。角色只借用它做查询，刚体的添加、移除和销毁都在这里完成。
class JoltPhysicsHost {
    // 第一个成员最先构造、最后析构，保证所有 Jolt 对象都能用到已登记的分配器和工厂。
    JoltRuntime runtime;
    // 碰撞过滤表实例（生命周期必须长于 physics_system，因为 PhysicsSystem 内部持有它们的引用）
    BPLayerInterfaceImpl bp_layer_interface;
    ObjectVsBroadPhaseLayerFilterImpl obj_vs_bp_filter;
    ObjectLayerPairFilterImpl obj_pair_filter;

public:
    JoltPhysicsHost(const WorldConfig& config, std::span<const std::byte> bytes);
    ~JoltPhysicsHost();

    JPH::PhysicsSystem& System() { return physics_system; }
    const JPH::PhysicsSystem& System() const { return physics_system; }
    JPH::TempAllocatorImpl& Scratch() { return temp_allocator; }
    FixedCharacterVsCharacterCollision& Characters() { return character_collision; }

    const MapMetadata& Map() const { return map_info; }
    std::uint64_t MapCrc() const { return map_crc; }
    std::size_t StaticCount() const { return static_count; }
    std::size_t BuildingCount() const { return building_count; }
    const BuildingMasks& Masks() const { return alive_masks; }
    bool CanApplyBuildingMasks(const BuildingMasks& masks) const;
    void ApplyBuildingMasks(const BuildingMasks& masks);
    void ResetBuildings();

    // 每步先清空差异。一次破坏可能影响多个构件，返回值只标出本次刚掉落的块。
    void BeginTick() { destruction_count = 0; }
    std::uint64_t Collapse(std::size_t index, std::size_t piece);
    JPH::RVec3 PieceCenter(std::size_t index, std::size_t piece) const;
    // 找出范围内第一块能看见的建筑构件。返回 0 表示没有可破坏的目标。
    std::uint64_t NearestVisiblePiece(Vec3 center, float radius) const;
    std::span<const SimDestructionDiff> DestructionDiffs() const {
        return {destruction.data(), destruction_count};
    }

private:
    void LoadScene(const MapData& map);
    JPH::BodyID CreateGeometry(const MapGeometry& geometry, std::uint64_t user_data);
    void SetAliveMask(std::size_t building_id, std::uint64_t mask);

    // 每个世界持有自己的内容。建完碰撞体后只保留地图的说明、旗点和出生信息。
    MapMetadata map_info{};
    // 初始化时留出 10 MiB 临时空间，供 Jolt 反复执行角色碰撞等查询，减少每步向堆申请内存的开销。
    JPH::TempAllocatorImpl temp_allocator{10 * 1024 * 1024};
    JPH::PhysicsSystem physics_system;
    JPH::BodyID floor_id;                       // 地面刚体 ID（用于析构时清理）
    std::array<JPH::BodyID, kMaxMapStaticGeometry> scene_ids{};
    std::size_t static_count = 0;
    FixedCharacterVsCharacterCollision character_collision;

    // 每栋楼的物理编号和支撑关系在建图时固定。当前还剩哪些块由 alive_masks 记录，
    // 本步发生变化的楼才写入 destruction，供画面生成消失或坍塌效果。
    struct Building {
        std::array<JPH::BodyID, kMaxBuildingPieces> bodies{};
        std::array<std::uint64_t, kMaxBuildingPieces> support_mask{};
        std::uint64_t foundation_mask = 0;
        std::uint8_t piece_count = 0;
    };
    std::array<Building, kMaxBuildings> buildings{};
    BuildingMasks alive_masks{};
    std::array<SimDestructionDiff, kMaxBuildings> destruction{};
    std::size_t building_count = 0;
    std::size_t destruction_count = 0;
    std::uint64_t map_crc = 0;
};

} // namespace sim::world_detail
