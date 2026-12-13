#pragma once

#include "character_locomotion.hpp"

namespace sim::world_detail {

// 两个列表都按原槽号排序。只传一段借用的数组，调用方仍拥有整块栈内存。
using SlotList = std::span<const std::uint8_t>;
struct SmokeZone {
    Vec3 center{};
    std::uint64_t last_tick = 0;
};

// 这里保存每个槽的归属和整局比分。装备目录在需要时由调用者借给它，不再复制一份。
class TacticalRules {
public:
    using PlayerInputs = SimWorld::PlayerInputs;
    TacticalRules(const WorldConfig& cfg, const std::uint64_t& tick, JoltPhysicsHost& host,
                  CharacterLocomotion& characters)
        : config(cfg), server_tick(tick), physics(host), slots(characters) {}

    void InitTactical(const WeaponCatalog& weapons);
    void ResetTactical(const WeaponCatalog& weapons);
    bool ConfigureRuleset(const MatchRuleset& settings);
    bool ConfigureTickets(std::uint16_t tickets);
    bool ConfigureFlags(std::span<const Vec3> centers);
    bool ConfigureSlot(std::size_t slot, std::uint8_t team, std::uint8_t squad,
                       bool ai, std::uint8_t weapon, const WeaponCatalog& weapons);
    void PrepareTacticalInputs(const PlayerInputs& inputs, PlayerInputs& effective,
                               const WeaponCatalog& weapons, SlotList active, SlotList alive,
                               std::span<const SmokeZone> smoke);
    void FinishTick(const PlayerInputs& inputs, SlotList active, SlotList alive);
    void ReleaseController(std::size_t slot_id);
    void InvalidateBot(std::size_t slot_id) { bot_cache[slot_id] = {}; }
    std::size_t ControlledSlot(std::size_t leader) const;
    SimMatchHudState MatchHud(std::size_t local_slot) const;
    void WriteTacticalSnapshot(SimTacticalSnapshot& out, std::size_t leader) const;

    // 按住确认键只在第一步生效。复活后的下一步不能因为手还没松开就再次倒地。
    bool ConfirmDeployment(std::size_t slot_id, const SimInputCmd& input);
    void BeginRespawn(std::size_t slot_id, std::uint16_t delay);
    void TickRespawn(std::size_t slot_id, const SimInputCmd& input, bool confirmed,
                     const WeaponCatalog& weapons);
    const MatchRuleset& Rules() const { return ruleset; }
    bool SameTeam(std::size_t a, std::size_t b) const { return teams[a] == teams[b]; }
    void CreditKill(std::size_t shooter, bool headshot);
    void CreditBuilding(std::size_t shooter, std::size_t index);

private:
    const WorldConfig& config;
    const std::uint64_t& server_tick;
    JoltPhysicsHost& physics;
    CharacterLocomotion& slots;
    MatchRuleset ruleset{};

    // 对局数据按槽号对齐。teams 和 squads 记录归属，controlled[领队] 记录实际控制谁。
    // bots 区分电脑和真人，swap_held 记住上一帧按键，防止长按时每步都换人。
    SimMatchHudState match{};
    // 半径仅供本地结算使用，单独存放就能保持旧版 HUD 的字节布局。
    std::array<float, SIM_MAX_FLAGS> flag_radii{};
    std::array<std::uint8_t, kMaxPlayers> teams{}, squads{}, controlled{};
    std::array<bool, kMaxPlayers> bots{};
    std::array<bool, kMaxPlayers> swap_held{};
    // 跨过复活那一步也要记得确认键是否按着，避免一次点击刚复活就又申请重部署。
    std::array<bool, kMaxPlayers> deploy_confirm_held{};
    // 每栋楼只占一位，多个构件先后消失也只能得一次分。
    static_assert(kMaxBuildings <= 64);
    std::uint64_t building_broken_awarded = 0;

    enum class SwapTrigger { ButtonPress, Death };
    void SwapSquads(const PlayerInputs& inputs, SwapTrigger trigger, SlotList active);
    // 固定步数轮流刷新。新一轮开始时清掉被墙挡住的名单，烟雾单独逐步判断。
    struct BotCache {
        std::uint64_t blocked = 0;
        // 物理场确认过的空盒子。只要线段两端仍在盒里，整条线段就不会碰墙。
        JPH::AABox nearby{}, sight{};
        Vec3 position{}, target_eye{};
        bool crouched = false;
        std::uint16_t approach_yaw = 0;
        std::uint8_t cached_target_slot = UINT8_MAX;
        bool cached_has_los = false;
        bool crouch = false;
        bool aim_torso = false;
        bool initialized = false;
        bool steering = false;
        bool road_clear = false;
        std::uint16_t cached_obstacle_steer = 0;
    };
    std::array<BotCache, kMaxPlayers> bot_cache{};
    // 比较相邻两步的眼睛位置，识别重部署、瞬移和姿态突变。
    std::array<Vec3, kMaxPlayers> previous_eye{};
    BuildingMasks cached_masks{};
    SimInputCmd BotInput(std::size_t id, const WeaponCatalog& weapons, SlotList active, SlotList alive,
                         std::span<const SmokeZone> smoke);
    void SteerBot(std::size_t id, SimInputCmd& cmd) const;
    Vec3 ResolveDeployPosition(std::size_t slot_id, std::uint8_t spawn_id) const;
    bool FindDeployGround(std::size_t slot_id, Vec3 candidate, Vec3& result) const;
    void TickFlags(SlotList alive);
    // 机器人选目标与占点结算必须用同一个范围。
    float FlagRadius(std::size_t i) const {
        return ruleset.capture_radius_m > 0.0f ? ruleset.capture_radius_m : flag_radii[i];
    }
};

} // namespace sim::world_detail
