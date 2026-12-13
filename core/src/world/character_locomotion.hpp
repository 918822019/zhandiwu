#pragma once

#include "jolt_physics_host.hpp"
#include "sim/sim_world.hpp"

namespace sim::world_detail {

// 射线命中哪个障碍、走完了全程的几成。没有命中时编号无效。
struct VaultHit {
    std::size_t obstacle = SIZE_MAX;
    float fraction = 0;
    explicit operator bool() const { return obstacle != SIZE_MAX; }
};

// 服务器、机器人和本地提示共用同一条路线。调用方只需提供射线检测和试放蹲姿胶囊的方法。
template<class Cast, class Blocked>
bool VaultRoute(JPH::Vec3Arg pos, JPH::Vec3Arg dir, float radius, Cast cast, Blocked blocked, Vec3& landing) {
    const auto forward = dir * (radius + 0.40f);
    const auto face = cast(pos + JPH::Vec3(0, 0.50f, 0), forward);
    if (!face) return false;
    // 向墙内探入八厘米，再从上向下找顶面。墙面和顶面必须来自同一个物件。
    const auto probe = pos + forward * face.fraction + dir * 0.08f;
    const auto top = cast(probe + JPH::Vec3(0, 1.20f, 0), JPH::Vec3(0, -0.70f, 0));
    if (!top || top.obstacle != face.obstacle) return false;
    const float height = 1.20f - top.fraction * 0.70f;
    if (height < 0.55f || height > 1.15f) return false;

    // 先抬高，再向前跨。沿脚底和头顶各查一遍，防止漏掉两次试放之间很薄的障碍。
    const auto rise = JPH::Vec3(0, height + 0.06f, 0);
    const auto head = JPH::Vec3(0, 1.25f, 0);
    const auto start = pos + rise;
    const auto end = probe + dir * (radius + 0.12f) + rise;
    if (cast(pos + head, rise) || cast(start, end - start) || cast(start + head, end - start)) return false;
    for (const auto& foot : {start, probe + rise, end}) {
        if (cast(foot, head) || blocked(foot)) return false;
    }
    landing = ToSimVec(end);
    return true;
}

// 手里的弹量始终看角色快照，收起的装备才查这张表。位为零表示本条生命还没用过它。
static_assert(kMaxWeapons <= 64);
struct Magazines {
    std::array<std::uint8_t, kMaxWeapons> weapon_ammo{};
    std::uint64_t weapon_ammo_initialized_mask = 0;
};
// 一个预测世界只推进本机角色。和输入历史一样循环使用 128 格，回档时不会借用未来的弹量。
struct PredictedMagazines {
    Magazines magazines{};
    std::uint64_t tick = 0;
    // 和步号一样占八个字节，整个记录没有未初始化的尾部对齐空隙。
    std::uint64_t owner = UINT8_MAX;
};

// 技能可以同时生效。每个常量只占一位，用与运算单独检查，不影响其他技能。
enum Perk : std::uint8_t { FastReload = 1, FlakArmor = 2, QuickRegen = 4, SprintBoost = 8 };
enum class Gadget : std::uint8_t { Medkit, AmmoCrate, Frag, Smoke };
struct Loadout {
    Gadget gadget = Gadget::Medkit;
    std::uint8_t perks = 0;
    bool configured = false;
    bool Has(Perk perk) const { return (perks & perk) != 0; }
};

// 每个槽同时保留通用游戏状态和 Jolt 对象。复活仍用原槽号，life_start_tick
// 划出本次生命的起点，避免延迟到达的旧输入作用到刚复活的角色上。
struct CharacterSlot {
    CharacterState state{.active = false};
    JPH::Ref<JPH::CharacterVirtual> character;
    Vec3 spawn_position{};
    std::uint64_t life_start_tick = 0;
    std::uint64_t last_damage_tick = 0; // 从最近一次受伤或出生开始计算脱战时间。
    Magazines magazines{};
    Loadout loadout{};
    // 记下下次允许使用的步号。倒地、重部署或换枪都不会让道具提前冷却完毕。
    std::uint64_t gadget_ready_tick = 0;
    std::uint8_t primary_cooldown = 0;
    std::uint8_t explosive_cooldown = 0;
    // 同样是倒计时为零，等玩家确认的角色和原本就不参与复活的槽位要分开处理。
    bool waiting_for_deploy = false;
};

// 角色和两种姿态的形状由这里管理。外部按槽号读写游戏状态，物理位置统一由这里同步。
class CharacterLocomotion {
    JoltPhysicsHost& physics;
    const WorldConfig& config;
    const std::uint64_t& server_tick;
    JPH::ShapeRefC standing_capsule;
    JPH::ShapeRefC crouched_capsule;
    std::array<PredictedMagazines, kPredictionRingSize> magazine_history{};

public:
    CharacterLocomotion(JoltPhysicsHost& host, const WorldConfig& cfg, const std::uint64_t& tick);

    CharacterSlot& operator[](std::size_t id) { return slots[id]; }
    const CharacterSlot& operator[](std::size_t id) const { return slots[id]; }
    const JPH::Shape* StandingCapsule() const { return standing_capsule.GetPtr(); }
    void SetSlotState(std::size_t slot_id, const CharacterState& state, const WeaponCatalog& weapons);
    void StopForRedeploy(std::size_t slot_id);
    void RefreshLiveContacts();
    void StepSlot(CharacterSlot& slot, const SimInputCmd& input, std::uint64_t tick);
    // 只查路线，不改变角色。机器人可以先看清落点，再决定要不要跳。
    bool FindVaultLanding(const CharacterSlot& slot, JPH::Vec3Arg dir, Vec3& landing_pos) const;

    // 回档需要恢复收起的装备和角色接触，二者共享同一个预测步号。
    void SavePredictedMagazines(std::size_t slot_id, std::uint64_t tick);
    void ClearPredictedMagazines() { magazine_history.fill({}); }
    using LocalPhysicsState = SimWorld::LocalPhysicsState;
    void SaveLocalPhysics(std::size_t slot_id, LocalPhysicsState& state) const;
    bool IsValidLocalPhysics(std::size_t slot_id, const LocalPhysicsState& state) const;
    void RestoreLocalPhysics(std::size_t slot_id, const LocalPhysicsState& state);

private:
    std::array<CharacterSlot, kMaxPlayers> slots{};
    void UpdateStance(CharacterSlot& slot, bool wants_crouch);
    bool BeginVault(CharacterSlot& slot, JPH::Vec3Arg dir);
    bool AdvanceVault(CharacterSlot& slot, const SimInputCmd& input, std::uint64_t tick);
    void StorePose(CharacterSlot& slot);
};

} // namespace sim::world_detail
