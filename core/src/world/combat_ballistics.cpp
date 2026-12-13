// 服务端战斗结算。按 StepServer 的调用顺序阅读即可。
// 输入 → TryFire 检查计时与空槽 → 记录本步姿态 → StepProjectiles 查询相交 → 写回事件。
// 客户端只预测本机的装备状态，命中、建筑变化和比分由服务端统一决定。
#include "combat_ballistics.hpp"
#include "client/player_presentation.hpp"

#include <Jolt/Math/Trigonometry.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/RayCast.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace sim::world_detail {
namespace {

constexpr std::uint64_t kProjectileLifetimeTicks = 600;
constexpr std::uint64_t kFragFuseTicks = 90;
constexpr float kFragRadius = 5.0f;
constexpr std::uint8_t kFragDamage = 100;

// 爆炸和落石都先乘再除，最后才舍去小数。
std::uint8_t AreaDamage(const CharacterSlot& slot, std::uint8_t damage) {
    return slot.loadout.Has(FlakArmor) ? std::uint8_t(damage * 65 / 100) : damage;
}

// 事件中的伤害只有一个字节。先限制范围再转类型，防止大数绕回很小的数。
std::uint8_t ClampU8(int value) {
    return std::uint8_t(std::clamp(value, 0, 255));
}

// 伤害只在命中时计算一次。按发射位置量距离，角色在弹体飞行期间移动也不会改变结果。
std::uint8_t DirectDamage(const ProjectileState& projectile, const WeaponSpec& w,
                          std::uint8_t zone, Vec3 spawn) {
    if (!projectile.tactical) {
        constexpr std::array<std::uint8_t, 4> damage_by_zone{0, 68, 34, 25};
        return damage_by_zone[zone];
    }

    float damage = float(w.damage);
    if (!projectile.explosive && w.muzzle_speed_mps < 800.0f) {
        // 近处保持原值，超过远端距离后也不再降低。两点之间按走过的比例线性减伤。
        const bool short_range = w.muzzle_speed_mps < 500.0f;
        const float near_m = short_range ? 25.0f : 45.0f;
        const float far_m = short_range ? 60.0f : 100.0f;
        const float distance = std::sqrt(DistanceSq(spawn, projectile.position));
        const float progress = std::clamp((distance - near_m) / (far_m - near_m), 0.0f, 1.0f);
        damage *= 1.0f - (short_range ? 0.40f : 0.25f) * progress;
    }
    // 沿用旧的取整规则。四肢向下取整时加一个很小的量，防止整数被浮点误差减去一点。
    if (zone == 3) return ClampU8(int(std::floor(damage * w.limb_multiplier + 1e-4f)));
    if (zone == 1) damage *= w.headshot_multiplier;
    return ClampU8(int(std::lround(damage)));
}

// 环形缓冲区像一本只有 32 页的日历，第 32 步直接覆盖第 0 页。
// 页数是 2 的幂时，保留步号的低几位就等于取余。允许回看的范围必须小于整圈。
static_assert(std::has_single_bit(kHistoryTicks) && kMaxRewindTicks < kHistoryTicks);
constexpr std::size_t HistoryIndex(std::uint64_t tick) {
    return tick & (kHistoryTicks - 1);
}

} // namespace

// 先在临时目录完整校验，再一次性替换。坏文件不会改动当前武器或任何角色的弹药。
bool CombatBallistics::LoadWeaponPack(std::span<const std::byte> bytes) {
    if (server_tick != 0) return false;
    WeaponCatalog catalog;
    return catalog.Load(bytes) && SetWeaponCatalog(catalog);
}

bool CombatBallistics::SetWeaponCatalog(const WeaponCatalog& catalog) {
    if (server_tick != 0) return false;
    weapons = catalog;
    if (config.tactical_gameplay) {
        // 开局前可以先配角色再换包。新目录中没有旧编号时，At 会安全地选回第 0 项。
        for (std::size_t i = 0; i < kMaxPlayers; ++i) {
            auto& slot = slots[i];
            slot.magazines = {};
            auto& t = slot.state.tactical;
            const auto& spec = weapons.At(t.weapon);
            t.weapon = spec.id;
            t.ammo = spec.ammo;
        }
    }
    return true;
}

void CombatBallistics::BeginTick() {
    event_count = 0;
    // 烟区在本步的机器人决策之后生成，因此从下一步起完整遮挡 480 次。
    std::size_t kept = 0;
    for (std::size_t i = 0; i < smoke_count; ++i) {
        if (server_tick <= smoke[i].last_tick) smoke[kept++] = smoke[i];
    }
    smoke_count = kept;
}

void CombatBallistics::Reset() {
    projectiles.fill({});
    flying.fill(0);
    visible.fill(0);
    smoke_count = 0;
    flying_count = next_projectile = event_count = 0;
    RecordHistory(server_tick);
}

// 未启用战术规则时，两种游戏动作各有独立冷却。只有从池中成功取得槽位才启动冷却，池满时保留下一步再尝试的机会。
void CombatBallistics::TryFire(std::size_t slot_id, const SimInputCmd& input) {
    if (config.tactical_gameplay) {
        TacticalWeapon(slot_id, input, true);
        return;
    }
    auto& slot = slots[slot_id];
    if (slot.primary_cooldown > 0) {
        --slot.primary_cooldown;
    }
    if (slot.explosive_cooldown > 0) {
        --slot.explosive_cooldown;
    }
    if (slot.primary_cooldown == 0 && (input.button_mask & SIM_BTN_FIRE_PRIMARY) &&
        SpawnProjectile(slot_id, input, false)) {
        slot.primary_cooldown = 6;
    }
    if (slot.explosive_cooldown == 0 && (input.button_mask & SIM_BTN_FIRE_EXPLOSIVE) &&
        SpawnProjectile(slot_id, input, true)) {
        slot.explosive_cooldown = 45;
    }
}

// 部署界面也能预选装备。阵亡时重新选同一件也要显示满弹匣，存活时重复点击则不能补弹。
void CombatBallistics::SelectWeapon(CharacterSlot& slot, const SimInputCmd& input) const {
    if (!(input.button_mask & SIM_BTN_SELECT_WEAPON)) return;
    // 低两位和高三位合成五位编号。例如低位为 0、高位为 1，选中的就是第 4 号。
    // 确认部署时高三位属于出生点，必须沿用旧指令只读低两位的约定。
    const auto low = (input.button_mask & SIM_BTN_WEAPON_MASK) >> 9;
    const auto high = (input.button_mask & SIM_BTN_WEAPON_HIGH_MASK) >> SIM_BTN_WEAPON_HIGH_SHIFT;
    const auto selected = std::uint8_t((input.button_mask & SIM_BTN_DEPLOY_CONFIRM) ? low : (low | (high << 2)));
    if (selected >= weapons.Count()) return;
    auto& t = slot.state.tactical;
    const auto& next = weapons.At(selected);
    if (!slot.state.health) {
        // 部署菜单只预览下一条生命的装备，不沿用倒地前的计时或弹量。
        t.weapon = selected;
        t.ammo = next.ammo;
        t.fire_cooldown = t.reload_ticks = t.recoil_q16 = 0;
        return;
    }
    if (selected == t.weapon) return;

    // 收起时存下真实剩余量，空弹匣也要记住。切换会中断换弹，但射击间隔和后坐力继续正常消退。
    auto& saved = slot.magazines;
    const auto old = weapons.At(t.weapon).id;
    saved.weapon_ammo[old] = t.ammo;
    saved.weapon_ammo_initialized_mask |= UINT64_C(1) << old;
    const bool used = (saved.weapon_ammo_initialized_mask & (UINT64_C(1) << selected)) != 0;
    t.weapon = selected;
    t.ammo = used ? saved.weapon_ammo[selected] : next.ammo;
    t.reload_ticks = 0;
    // 第一次选中允许同一步开火。再次取出时短暂举枪，已有的更长举枪时间也不能被缩短。
    if (used) t.raise_ticks = std::max(t.raise_ticks, std::uint8_t(std::min(4u, unsigned(next.raise_ticks))));
}

// 没用过的装备第一次取出时本来就是满的。只更新已经保存过的弹匣，并结束手中的换弹。
void CombatBallistics::Refill(CharacterSlot& slot) const {
    auto& t = slot.state.tactical;
    t.ammo = weapons.At(t.weapon).ammo;
    t.reload_ticks = 0;
    auto& saved = slot.magazines;
    for (auto mask = saved.weapon_ammo_initialized_mask; mask; mask &= mask - 1) {
        const auto id = std::size_t(std::countr_zero(mask));
        saved.weapon_ammo[id] = weapons.At(id).ammo;
    }
}

void CombatBallistics::UseGadget(std::size_t slot_id, const SimInputCmd& input) {
    auto& slot = slots[slot_id];
    if (server_tick < slot.gadget_ready_tick) return;
    const auto gadget = slot.loadout.gadget;
    switch (gadget) {
    case Gadget::Medkit:
        slot.state.health = std::uint8_t(std::min(100, slot.state.health + 35));
        slot.last_damage_tick = server_tick;
        break;
    case Gadget::AmmoCrate:
        for (std::size_t i = 0; i < kMaxPlayers; ++i) {
            auto& other = slots[i];
            if (other.state.active && other.state.health && tactics.SameTeam(i, slot_id) &&
                DistanceSq(slot.state.position, other.state.position) <= 5.0f * 5.0f) Refill(other);
        }
        break;
    case Gadget::Frag:
    case Gadget::Smoke:
        // 如果池满，下一次按下仍可尝试，不白白消耗道具。
        if (!SpawnProjectile(slot_id, input, gadget == Gadget::Frag,
                gadget == Gadget::Frag ? ProjectileKind::Frag : ProjectileKind::Smoke)) return;
        break;
    }
    slot.gadget_ready_tick = server_tick + (gadget == Gadget::Frag ? 720 : 900);
}

// 本地预测与服务端共用装备状态机，所以弹药和换弹进度能立刻显示。server 参数控制是否还要在权威世界中生成游戏投射物。
void CombatBallistics::TacticalWeapon(std::size_t slot_id, const SimInputCmd& input, bool server) {
    auto& slot = slots[slot_id];
    SelectWeapon(slot, input);
    auto& t = slot.state.tactical;
    const auto& w = weapons.At(t.weapon);
    // 移动和装备都要看上一步的按键。即使本步正在翻越或换弹，也要记住这次按下。
    const auto previous = t.previous_buttons;
    t.previous_buttons = input.button_mask;
    // 低头在指令里按无符号整数传输。先还原正负，再用较宽的整数相加，防止越过竖直方向。
    const auto pitch = [&] {
        const int angle = std::int16_t(input.pitch_q16) + int(t.recoil_q16);
        return std::uint16_t(std::clamp(angle, -16200, 16200));
    };
    t.recoil_q16 = std::uint16_t(t.recoil_q16 * 7u / 8u);
    slot.state.pitch_q16 = pitch();
    // 旧场景没有配道具，仍可用副键触发爆炸型主装备。配过道具后两个键各自检测按下的瞬间。
    const bool legacy_trigger = w.IsExplosive() && !slot.loadout.configured;
    if (server && !legacy_trigger && (input.button_mask & ~previous & SIM_BTN_FIRE_EXPLOSIVE))
        UseGadget(slot_id, input);
    // 这里的射击冷却每个模拟步消耗 2 个计数单位。剩 1 时本步会多跨过 1 个单位，把它从下次冷却扣除，才能维持非整数步的平均间隔。
    const unsigned overshoot = t.fire_cooldown == 1 ? 1 : 0;
    t.fire_cooldown = t.fire_cooldown > 2 ? t.fire_cooldown - 2 : 0;
    const bool vaulting = t.stance == SIM_STANCE_VAULT || t.vault_ticks != 0;
    if (t.raise_ticks) --t.raise_ticks;
    if (vaulting) t.raise_ticks = std::uint8_t(w.raise_ticks);
    else if (t.stance == SIM_STANCE_SPRINT || t.stance == SIM_STANCE_CROUCH_SPRINT)
        t.raise_ticks = std::max(t.raise_ticks, std::uint8_t(w.raise_ticks));
    if (t.reload_ticks) {
        if (--t.reload_ticks == 0) t.ammo = w.ammo;
        return;
    }
    // 已经开始的换弹可以倒数，双手撑墙时不能开始新动作，最后一步落脚也一样。
    if (vaulting) return;
    if ((input.button_mask & SIM_BTN_RELOAD) && t.ammo < w.ammo) {
        t.reload_ticks = slot.loadout.Has(FastReload)
            ? std::uint16_t(std::max(1, w.reload_ticks * 3 / 4)) : w.reload_ticks;
        return;
    }
    // 非自动装备必须先松开，再按下才算下一次。
    const auto trigger = SIM_BTN_FIRE_PRIMARY | (legacy_trigger ? SIM_BTN_FIRE_EXPLOSIVE : 0);
    const bool fire = (input.button_mask & trigger) && (w.IsAutomatic() || !(previous & trigger));
    if (fire && !t.raise_ticks && !t.fire_cooldown && t.ammo &&
        (!server || SpawnProjectile(slot_id, input, w.IsExplosive()))) {
        --t.ammo;
        t.fire_cooldown = std::uint16_t(w.fire_interval_half_ticks - overshoot);
        t.recoil_q16 = std::uint16_t(std::min(2048u, unsigned(t.recoil_q16) + w.recoil_q16));
        slot.state.pitch_q16 = pitch();
    }
}

// 定长池装满就返回 false。还有空位时从上次游标继续找，把这一帧的状态写入已空闲的槽，无需为每个游戏对象新分配内存。
bool CombatBallistics::SpawnProjectile(std::size_t slot_id, const SimInputCmd& input, bool explosive,
                                       ProjectileKind kind) {
    if (flying_count == kMaxProjectiles) {
        return false;
    }
    while (projectiles[next_projectile].active) {
        next_projectile = (next_projectile + 1) % kMaxProjectiles;
    }
    const auto index = next_projectile;
    flying[index / 64] |= UINT64_C(1) << (index % 64);
    auto& projectile = projectiles[index];
    next_projectile = (next_projectile + 1) % kMaxProjectiles;
    ++flying_count;

    // 现有输入帧号是 64 位。先比较再相减，拒绝未来帧和溢出的回绕差值。
    const bool thrown = kind != ProjectileKind::Weapon;
    const bool future = thrown || input.view_interp_tick > server_tick;
    const std::uint64_t age = future ? 0 : server_tick - input.view_interp_tick;
    const std::uint8_t rewind = std::uint8_t(std::min(age, std::uint64_t(kMaxRewindTicks)));
    const std::uint8_t alpha = !future && age < kMaxRewindTicks ? input.view_interp_alpha_q8 : 0;
    const float yaw = input.yaw_q16 * kQ16Radians;
    const auto& tactical = slots[slot_id].state.tactical;
    // 发射使用本步已经限幅的角度。新增加的后坐力在发射后才写回角色。
    const auto view_pitch = thrown ? input.pitch_q16 : slots[slot_id].state.pitch_q16;
    const float pitch = (config.tactical_gameplay ? int(std::int16_t(view_pitch))
                                                  : int(input.pitch_q16)) * kQ16Radians;
    const float horizontal = JPH::Cos(pitch);
    const JPH::Vec3 direction(JPH::Sin(yaw) * horizontal, JPH::Sin(pitch), JPH::Cos(yaw) * horizontal);
    const auto& state = slots[slot_id].state;
    const Vec3 muzzle{state.position.x,
                      state.position.y + (state.crouched ? kCrouchedMuzzleHeight : kStandingMuzzleHeight),
                      state.position.z};
    // 同一个池下标同时保存起点和飞行状态。池槽复用时一定要把两者一起覆盖。
    projectile_spawn_positions[index] = muzzle;
    const float speed = thrown ? 22.0f : config.tactical_gameplay ? weapons.At(tactical.weapon).muzzle_speed_mps
                                                                  : (explosive ? 85.0f : 650.0f);
    projectile = {
        .position = muzzle, .previous_position = muzzle,
        .velocity = ToSimVec(direction * speed),
        .spawn_tick = server_tick, .shooter_slot = std::uint8_t(slot_id),
        .rewind_ticks = rewind, .rewind_alpha_q8 = alpha, .explosive = explosive, .active = true,
        .weapon = tactical.weapon, .tactical = config.tactical_gameplay, .kind = kind
    };
    if (!thrown) EmitFx(SIM_FX_MUZZLE_FLASH, projectile, ToSimVec(direction));
    return true;
}

bool CombatBallistics::LoadAnimationPack(std::span<const std::byte> bytes) {
    // 历史帧的动作索引需在整局使用同一份姿态库。
    return server_tick == 0 && animations.Load(bytes);
}

void CombatBallistics::RecordHistory(std::uint64_t tick) {
    // 每一行代表一个服务端步，每一列对应一个角色。32 行循环覆写，因此不会随对局时长不断增加历史内存。
    auto& frame = history_ring[HistoryIndex(tick)];
    for (std::size_t index = 0; index < kMaxPlayers; ++index) {
        const auto& state = slots[index].state;
        // 环形表里可能还留有上一圈的姿态。只要标记失效，就不必重算动作和帧号。
        if (!state.active || !state.health) {
            frame[index].alive = 0;
            continue;
        }
        const auto action = PlayerAnimation(state);
        frame[index] = {
            .pos_x = state.position.x, .pos_y = state.position.y, .pos_z = state.position.z,
            .yaw_q16 = state.yaw_q16, .pitch_q16 = state.pitch_q16,
            .anim_id = std::uint16_t(action),
            .anim_frame = std::uint16_t(tick % animations.FrameCount(action)),
            .stance = std::uint8_t(state.crouched), .alive = 1,
            .cylinder_height = state.crouched ? 1.35f : 1.95f
        };
    }
}

// flying_count 为零时跳过整池扫描。有在途对象时依次推进，每个对象在本步结束时失活就从计数减一。
void CombatBallistics::StepProjectiles(SlotList alive) {
    visible = flying;
    if (flying_count == 0) {
        return;
    }
    const auto gravity = physics.System().GetGravity();
    for (std::size_t word = 0; word < flying.size(); ++word) {
        for (auto bits = flying[word]; bits; bits &= bits - 1) {
            const auto bit = std::countr_zero(bits);
            auto& projectile = projectiles[word * 64 + bit];
            StepProjectile(projectile, gravity, alive);
            if (!projectile.active) {
                flying[word] &= ~(UINT64_C(1) << bit);
                --flying_count;
            }
        }
    }
}

void CombatBallistics::LandSmoke(ProjectileState& projectile, Vec3 normal) {
    projectile.active = false;
    // 数组按生成顺序排列。第十七个烟区出现时，优先腾出最早一个的位置。
    if (smoke_count == smoke.size()) {
        std::move(smoke.begin() + 1, smoke.end(), smoke.begin());
        --smoke_count;
    }
    smoke[smoke_count++] = {projectile.position, server_tick + 480};
    // 沿用现有落点事件驱动画面和声音，不增添网络字段。
    EmitFx(SIM_FX_IMPACT_WORLD, projectile, normal);
}

void CombatBallistics::Detonate(ProjectileState& projectile, Vec3 normal, std::size_t target, SlotList alive) {
    projectile.active = false;
    EmitFx(SIM_FX_IMPACT_WORLD, projectile, normal);
    // 直击只算一次，周围的人按距离和遮挡计算。先结算遮挡，再改变建筑。
    if (target != kMaxPlayers) {
        DamagePlayer(target, projectile, {.normal = normal, .hit_zone = 2},
                     AreaDamage(slots[target], kFragDamage));
    }
    Splash(projectile, normal, target, kFragRadius, kFragDamage, alive);
    const auto tag = physics.NearestVisiblePiece(projectile.position, kFragRadius);
    if (tag) Collapse(tag, projectile, normal);
}

// 每个固定步用上一位置到候选新位置的一段线做游戏碰撞查询。先取当前地图能走多远，再在允许的线段上比较角色历史姿态。
void CombatBallistics::StepProjectile(ProjectileState& projectile, JPH::Vec3Arg gravity, SlotList alive) {
    const auto age = server_tick - projectile.spawn_tick + 1;
    const bool thrown = projectile.kind != ProjectileKind::Weapon;
    projectile.previous_position = projectile.position;
    projectile.last_step_tick = server_tick;
    if (projectile.resting) {
        if (age >= kFragFuseTicks) Detonate(projectile, {}, kMaxPlayers, alive);
        return;
    }
    // 用发射时保存的编号查目录，飞行途中切换装备不会改写已经生成的游戏对象。
    const auto& w = weapons.At(projectile.weapon);
    const float drag = thrown ? 0.0f : projectile.tactical ? w.drag : (projectile.explosive ? 0.02f : 0.08f);
    const auto& old_velocity = projectile.velocity;
    const auto velocity = JPH::Vec3(old_velocity.x, old_velocity.y, old_velocity.z) *
                          (1.0f - drag * SimWorld::kFixedDeltaTime) + gravity * SimWorld::kFixedDeltaTime;
    projectile.velocity = ToSimVec(velocity);
    const auto start = projectile.position;
    const JPH::RRayCast ray(JPH::RVec3(start.x, start.y, start.z), velocity * SimWorld::kFixedDeltaTime);
    JPH::RayCastResult environment;
    const bool hit_world = physics.System().GetNarrowPhaseQuery().CastRay(
        ray, environment, JPH::SpecifiedBroadPhaseLayerFilter(BroadPhaseLayers::NON_MOVING),
        JPH::SpecifiedObjectLayerFilter(Layers::NON_MOVING));
    // 先把本步移动看成一小段线，t_env 是到第一个静态障碍走完的比例；没有障碍时取 1，代表能走完整段。
    const float t_env = hit_world ? environment.mFraction : 1.0f;

    // 延迟补偿（Lag-Comp Rewind）只回看角色的历史副本，场景仍使用上面的当前查询。
    // 例如输入落后 3 步，第 100 步看 97 和 98 两行，第 101 步就看 98 和 99 两行。
    // alpha 表示在这两行之间走了多远。没有下一行时就只取当前行。
    const auto t_eval = server_tick - projectile.rewind_ticks;
    const auto t_next = t_eval < server_tick ? t_eval + 1 : t_eval;
    const float alpha = t_next != t_eval ? float(projectile.rewind_alpha_q8) / 255.0f : 0.0f;
    const auto& a = history_ring[HistoryIndex(t_eval)];
    const auto& b = history_ring[HistoryIndex(t_next)];
    std::size_t target = kMaxPlayers;
    HistoricalHit best{.fraction = hit_world ? 1.0f : std::numeric_limits<float>::infinity()};
    // 战术模式的爆炸物也会直击角色。旧测试场的爆炸物仍然只在碰到场景时停下。
    if (projectile.kind != ProjectileKind::Smoke && (projectile.tactical || !projectile.explosive) && t_env > 0.0f) {
        // 角色命中检测仅查询墙前的这段路径。回看的是模拟保存的玩家历史姿态，跳过重生之前的记录，避免上一条生命影响本次判定。
        const auto segment = ToSimVec(ray.mDirection * t_env);
        // 线段只建一次包围盒。回溯时要包住两帧之间的位移，不能拿当前坐标排除过去的命中。
        const auto bounds = JPH::AABox::sFromTwoPoints(ray.mOrigin, ray.GetPointOnRay(t_env));
        for (auto player : alive) {
            const auto& slot = slots[player];
            if (player == projectile.shooter_slot || !slot.state.health || t_eval < slot.life_start_tick ||
                (projectile.tactical && (thrown || !tactics.Rules().friendly_fire) &&
                 tactics.SameTeam(player, projectile.shooter_slot))) {
                continue;
            }
            const auto& first = a[player];
            if (!first.alive) continue;
            const auto& second = b[player].alive ? b[player] : first;
            const float radius = std::max(first.cylinder_radius, second.cylinder_radius);
            if (std::max(first.pos_x, second.pos_x) + radius < bounds.mMin.GetX() ||
                std::min(first.pos_x, second.pos_x) - radius > bounds.mMax.GetX() ||
                std::max(first.pos_z, second.pos_z) + radius < bounds.mMin.GetZ() ||
                std::min(first.pos_z, second.pos_z) - radius > bounds.mMax.GetZ() ||
                std::min(first.pos_y, second.pos_y) > bounds.mMax.GetY() ||
                std::max(first.pos_y, second.pos_y) + std::max(first.cylinder_height, second.cylinder_height)
                    < bounds.mMin.GetY()) continue;
            const auto hit = CastHistoricalPose(start, segment, first, second, alpha, animations);
            if (hit.hit_zone != 0 && hit.fraction < best.fraction) {
                best = hit;
                target = player;
            }
        }
    }
    // 角色命中点的比例是相对墙前这一段计算的。乘回 t_env 才得到相对本步完整路径的落点。
    const auto end = ray.GetPointOnRay(target != kMaxPlayers ? t_env * best.fraction : t_env);
    projectile.position = {float(end.GetX()), float(end.GetY()), float(end.GetZ())};
    if (target == kMaxPlayers && !hit_world) {
        if (projectile.kind == ProjectileKind::Frag && age >= kFragFuseTicks)
            Detonate(projectile, {}, target, alive);
        else projectile.active = age < kProjectileLifetimeTicks;
        return;
    }

    Vec3 normal{};
    std::uint64_t body_tag = 0;
    if (target == kMaxPlayers) {
        const JPH::BodyLockRead body(physics.System().GetBodyLockInterface(), environment.mBodyID);
        if (body.Succeeded()) {
            normal = ToSimVec(body.GetBody().GetWorldSpaceSurfaceNormal(environment.mSubShapeID2, end));
            body_tag = body.GetBody().GetUserData();
        }
    } else normal = best.normal;

    if (projectile.kind == ProjectileKind::Smoke) {
        LandSmoke(projectile, normal);
        return;
    }
    if (projectile.kind == ProjectileKind::Frag) {
        // 把落点向外移两毫米，避免下一步从墙面内部再次撞到同一面墙。
        const JPH::Vec3 n(normal.x, normal.y, normal.z);
        if (hit_world && target == kMaxPlayers) projectile.position = ToSimVec(end + n * 0.002f);
        if (target != kMaxPlayers || age >= kFragFuseTicks) {
            Detonate(projectile, normal, target, alive);
        } else if (projectile.bounces < 2) {
            // 沿表面法线反射，每次反弹损失一部分速度。
            projectile.velocity = ToSimVec((velocity - 2.0f * velocity.Dot(n) * n) * 0.5f);
            ++projectile.bounces;
        } else {
            projectile.velocity = {};
            projectile.resting = true;
        }
        return;
    }
    projectile.active = false;
    if (target != kMaxPlayers) {
        // 这里的引用来自固定弹体池，减去首地址就能找到同一槽保存的发射位置。
        const auto spawn = projectile_spawn_positions[&projectile - projectiles.data()];
        DamagePlayer(target, projectile, best, DirectDamage(projectile, w, best.hit_zone, spawn));
        if (!projectile.explosive) return;
        // 直击的爆心在角色身上。从这里沿原方向只查爆炸半径内的第一面墙，避免隔墙拆楼。
        if (w.CanBreach() && w.splash_radius_m > 0.0f) {
            JPH::RayCastResult wall;
            const auto reach = velocity.NormalizedOr(JPH::Vec3::sZero()) * w.splash_radius_m;
            if (physics.System().GetNarrowPhaseQuery().CastRay(
                    {end, reach}, wall, JPH::SpecifiedBroadPhaseLayerFilter(BroadPhaseLayers::NON_MOVING),
                    JPH::SpecifiedObjectLayerFilter(Layers::NON_MOVING))) {
                body_tag = physics.System().GetBodyInterface().GetUserData(wall.mBodyID);
            }
        }
    }
    EmitFx(SIM_FX_IMPACT_WORLD, projectile, normal);
    // 先检查本次爆炸能否被墙挡住，再拆除墙体。否则同一次爆炸就会穿过自己刚打出的洞。
    if (projectile.tactical && w.IsExplosive() && w.splash_radius_m > 0.0f) {
        Splash(projectile, normal, target, w.splash_radius_m, w.damage, alive);
    }
    if (body_tag != 0 && (projectile.tactical ? w.CanBreach() : projectile.explosive)) {
        Collapse(body_tag, projectile, normal);
    }
}

// 距离和遮挡都以躯干为准。世界命中时只把射线起点往墙外挪两毫米，
// 避免射线恰好从表面出发，被脚下的地面或身后的墙误挡。
void CombatBallistics::Splash(const ProjectileState& projectile, Vec3 normal, std::size_t direct_target,
                              float radius, std::uint8_t damage, SlotList alive) {
    const auto center = projectile.position;
    JPH::RVec3 origin(center.x, center.y, center.z);
    if (direct_target == kMaxPlayers) origin += JPH::Vec3(normal.x, normal.y, normal.z) * 0.002f;
    for (auto id : alive) {
        const auto& st = slots[id].state;
        if (!st.active || !st.health || id == projectile.shooter_slot || id == direct_target) continue;
        const Vec3 torso{st.position.x, st.position.y + 0.9f, st.position.z};
        const float distance_sq = DistanceSq(torso, center);
        if (distance_sq > radius * radius) continue;

        const auto delta = JPH::RVec3(torso.x, torso.y, torso.z) - origin;
        JPH::RayCastResult cover;
        if (delta.LengthSq() > 0.0f && physics.System().GetNarrowPhaseQuery().CastRay(
                {origin, JPH::Vec3(delta)}, cover, JPH::SpecifiedBroadPhaseLayerFilter(BroadPhaseLayers::NON_MOVING),
                JPH::SpecifiedObjectLayerFilter(Layers::NON_MOVING))) {
            continue;
        }
        // 爆心伤害为原值，半径边缘只剩 35%。直击者已在上面排除，不会再扣一次生命值。
        const float scale = 1.0f - 0.65f * (std::sqrt(distance_sq) / radius);
        DamagePlayer(id, projectile, {.normal = normal, .hit_zone = 2},
                     AreaDamage(slots[id], ClampU8(int(std::lround(float(damage) * scale)))));
    }
}

// 生命值由权威世界扣减，最低为零。倒地还会撤销碰撞参与、开始复活计时，并将命中反馈写进本步事件表。
void CombatBallistics::DamagePlayer(std::size_t player, const ProjectileState& projectile,
                                  const HistoricalHit& hit, std::uint8_t damage) {
    // 落石没有发起者，不能拿 255 去查队伍表。开启友伤只允许扣血，仍不奖励击杀。
    const auto shooter = projectile.shooter_slot;
    const bool friendly = shooter < kMaxPlayers && tactics.SameTeam(player, shooter);
    if (projectile.tactical && friendly && !tactics.Rules().friendly_fire) return;
    auto& state = slots[player].state;
    if (!state.active || !state.health || !damage) return;
    slots[player].last_damage_tick = server_tick;
    state.health = std::uint8_t(std::max(0, int(state.health) - damage));
    EmitFx(SIM_FX_IMPACT_PLAYER, projectile, hit.normal, std::uint8_t(player), hit.hit_zone, damage);
    if (state.health == 0) {
        if (shooter < kMaxPlayers && !friendly) tactics.CreditKill(shooter, hit.hit_zone == 1);
        // 正常阵亡与主动重部署分别计时。旧测试场仍使用默认的 180 步。
        BeginRespawn(player, projectile.tactical ? tactics.Rules().respawn_ticks : kRespawnTicks);
        EmitFx(SIM_FX_PLAYER_KILL, projectile, hit.normal, std::uint8_t(player), hit.hit_zone, damage);
    }
}

// 同一步内其它投射物还会查询历史，倒地后要立即把本步记录标为失效。
void CombatBallistics::BeginRespawn(std::size_t slot_id, std::uint16_t delay) {
    tactics.BeginRespawn(slot_id, delay);
    history_ring[HistoryIndex(server_tick)][slot_id].alive = 0;
}

// 主动重部署默认等一秒。清空 Jolt 的旧接触但保留预分配的空间，复活时会在新位置重新检查。
void CombatBallistics::Redeploy(std::size_t slot_id) {
    BeginRespawn(slot_id, tactics.Rules().redeploy_ticks);
    slots.StopForRedeploy(slot_id);
    // 只借用事件需要的位置和来源。255 表示没人击杀，命中部位和伤害都为零。
    const ProjectileState source{.position = slots[slot_id].state.position, .shooter_slot = UINT8_MAX};
    EmitFx(SIM_FX_PLAYER_KILL, source, {}, std::uint8_t(slot_id));
}

void CombatBallistics::Collapse(std::uint64_t body_tag, const ProjectileState& projectile, Vec3 normal) {
    const auto index = std::size_t((body_tag - 1) / kMaxBuildingPieces);
    const auto piece = (body_tag - 1) % kMaxBuildingPieces;
    const auto collapsed = physics.Collapse(index, piece);
    if (!collapsed) return;
    tactics.CreditBuilding(projectile.shooter_slot, index);
    EmitFx(SIM_FX_BUILDING_BREAK, projectile, normal, std::uint8_t(index));

    if (!config.tactical_gameplay) return;
    // 只检查本次新落下的块。同一批楼板可能同时覆盖一个人，合起来只压伤一次。
    // 刚体虽已从碰撞场移除，重开前仍会保留，能直接读取原先的中心位置。
    std::array<bool, kMaxPlayers> crushed{};
    for (auto fallen = collapsed; fallen; fallen &= fallen - 1) {
        const auto center = physics.PieceCenter(index, std::countr_zero(fallen));
        for (std::size_t id = 0; id < kMaxPlayers; ++id) {
            const auto& st = slots[id].state;
            if (crushed[id] || !st.active || !st.health || st.position.y >= center.GetY()) continue;
            const float dx = st.position.x - float(center.GetX());
            const float dz = st.position.z - float(center.GetZ());
            if (dx * dx + dz * dz >= 1.8f * 1.8f) continue;
            crushed[id] = true;
            // 落石属于环境伤害。事件保留受伤者的位置，死亡和复活仍走统一流程。
            const ProjectileState debris{.position = st.position, .shooter_slot = kNoTarget, .tactical = true};
            DamagePlayer(id, debris, {.normal = {0, -1, 0}, .hit_zone = 2}, AreaDamage(slots[id], 35));
        }
    }
}

// 把本步结果整理成画面可消费的事件，包含发生位置、游戏角色编号和相关反馈。收集容器属于世界，在下一次服务端步开始时清空。
void CombatBallistics::EmitFx(SimFxType type, const ProjectileState& projectile, Vec3 normal,
                           std::uint8_t target, std::uint8_t zone, std::uint8_t damage) {
    const BallisticEvent event{
        .fx = {std::uint8_t(type), zone, projectile.shooter_slot, target,
               {projectile.position.x, projectile.position.y, projectile.position.z},
               {normal.x, normal.y, normal.z}},
        .damage = damage, .rewind_ticks = projectile.rewind_ticks
    };
    if (event_count < events.size()) {
        events[event_count++] = event;
    } else if (type != SIM_FX_MUZZLE_FLASH) {
        // 饱和时优先保留命中反馈。物理伤害与表现事件的容量相互独立。
        const auto muzzle = std::find_if(events.begin(), events.end(), [](const BallisticEvent& existing) {
            return existing.fx.fx_type == SIM_FX_MUZZLE_FLASH;
        });
        if (muzzle != events.end()) {
            std::move(muzzle + 1, events.end(), muzzle);
            events.back() = event;
        }
    }
}

// 这份只读视图覆盖弹体数组的全部容量，其中也有空闲槽，遍历时须看活动标记。
std::span<const ProjectileState, kMaxProjectiles> CombatBallistics::Projectiles() const {
    return projectiles;
}

// 只暴露已经写入的弹道事件区间，数组中未用的位置不会被当作本轮事件。
std::span<const BallisticEvent> CombatBallistics::BallisticEvents() const {
    return {events.data(), event_count};
}

// 快照只带本步可见的轨迹和事件，不把整个定长池发到网络上。
void CombatBallistics::WriteSnapshot(SimWorldSnapshot& out) const {
    out.projectile_count = 0;
    for (std::size_t word = 0; word < visible.size(); ++word) {
        // visible 是本步推进前的位图，包含刚结束的最后一段轨迹。
        for (auto bits = visible[word]; bits; bits &= bits - 1) {
            const auto& shot = projectiles[word * 64 + std::countr_zero(bits)];
            auto& output = out.projectiles[out.projectile_count++];
            WriteXYZ(output.pos, shot.position);
            WriteXYZ(output.prev_pos, shot.previous_position);
        }
    }
    out.fx_event_count = std::uint32_t(event_count);
    for (std::size_t i = 0; i < event_count; ++i) {
        const auto& fx = events[i];
        out.fx_events[i] = {fx.fx, fx.damage, fx.rewind_ticks};
    }
}

} // namespace sim::world_detail
