#pragma once

#include "tactical_rules.hpp"
#include "../ballistic_collision.hpp"

namespace sim::world_detail {

// 只有服务器判定命中，客户端预测只复用装备和计时逻辑。两边都按同一份目录查询参数。
class CombatBallistics {
public:
    CombatBallistics(const WorldConfig& cfg, const std::uint64_t& tick, JoltPhysicsHost& host,
                     CharacterLocomotion& characters, TacticalRules& rules)
        : config(cfg), server_tick(tick), physics(host), slots(characters), tactics(rules) {}

    bool LoadWeaponPack(std::span<const std::byte> bytes);
    bool SetWeaponCatalog(const WeaponCatalog& catalog);
    bool LoadAnimationPack(std::span<const std::byte> bytes);
    const WeaponCatalog& Weapons() const { return weapons; }
    const SimAnimLibrary& Animations() const { return animations; }

    void BeginTick();
    std::span<const SmokeZone> Smoke() const { return {smoke.data(), smoke_count}; }
    void Reset();
    void RecordHistory(std::uint64_t tick);
    // 只处理选装备，阵亡时也能调用，不会触发其他动作。
    void SelectWeapon(CharacterSlot& slot, const SimInputCmd& input) const;
    void TacticalWeapon(std::size_t slot_id, const SimInputCmd& input, bool server);
    void TryFire(std::size_t slot_id, const SimInputCmd& input);
    void StepProjectiles(SlotList alive);
    void Redeploy(std::size_t slot_id);
    std::span<const ProjectileState, kMaxProjectiles> Projectiles() const;
    std::span<const BallisticEvent> BallisticEvents() const;
    void WriteSnapshot(SimWorldSnapshot& out) const;

private:
    const WorldConfig& config;
    const std::uint64_t& server_tick;
    JoltPhysicsHost& physics;
    CharacterLocomotion& slots;
    TacticalRules& tactics;
    WeaponCatalog weapons{};
    static constexpr std::uint8_t kNoTarget = UINT8_MAX;

    // 历史按时间循环覆盖。投射物用游标找空位，特效只读前 event_count 项。
    // 这些数组跟随世界一次创建，正常步进只改内容，不向堆申请新空间。
    HistoryRing history_ring{};
    SimAnimLibrary animations;
    std::array<ProjectileState, kMaxProjectiles> projectiles{};
    // 位图按编号从小到大取出有效项。飞行结束的最后一小段还会显示一帧。
    using ProjectileMask = std::array<std::uint64_t, (kMaxProjectiles + 63) / 64>;
    ProjectileMask flying{}, visible{};
    // 与投射物池一一对应，复用槽位时一并写入发射点，供命中时计算距离。
    std::array<Vec3, kMaxProjectiles> projectile_spawn_positions{};
    std::size_t next_projectile = 0;
    std::size_t flying_count = 0;
    std::array<BallisticEvent, kMaxFxEventsPerTick> events{};
    std::size_t event_count = 0;
    std::array<SmokeZone, 16> smoke{};
    std::size_t smoke_count = 0;

    void UseGadget(std::size_t slot_id, const SimInputCmd& input);
    void Refill(CharacterSlot& slot) const;
    bool SpawnProjectile(std::size_t slot_id, const SimInputCmd& input, bool explosive,
                         ProjectileKind kind = ProjectileKind::Weapon);
    void LandSmoke(ProjectileState& projectile, Vec3 normal);
    void Detonate(ProjectileState& projectile, Vec3 normal, std::size_t target, SlotList alive);
    void StepProjectile(ProjectileState& projectile, JPH::Vec3Arg gravity, SlotList alive);
    void Splash(const ProjectileState& projectile, Vec3 normal, std::size_t direct_target,
                float radius, std::uint8_t damage, SlotList alive);
    void DamagePlayer(std::size_t player, const ProjectileState& projectile, const HistoricalHit& hit,
                      std::uint8_t damage);
    // 被击败和主动重部署共用倒地处理，区别是等待步数和事件来源。
    void BeginRespawn(std::size_t slot_id, std::uint16_t delay);
    void EmitFx(SimFxType type, const ProjectileState& projectile, Vec3 normal,
                std::uint8_t target = kNoTarget, std::uint8_t zone = 0, std::uint8_t damage = 0);
    void Collapse(std::uint64_t body_tag, const ProjectileState& projectile, Vec3 normal);
};

} // namespace sim::world_detail
