// 从 StepServer 看服务端一帧的顺序。这里只安排各子系统何时运行，并实现对外的 SimWorld 接口。
#include "sim/sim_world.hpp"
#include "combat_ballistics.hpp"
#include "client/player_presentation.hpp"

#include <algorithm>
#include <cassert>
#include <memory>

namespace sim {

struct SimWorld::Impl {
    // 按声明顺序构造、逆序销毁。物理场中的 JoltRuntime 必须比所有角色和刚体活得久。
    world_detail::JoltPhysicsHost physics;
    WorldConfig config;
    std::uint64_t server_tick = 0;
    world_detail::CharacterLocomotion slots;
    world_detail::TacticalRules tactics;
    world_detail::CombatBallistics combat;

    Impl(const WorldConfig& cfg, std::span<const std::byte> bytes)
        : physics(cfg, bytes), config(cfg), slots(physics, config, server_tick),
          tactics(config, server_tick, physics, slots),
          combat(config, server_tick, physics, slots, tactics) {
        if (config.tactical_gameplay) tactics.InitTactical(combat.Weapons());
    }

    // 客户端与服务端都能倒数和预选装备，只有服务端能决定复活的位置和时机。
    void AdvanceRespawnWait(world_detail::CharacterSlot& slot, const SimInputCmd& input,
                            std::uint64_t tick) const {
        slot.state.tick = tick;
        if (config.tactical_gameplay || (input.button_mask & SIM_BTN_MANUAL_DEPLOY)) {
            combat.SelectWeapon(slot, input);
        }
        if (slot.state.respawn_timer_ticks) --slot.state.respawn_timer_ticks;
    }

    void StepDeployment(std::size_t id, const SimInputCmd& input) {
        auto& slot = slots[id];
        const bool confirmed = tactics.ConfirmDeployment(id, input);
        if (slot.state.health) {
            // 本步刚进入冷却，下一步才开始扣重部署的剩余时间。
            if (confirmed) combat.Redeploy(id);
            return;
        }
        // 没有启动倒计时的旧场景角色保持倒地。把等待中的槽位交还电脑后仍可自动复活。
        if (slot.state.respawn_timer_ticks || slot.waiting_for_deploy || (input.button_mask & SIM_BTN_MANUAL_DEPLOY)) {
            AdvanceRespawnWait(slot, input, server_tick);
            tactics.TickRespawn(id, input, confirmed, combat.Weapons());
        }
    }
};

// 不提供地图字节时转调下一构造函数，将默认地图的处理集中到内部实现。
SimWorld::SimWorld(const WorldConfig& config)
    : SimWorld(config, {}) {}
// 把配置和地图交给 Impl 创建物理世界，外部代码无需管理 Jolt 对象。
SimWorld::SimWorld(const WorldConfig& config, std::span<const std::byte> bytes)
    : impl_(std::make_unique<Impl>(config, bytes)) {}

SimWorld::~SimWorld() = default;
SimWorld::SimWorld(SimWorld&&) noexcept = default;
SimWorld& SimWorld::operator=(SimWorld&&) noexcept = default;

// ============================================================================
// 核心区 · 固定步长推进（每步 1/60 秒）
// ============================================================================
void SimWorld::Step(const SimInputCmd& input) {
    StepClientLocal(0, input);
}

// 从这里顺读一帧权威模拟。世界先分配输入，再依槽位顺序移动角色和处理动作，最后根据这一帧的结果结算事件与比分。
// 调用方控制什么时候进来；函数内没有计时器或等待。每调用一次，游戏时间前进固定的 1/60 秒。
void SimWorld::StepServer(const PlayerInputs& inputs) {
    // 每步只扫一遍完整槽表。倒地的人还要处理部署，所以活跃名单比存活名单多。
    std::array<std::uint8_t, kMaxPlayers> active_slots, alive_slots;
    std::size_t active_count = 0, alive_count = 0;
    // 按槽号收集本帧参与模拟的角色；固定遍历顺序保证服务端与重放一致。
    for (std::size_t id = 0; id < kMaxPlayers; ++id) {
        const auto& state = impl_->slots[id].state;
        // 非活跃槽位不参与后续部署、移动、战斗或战术结算。
        if (!state.active) continue;
        active_slots[active_count++] = std::uint8_t(id);
        // 血量大于零时才加入存活名单；倒地的角色仍保留在活跃名单中。
        if (state.health) alive_slots[alive_count++] = std::uint8_t(id);
    }
    const world_detail::SlotList active{active_slots.data(), active_count};
    const auto alive = [&] { return world_detail::SlotList{alive_slots.data(), alive_count}; };
    // 第零服帧只保存初始状态，供本帧开始前的零帧回溯使用。
    if (impl_->server_tick == 0) {
        impl_->combat.RecordHistory(0);
    }
    const auto tick = ++impl_->server_tick;
    impl_->combat.BeginTick();
    impl_->physics.BeginTick();
    PlayerInputs effective = inputs;
    // 战术玩法会根据战场状态修正输入，但普通玩法直接沿用原始输入。
    if (impl_->config.tactical_gameplay) {
        impl_->tactics.PrepareTacticalInputs(inputs, effective, impl_->combat.Weapons(),
                                             active, alive(), impl_->combat.Smoke());
    }

    // 槽号顺序也是模拟规则的一部分。固定顺序使服务器和重放以相同次序看到其他角色的位置。
    // 一边移动一边更新存活名单。这样本步复活的角色也会参与命中和占点判定。
    alive_count = 0;
    // 沿固定槽号顺序依次处理部署、移动、射击，避免系统间出现非确定性。
    for (const auto slot_id : active) {
        auto& slot = impl_->slots[slot_id];
        // 先看这一步开始时角色是否存活。同一次确认只能复活或申请重部署，不能两件事都做。
        const auto& input = effective[slot_id];
        impl_->StepDeployment(slot_id, input);
        // 部署或复活成功后才进入本帧的移动和射击逻辑。
        if (slot.state.health > 0) {
            alive_slots[alive_count++] = slot_id;
            impl_->slots.StepSlot(slot, input, tick);
            impl_->combat.TryFire(slot_id, input);
        }
    }
    // 当前帧姿态也可用于零帧回溯。击杀在弹道结算时同步失效该行记录。
    impl_->combat.RecordHistory(tick);
    impl_->combat.StepProjectiles(alive());
    // 战术状态只在战术玩法启用时收尾结算。
    if (impl_->config.tactical_gameplay) {
        impl_->tactics.FinishTick(inputs, active, alive());
    }
    // 地形发生变化时刷新接触，并重新记录包含刷新结果的新历史帧。
    if (!impl_->physics.DestructionDiffs().empty()) {
        // 地形改变后要刷新角色的接触，历史也要保存刷新后的状态。
        impl_->slots.RefreshLiveContacts();
        impl_->combat.RecordHistory(tick);
    }
}

// 客户端预测沿用 StepSlot 计算本机人物运动；其他人的移动、伤害和比分等着服务端通过快照送达。
void SimWorld::StepClientLocal(std::size_t local_slot_id, const SimInputCmd& input) {
    assert(local_slot_id < kMaxPlayers);
    auto& slot = impl_->slots[local_slot_id];
    assert(input.client_tick == slot.state.tick + 1);
    if (slot.state.active && slot.state.health > 0) {
        impl_->slots.StepSlot(slot, input, input.client_tick);
        if (impl_->config.tactical_gameplay) impl_->combat.TacticalWeapon(local_slot_id, input, false);
    } else if (slot.state.active) {
        // 部署界面仍按输入帧号推进，预测倒计时和选装，等权威快照通知复活。
        impl_->AdvanceRespawnWait(slot, input, input.client_tick);
    } else {
        slot.state.tick = input.client_tick;
    }
    if (impl_->config.tactical_gameplay) {
        // 快照只带手中装备的弹量，其他弹匣跟随本机预测历史保存，不占网络带宽。
        impl_->slots.SavePredictedMagazines(local_slot_id, input.client_tick);
    }
}

// 不指定角色时约定读槽 0，方便最简单的单角色示例。
CharacterState SimWorld::GetCharacterState() const {
    return GetCharacterState(0);
}

// 取得该槽状态的一份副本。修改副本不会自动写回世界，传入的槽号须合法。
CharacterState SimWorld::GetCharacterState(std::size_t slot_id) const {
    assert(slot_id < kMaxPlayers);
    return impl_->slots[slot_id].state;
}

// 预测不结算伤害和回血。两端都还活着时，改血量不会改变角色的移动和接触。
void SimWorld::SetPredictedHealth(std::size_t slot_id, std::uint8_t health) {
    assert(slot_id < kMaxPlayers && health && impl_->slots[slot_id].state.health);
    impl_->slots[slot_id].state.health = health;
}

// 与无参读取接口配对，省略槽号时把给定状态写回槽 0。
void SimWorld::SetCharacterState(const CharacterState& state) {
    SetCharacterState(0, state);
}

// 外部可用这条入口配置新玩家或恢复权威状态。只有新激活或开局初始化时才记住出生位置，普通对账不会移动复活点。
void SimWorld::SetCharacterState(std::size_t slot_id, const CharacterState& state) {
    assert(slot_id < kMaxPlayers);
    auto& slot = impl_->slots[slot_id];
    // 外部可直接瞬移或重新激活角色。上一位置的视线和绕路方向已经不可靠。
    impl_->tactics.InvalidateBot(slot_id);
    if (!state.active) impl_->tactics.ReleaseController(slot_id);
    if (state.active && (!slot.state.active || (impl_->server_tick == 0 && state.tick == 0))) {
        slot.spawn_position = state.position;
    }
    impl_->slots.SetSlotState(slot_id, state, impl_->combat.Weapons());
}

// ============================================================================
// 资源加载与查询：动作包、武器包与地图元数据
// ============================================================================
// 动作包和武器包只能在第一步服务端模拟前替换，检查集中在管理这些资源的战斗子系统内。
bool SimWorld::LoadAnimationPack(std::span<const std::byte> bytes) {
    return impl_->combat.LoadAnimationPack(bytes);
}

// 从烘焙好的 weapons.simwep 字节流加载主武器数值表。
bool SimWorld::LoadWeaponPack(std::span<const std::byte> bytes) {
    return impl_->combat.LoadWeaponPack(bytes);
}

// 直接复制已解析好的武器目录（常用于单机模式把客户端的武器目录同步给本地权威世界）。
bool SimWorld::SetWeaponCatalog(const WeaponCatalog& catalog) {
    return impl_->combat.SetWeaponCatalog(catalog);
}

// 查询当前已加载的主武器数量、单把武器参数以及武器包 CRC64。
std::size_t SimWorld::WeaponCount() const { return impl_->combat.Weapons().Count(); }
const WeaponSpec& SimWorld::WeaponAt(std::size_t id) const { return impl_->combat.Weapons().At(id); }
std::uint64_t SimWorld::GetWeaponsCRC64() const { return impl_->combat.Weapons().Crc64(); }

// 查询当前地图的校验值、格式版本（1 或 2）、静态碰撞体数量、主题名与默认模式名。
std::uint64_t SimWorld::GetMapCRC64() const { return impl_->physics.MapCrc(); }
std::uint16_t SimWorld::GetMapVersion() const { return impl_->physics.Map().format_version; }
std::size_t SimWorld::MapStaticCount() const { return impl_->physics.StaticCount(); }
const char* SimWorld::MapThemeId() const { return impl_->physics.Map().theme_id; }
const char* SimWorld::MapDefaultMode() const { return impl_->physics.Map().default_mode; }

// 以下三个接口只借出数组中真正填过的有效切片（std::span），零拷贝、零堆分配。
// 分别返回地图据点（旗点）、双方出生区域以及单机试玩的精确出生点。
std::span<const MapFlag> SimWorld::MapFlags() const {
    const auto& map = impl_->physics.Map();
    return {map.flags.data(), map.flag_count};
}

std::span<const MapSpawnZone> SimWorld::MapSpawnZones() const {
    const auto& map = impl_->physics.Map();
    return {map.spawn_zones.data(), map.spawn_zone_count};
}

std::span<const MapSpawnPoint> SimWorld::MapLocalSpawns() const {
    const auto& map = impl_->physics.Map();
    return {map.local_spawns.data(), map.local_spawn_count};
}

// ============================================================================
// 建筑破坏与弹道查询
// ============================================================================
// 查询可破坏建筑栋数以及每栋楼当前的 64 位存活掩码（某位为 1 表示该墙块还在）。
std::size_t SimWorld::BuildingCount() const { return impl_->physics.BuildingCount(); }
const BuildingMasks& SimWorld::GetBuildingMasks() const { return impl_->physics.Masks(); }

// 校验外部传入的建筑掩码是否合法（不能出现超过本栋楼实际构件数的非法位）。
bool SimWorld::CanApplyBuildingMasks(const BuildingMasks& masks) const {
    return impl_->physics.CanApplyBuildingMasks(masks);
}

// 强制把场景建筑同步到指定掩码（客户端收到权威快照或回滚重演时调用）。
void SimWorld::ApplyBuildingMasks(const BuildingMasks& masks) {
    impl_->physics.ApplyBuildingMasks(masks);
}

// 查询场上飞行中的弹体数组、本步产生的弹道命中/爆炸事件、本步新增的建筑倒塌差异。
std::span<const ProjectileState, kMaxProjectiles> SimWorld::Projectiles() const {
    return impl_->combat.Projectiles();
}

std::span<const BallisticEvent> SimWorld::BallisticEvents() const {
    return impl_->combat.BallisticEvents();
}

std::span<const SimDestructionDiff> SimWorld::DestructionDiffs() const {
    return impl_->physics.DestructionDiffs();
}

// 重置沿用已创建的地图和刚体，在原服务端帧号继续。retained_slot 保留位置，其他激活角色回出生点，建筑、事件和对局统计分别复位。
void SimWorld::ResetArena(std::size_t retained_slot) {
    impl_->slots.ClearPredictedMagazines();
    impl_->physics.ResetBuildings();
    for (std::size_t i = 0; i < kMaxPlayers; ++i) {
        auto& slot = impl_->slots[i];
        // 即使要保留这个角色的位置，也要恢复生命和碰撞。
        slot.waiting_for_deploy = false;
        slot.magazines = {};
        slot.last_damage_tick = slot.life_start_tick = impl_->server_tick;
        slot.primary_cooldown = slot.explosive_cooldown = 0;
        slot.gadget_ready_tick = 0;
        if (!slot.state.active) continue;
        CharacterState state{.tick = impl_->server_tick, .position = slot.spawn_position};
        if (i == retained_slot) {
            state = slot.state;
            state.health = 100;
            state.respawn_timer_ticks = 0;
        }
        if (impl_->config.tactical_gameplay) state.tactical.weapon = slot.state.tactical.weapon;
        impl_->slots.SetSlotState(i, state, impl_->combat.Weapons());
    }
    impl_->slots.RefreshLiveContacts();
    impl_->tactics.ResetTactical(impl_->combat.Weapons());
    impl_->combat.Reset();
}

// 这里将本步权威结果整理为可供网络层编码的结构体。同一服务器时间可对不同接收者填入不同的输入确认号。
void SimWorld::WriteSnapshot(SimWorldSnapshot& out, std::uint32_t ack_tick) const {
    out.server_tick = std::uint32_t(impl_->server_tick);
    out.ack_client_tick_for_receiver = ack_tick;
    out.map_crc64 = GetMapCRC64();
    out.player_count = 0;
    for (std::size_t slot_id = 0; slot_id < kMaxPlayers; ++slot_id) {
        const auto& state = impl_->slots[slot_id].state;
        if (!state.active) {
            continue;
        }
        const auto animation = PlayerAnimation(state);
        auto& player = out.players[out.player_count++];
        const auto frame = impl_->server_tick % impl_->combat.Animations().FrameCount(animation);
        WritePlayerSnapshot(player, std::uint8_t(slot_id), state, animation, std::uint16_t(frame));
    }
    out.building_count = std::uint32_t(BuildingCount());
    const auto& masks = GetBuildingMasks();
    std::copy(masks.begin(), masks.end(), out.building_alive_masks);
    impl_->combat.WriteSnapshot(out);
}

// ============================================================================
// 战术征服规则配置、槽位配装与 HUD 导出
// ============================================================================
// 基础世界第一次收到战术模式状态时，在此启用额外的对局规则。重复调用不会重新初始化已积累的票数和角色状态。
void SimWorld::EnableTacticalGameplay() {
    if (!impl_->config.tactical_gameplay) {
        impl_->config.tactical_gameplay = true;
        impl_->tactics.InitTactical(impl_->combat.Weapons());
    }
}

// 开局前配置模式规则（复活倒计时、扣票间隔、友军伤害开关等）。
bool SimWorld::ConfigureRuleset(const MatchRuleset& ruleset) {
    return impl_->tactics.ConfigureRuleset(ruleset);
}

// 开局前设置两队初始兵力票数（例如标准征服 200 票、快速征服 100 票）。
bool SimWorld::ConfigureTickets(std::uint16_t tickets) {
    return impl_->tactics.ConfigureTickets(tickets);
}

// 开局前设置据点（旗点）中心坐标列表。
bool SimWorld::ConfigureFlags(std::span<const Vec3> centers) {
    return impl_->tactics.ConfigureFlags(centers);
}

// 配置指定玩家槽位的阵营（红/蓝）、小队编号、是否由 AI 操控以及初始主武器编号。
bool SimWorld::ConfigureSlot(std::size_t slot, std::uint8_t team, std::uint8_t squad,
                             bool ai, std::uint8_t weapon) {
    return impl_->tactics.ConfigureSlot(slot, team, squad, ai, weapon, impl_->combat.Weapons());
}

// 开局前配置指定槽位的战术道具（0..3）与被动技能掩码（0..15）。开局推进后禁止修改。
bool SimWorld::ConfigureSlotLoadout(std::size_t slot, std::uint8_t gadget_id, std::uint8_t perk_flags) {
    if (!impl_->config.tactical_gameplay || impl_->server_tick || slot >= kMaxPlayers ||
        gadget_id > 3 || perk_flags > 15) return false;
    impl_->slots[slot].loadout = {static_cast<world_detail::Gadget>(gadget_id), perk_flags, true};
    return true;
}

// 查询某名真人玩家（leader）当前实际正在操控的士兵槽号（按 Q 切换小队成员后会改变）。
std::size_t SimWorld::ControlledSlot(std::size_t leader) const {
    return impl_->tactics.ControlledSlot(leader);
}

// 按指定本机槽位视角组装战术 HUD 数据（票数、旗点占领进度、计分板与个人弹药）。
SimMatchHudState SimWorld::MatchHud(std::size_t local_slot) const {
    return impl_->tactics.MatchHud(local_slot);
}

// 写出完整战术快照：基础快照对所有人共用，战术信息按当前收件人实际控制的槽位填写。
void SimWorld::WriteTacticalSnapshot(SimTacticalSnapshot& out, std::uint32_t ack_tick,
                                     std::size_t leader) const {
    WriteSnapshot(out.base, ack_tick);
    WriteTacticalDetails(out, leader);
}

// 只填写战术快照里的战术扩展字段（旗点、比分、本机主武器/道具状态等）。
void SimWorld::WriteTacticalDetails(SimTacticalSnapshot& out, std::size_t leader) const {
    impl_->tactics.WriteTacticalSnapshot(out, leader);
}

// ============================================================================
// 热重载专用：保存、校验与恢复本机角色在 Jolt 中的物理接触状态
// ============================================================================
// 本地热重载还要保存 Jolt 地面接触等额外数据，这些字节只用于换 DLL，不随网络快照发送。
void SimWorld::SaveLocalPhysics(std::size_t slot_id, LocalPhysicsState& state) const {
    impl_->slots.SaveLocalPhysics(slot_id, state);
}

bool SimWorld::IsValidLocalPhysics(std::size_t slot_id, const LocalPhysicsState& state) const {
    return impl_->slots.IsValidLocalPhysics(slot_id, state);
}

void SimWorld::RestoreLocalPhysics(std::size_t slot_id, const LocalPhysicsState& state) {
    impl_->slots.RestoreLocalPhysics(slot_id, state);
}

} // namespace sim
