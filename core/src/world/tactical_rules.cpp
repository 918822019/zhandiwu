// 征服模式的对局规则。开局分队并配置旗点，每步先分配输入，再由世界统一推进。
// 结算后把票数、旗点、个人装备和计分板写入 HUD（玩家在画面上看到的状态信息）。
#include "tactical_rules.hpp"
#include "client/player_presentation.hpp"

#include <Jolt/Math/Trigonometry.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/ShapeCast.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace sim::world_detail {
namespace {

// 贴墙时即使只走几厘米也可能露出身位。只有物理场确认过的空区域才允许移动后继续复用。
bool NeedsNewSight(Vec3 a, Vec3 b) {
    return a.x != b.x || a.y != b.y || a.z != b.z;
}

// 先看静态物体的包围盒，发现第一个可能的障碍就停止。查不到障碍才保存这片空间。
// 空的 AABox 不包含任何点，后面的判断自然会回到精确射线。额外留一厘米防止擦边误差。
JPH::AABox ClearRegion(const JPH::PhysicsSystem& system, const JPH::AABox& region) {
    auto expanded = region;
    expanded.ExpandBy(JPH::Vec3::sReplicate(0.01f));
    JPH::AnyHitCollisionCollector<JPH::CollideShapeBodyCollector> hit;
    system.GetBroadPhaseQuery().CollideAABox(expanded, hit,
        JPH::SpecifiedBroadPhaseLayerFilter(BroadPhaseLayers::NON_MOVING),
        JPH::SpecifiedObjectLayerFilter(Layers::NON_MOVING));
    return hit.HadHit() ? JPH::AABox{} : region;
}

JPH::Vec3 Point(Vec3 p) { return {p.x, p.y, p.z}; }

// 统计人数和记占点贡献必须使用相同的存活条件与半径，避免边缘角色被漏记。
bool InCaptureRange(const CharacterState& state, Vec3 center, float radius) {
    return state.active && state.health && DistanceSq(state.position, center) <= radius * radius;
}

// 已知直角三角形的两条边，二分查找夹角。交叉相乘免去除法，正上方的目标也能算。
std::uint16_t QuarterTurnAngle(float opposite, float adjacent) {
    float low = 0, high = JPH::JPH_PI * 0.5f;
    for (int i = 0; i < 16; ++i) {
        const float mid = (low + high) * 0.5f;
        if (JPH::Sin(mid) * adjacent < JPH::Cos(mid) * opposite) low = mid;
        else high = mid;
    }
    return std::uint16_t((low + high) * 0.5f / kQ16Radians + 0.5f);
}

// 水平朝向先在一个象限内计算，再用位移的符号还原实际象限。
std::uint16_t YawToward(Vec3 a, Vec3 b) {
    const float x = b.x - a.x, z = b.z - a.z;
    const auto q = QuarterTurnAngle(std::abs(x), std::abs(z));
    return x >= 0 ? (z >= 0 ? q : std::uint16_t(32768 - q))
                  : (z >= 0 ? std::uint16_t(0 - q) : std::uint16_t(32768 + q));
}

// 俯仰角用高度差与水平距离计算。向下为负，最后按输入协议存入 16 位无符号数。
std::uint16_t PitchToward(Vec3 a, Vec3 b) {
    const float x = b.x - a.x, y = b.y - a.y, z = b.z - a.z;
    const int angle = std::min<int>(16200, QuarterTurnAngle(std::abs(y), std::sqrt(x*x + z*z)));
    return std::uint16_t(y < 0 ? -angle : angle);
}

// 观察和瞄准都以当前姿势的视线高度为准，避免从脚底发射射线把台阶当成高墙。
Vec3 EyePosition(Vec3 feet, bool crouched) {
    feet.y += crouched ? kCrouchedMuzzleHeight : kStandingMuzzleHeight;
    return feet;
}

bool HasLineOfSight(const JPH::NarrowPhaseQuery& query, Vec3 from, Vec3 to) {
    JPH::RayCastResult hit;
    return !query.CastRay({{from.x, from.y, from.z}, {to.x - from.x, to.y - from.y, to.z - from.z}},
        hit, JPH::SpecifiedBroadPhaseLayerFilter(BroadPhaseLayers::NON_MOVING),
        JPH::SpecifiedObjectLayerFilter(Layers::NON_MOVING));
}

// 取视线线段上离烟雾中心最近的一点。限制在两端之间，避免身后的烟也挡住正面。
bool CrossesSmoke(std::span<const SmokeZone> smoke, Vec3 from, Vec3 to) {
    if (smoke.empty()) return false;
    const Vec3 d{to.x - from.x, to.y - from.y, to.z - from.z};
    const float length_sq = DistanceSq(from, to);
    for (const auto& zone : smoke) {
        const auto c = zone.center;
        const float projection = (c.x - from.x) * d.x + (c.y - from.y) * d.y + (c.z - from.z) * d.z;
        const float t = length_sq > 0 ? std::clamp(projection / length_sq, 0.0f, 1.0f) : 0.0f;
        if (DistanceSq(c, {from.x + t*d.x, from.y + t*d.y, from.z + t*d.z}) <= 6.0f * 6.0f) return true;
    }
    return false;
}

} // namespace

// 首次启用战术模式时建立默认队伍、票数和旗点。初始 controlled[i] 等于 i，表示输入属于哪个槽就先控制哪个角色。
void TacticalRules::InitTactical(const WeaponCatalog& weapons) {
    match = {};
    building_broken_awarded = 0;
    match.tickets[0] = match.tickets[1] = ruleset.starting_tickets;
    match.winner_team = UINT8_MAX;
    // 旧图或没有旗点的地图沿用三个默认点。有地图数据时，中心和半径要成对读取。
    const auto& map_info = physics.Map();
    const bool has_flags = map_info.format_version == 2 && map_info.flag_count > 0;
    match.flag_count = has_flags ? map_info.flag_count : 3;
    flag_radii.fill(6.0f);
    for (std::size_t i = 0; i < SIM_MAX_FLAGS; ++i) {
        match.flags[i].owner = UINT8_MAX;
        if (has_flags && i < map_info.flag_count) {
            WriteXYZ(match.flags[i].center, map_info.flags[i].center);
            flag_radii[i] = map_info.flags[i].radius_m;
        } else if (!has_flags) {
            match.flags[i].center[0] = 12.0f * (float(i) - 1.0f);
        }
    }
    for (std::size_t i = 0; i < kMaxPlayers; ++i) {
        teams[i] = std::uint8_t(i % 2);
        squads[i] = controlled[i] = std::uint8_t(i);
        slots[i].magazines = {};
        slots[i].last_damage_tick = server_tick;
        slots[i].state.tactical.ammo = weapons.At(0).ammo;
    }
}

// 扣票间隔不能为零，否则无法取余。复活和重部署倒计时至少为一步，零表示未启动。
bool TacticalRules::ConfigureRuleset(const MatchRuleset& settings) {
    if (!config.tactical_gameplay || server_tick || !settings.starting_tickets ||
        !settings.bleed_interval_ticks || !settings.respawn_ticks || !settings.redeploy_ticks ||
        !std::isfinite(settings.capture_radius_m) || !settings.squad_size || settings.squad_size > kMaxPlayers)
        return false;
    ruleset = settings;
    match.tickets[0] = match.tickets[1] = settings.starting_tickets;
    return true;
}

// 只改票数，保留本局其余规则。零票无法开局，上限允许大规模对局使用 2000 票。
bool TacticalRules::ConfigureTickets(std::uint16_t tickets) {
    if (!tickets || tickets > 2000) return false;
    auto settings = ruleset;
    settings.starting_tickets = tickets;
    return ConfigureRuleset(settings);
}

// centers 是外部临时提供的一组模拟坐标（米）。开局逐个复制进世界，并清空旧进度和占领者；UINT8_MAX 表示中立。
bool TacticalRules::ConfigureFlags(std::span<const Vec3> centers) {
    if (!config.tactical_gameplay || server_tick || centers.empty() || centers.size() > SIM_MAX_FLAGS)
        return false;
    match.flag_count = std::uint8_t(centers.size());
    // 此旧接口只传中心，显式覆盖旗点时使用旧半径，避免套用另一组点的半径。
    flag_radii.fill(6.0f);
    for (std::size_t i = 0; i < centers.size(); ++i) {
        auto& f = match.flags[i];
        f = {};
        f.owner = UINT8_MAX;
        WriteXYZ(f.center, centers[i]);
    }
    return true;
}

// 这一步记录编号对应的队伍、小队、AI 和初始装备。是否实际加入场景还要看角色 state.active，开局可由 SetCharacterState 设置。
bool TacticalRules::ConfigureSlot(std::size_t slot, std::uint8_t team, std::uint8_t squad,
                             bool ai, std::uint8_t weapon, const WeaponCatalog& weapons) {
    if (!config.tactical_gameplay || server_tick || slot >= kMaxPlayers ||
        team > 1 || squad >= kMaxPlayers || weapon >= weapons.Count()) return false;
    teams[slot] = team;
    squads[slot] = squad;
    bots[slot] = ai;
    slots[slot].magazines = {};
    auto& t = slots[slot].state.tactical;
    t.weapon = weapon;
    t.ammo = weapons.At(weapon).ammo;
    return true;
}

// 重置比分和动作，但保留开局配置好的旗点坐标、队伍以及各槽当前的装备编号。
void TacticalRules::ResetTactical(const WeaponCatalog& weapons) {
    bot_cache.fill({});
    // 重开时所有人回到自己的槽位，清空上局的按键记录。
    for (std::size_t i = 0; i < kMaxPlayers; ++i) controlled[i] = std::uint8_t(i);
    swap_held.fill(false);
    deploy_confirm_held.fill(false);
    building_broken_awarded = 0;
    if (!config.tactical_gameplay) return;
    match.match_over = 0;
    match.winner_team = UINT8_MAX;
    match.tickets[0] = match.tickets[1] = ruleset.starting_tickets;
    for (auto& stats : match.stats) stats = {};
    for (auto& flag : match.flags) {
        flag.owner = UINT8_MAX;
        flag.progress = 0;
        flag.occupants[0] = flag.occupants[1] = 0;
    }
    for (std::size_t i = 0; i < kMaxPlayers; ++i) {
        auto& slot = slots[i];
        slot.magazines = {};
        slot.last_damage_tick = server_tick;
        auto& tactical = slot.state.tactical;
        const auto weapon = tactical.weapon;
        tactical = {};
        tactical.weapon = weapon;
        tactical.ammo = weapons.At(weapon).ammo;
    }
}

void TacticalRules::ReleaseController(std::size_t slot_id) {
    deploy_confirm_held[slot_id] = false;
    if (config.tactical_gameplay && !bots[slot_id]) {
        // 断线后不能再把空输入转给队友，下一步由电脑自己操作原先被接管的角色。
        controlled[slot_id] = std::uint8_t(slot_id);
        swap_held[slot_id] = false;
    }
}

bool TacticalRules::ConfirmDeployment(std::size_t slot_id, const SimInputCmd& input) {
    const bool confirm = (input.button_mask & SIM_BTN_MANUAL_DEPLOY) &&
                         (input.button_mask & SIM_BTN_DEPLOY_CONFIRM);
    const bool pressed = confirm && !deploy_confirm_held[slot_id] && !match.match_over;
    deploy_confirm_held[slot_id] = confirm;
    return pressed;
}

// 倒地和主动重部署共用一次扣票。随后取消碰撞，等复活时重新登记。
void TacticalRules::BeginRespawn(std::size_t slot_id, std::uint16_t delay) {
    InvalidateBot(slot_id);
    if (config.tactical_gameplay && !match.match_over) {
        ++match.stats[slot_id].deaths;
        auto& tickets = match.tickets[teams[slot_id]];
        if (tickets) --tickets;
    }
    auto& state = slots[slot_id].state;
    state.tick = server_tick;
    state.health = 0;
    state.respawn_timer_ticks = delay;
    state.linear_velocity = {};
    state.ground_status = GroundStatus::InAir;
    state.is_supported = false;
    physics.Characters().SetSlot(slot_id, nullptr);
}

void TacticalRules::CreditKill(std::size_t shooter, bool headshot) {
    if (!config.tactical_gameplay || match.match_over) return;
    ++match.stats[shooter].kills;
    if (headshot) ++match.stats[shooter].headshots;
}

void TacticalRules::CreditBuilding(std::size_t shooter, std::size_t index) {
    // 楼号与构件号使用不同的位图。哪怕换人打掉另一根柱子，整栋楼也只奖励首次破坏。
    const auto building_bit = UINT64_C(1) << index;
    if (config.tactical_gameplay && !match.match_over && !(building_broken_awarded & building_bit)) {
        building_broken_awarded |= building_bit;
        ++match.stats[shooter].buildings_broken;
    }
}

// 只有服务端决定何时入场。旧指令倒数完直接回大本营，手动模式允许在归零的这一步点击确认。
void TacticalRules::TickRespawn(std::size_t slot_id, const SimInputCmd& input, bool confirmed,
                                const WeaponCatalog& weapons) {
    auto& slot = slots[slot_id];
    const bool manual = (input.button_mask & SIM_BTN_MANUAL_DEPLOY) != 0;
    if (slot.state.respawn_timer_ticks) return;

    Vec3 position = slot.spawn_position;
    if (manual) {
        slot.waiting_for_deploy = true;
        if (!confirmed) return;
        const auto spawn_id = std::uint8_t((input.button_mask & SIM_BTN_SPAWN_POINT_MASK) >> SIM_BTN_SPAWN_POINT_SHIFT);
        position = ResolveDeployPosition(slot_id, spawn_id);
    }
    // 只带走选好的装备，旧生命的动作和冷却清零。出生位置不会覆盖原有的大本营坐标。
    CharacterState spawn{.tick = server_tick, .position = position};
    if (config.tactical_gameplay || manual) {
        spawn.tactical.weapon = slot.state.tactical.weapon;
        spawn.tactical.ammo = weapons.At(spawn.tactical.weapon).ammo;
    }
    slots.SetSlotState(slot_id, spawn, weapons);
}

// 复用初始化时创建的站立胶囊。即使角色倒地前蹲着，新位置也必须能站直。
bool TacticalRules::FindDeployGround(std::size_t slot_id, Vec3 candidate, Vec3& result) const {
    const auto& query = physics.System().GetNarrowPhaseQuery();
    const auto broad = JPH::SpecifiedBroadPhaseLayerFilter(BroadPhaseLayers::NON_MOVING);
    const auto layer = JPH::SpecifiedObjectLayerFilter(Layers::NON_MOVING);
    const auto& character = *slots[slot_id].character;
    const auto* standing_capsule = slots.StandingCapsule();
    const auto scale = JPH::Vec3::sReplicate(1.0f);

    // 从候选点上方 0.6 米往下扫 2 米。起点被卡住、脚下悬空或坡太陡时都换下一个点。
    const JPH::RVec3 start(candidate.x, candidate.y + 0.6f, candidate.z);
    const auto cast = JPH::RShapeCast::sFromWorldTransform(standing_capsule, scale,
        JPH::RMat44::sTranslation(start), JPH::Vec3(0, -2.0f, 0));
    JPH::ShapeCastSettings settings;
    settings.mUseShrunkenShapeAndConvexRadius = true;
    JPH::ClosestHitCollisionCollector<JPH::CastShapeCollector> ground;
    query.CastShape(cast, settings, start, ground, broad, layer);
    if (!ground.HadHit() || ground.mHit.mFraction <= 0 ||
        character.IsSlopeTooSteep(-ground.mHit.mPenetrationAxis.NormalizedOr(JPH::Vec3::sZero()))) return false;

    // 游戏存的是脚底，Jolt 查重叠用的是胶囊中心。加上角色的缓冲层，正常踩地不会算作穿墙。
    const auto feet = start + cast.mDirection * ground.mHit.mFraction;
    const auto padding = character.GetCharacterPadding();
    const auto transform = JPH::RMat44::sTranslation(feet + standing_capsule->GetCenterOfMass() +
                                                     JPH::Vec3::sAxisY() * padding);
    JPH::AnyHitCollisionCollector<JPH::CollideShapeCollector> blocked;
    query.CollideShape(standing_capsule, scale, transform, {}, feet, blocked, broad, layer);
    if (blocked.HadHit()) return false;

    // 虚拟角色不在上面的地图刚体中。逐个检查存活角色，连同双方的缓冲层也要留出空间。
    JPH::CollideShapeSettings clearance;
    for (std::size_t i = 0; i < kMaxPlayers; ++i) {
        const auto& other = slots[i];
        if (!other.state.active || !other.state.health) continue;
        clearance.mMaxSeparationDistance = padding + other.character->GetCharacterPadding();
        other.character->GetTransformedShape().CollideShape(standing_capsule, scale, transform, clearance, feet, blocked);
        if (blocked.HadHit()) return false;
    }
    result = ToSimVec(feet);
    return true;
}

// 只按固定顺序试点，不抽随机数。找不到可站立的位置时，始终回到开局的大本营。
Vec3 TacticalRules::ResolveDeployPosition(std::size_t slot_id, std::uint8_t spawn_id) const {
    const auto& slot = slots[slot_id];
    const auto hq = slot.spawn_position;
    if (!config.tactical_gameplay || spawn_id == 0 || spawn_id > 7) return hq;
    const auto team = teams[slot_id];

    // 前五个方向是正后、斜后和两侧，适合跟随队友。旗点没有朝向，可以再试前面的三个点。
    const auto try_offsets = [&](Vec3 center, std::uint16_t yaw, bool squad, Vec3& result) {
        constexpr float d = 0.70710678f; // 斜向的两个分量各为 1 / 根号 2，合起来仍是一个半径。
        struct Direction { float right, forward; };
        constexpr Direction directions[] = {{0,-1}, {d,-d}, {-d,-d}, {1,0}, {-1,0}, {d,d}, {-d,d}, {0,1}};
        const float radius = squad ? 1.8f : 3.2f;
        const float sin_yaw = JPH::Sin(yaw * kQ16Radians), cos_yaw = JPH::Cos(yaw * kQ16Radians);
        const auto count = squad ? 5u : std::size(directions);
        for (std::size_t i = 0; i < count; ++i) {
            const auto [right, forward] = directions[i];
            const Vec3 candidate{center.x + radius * (right * cos_yaw + forward * sin_yaw), center.y,
                                 center.z + radius * (forward * cos_yaw - right * sin_yaw)};
            if (FindDeployGround(slot_id, candidate, result)) return true;
        }
        return false;
    };

    Vec3 result{};
    if (spawn_id <= 6) {
        // 编号从 1 开始，数组从 0 开始。点击时再核对一次所有权和敌方人数。
        const auto index = spawn_id - 1;
        if (index >= match.flag_count) return hq;
        const auto& flag = match.flags[index];
        if (flag.owner != team || flag.occupants[1 - team]) return hq;
        const Vec3 center{flag.center[0], flag.center[1], flag.center[2]};
        return try_offsets(center, 0, false, result) ? result : hq;
    }

    // 距离从阵亡位置算起。距离相等时先试小槽号，身边全被挡住才试下一位队友。
    constexpr float unavailable = std::numeric_limits<float>::infinity();
    std::array<float, kMaxPlayers> distances;
    distances.fill(unavailable);
    for (std::size_t i = 0; i < kMaxPlayers; ++i) {
        const auto& other = slots[i].state;
        if (i != slot_id && teams[i] == team && squads[i] == squads[slot_id] && other.active && other.health)
            distances[i] = DistanceSq(slot.state.position, other.position);
    }
    for (;;) {
        const auto nearest = std::min_element(distances.begin(), distances.end());
        if (*nearest == unavailable) return hq;
        const auto& other = slots[nearest - distances.begin()].state;
        if (try_offsets(other.position, other.yaw_q16, true, result)) return result;
        *nearest = unavailable;
    }
}

// inputs 按连接排列，effective 初始是它的副本，最终要按场上角色排列。
// 例如领队 0 切到队员 2 后，电脑接管角色 0，玩家的按键写到角色 2。
// 先算完所有电脑指令再覆盖玩家指令，结果就不会依赖 0 和 2 谁排在前面。
void TacticalRules::PrepareTacticalInputs(const PlayerInputs& inputs, PlayerInputs& effective,
                                          const WeaponCatalog& weapons, SlotList active, SlotList alive,
                                          std::span<const SmokeZone> smoke) {
    // 建筑改变时，旧墙可能已经消失。烟区变化还会影响是否能蹲下观察。
    if (physics.Masks() != cached_masks) {
        bot_cache.fill({});
        cached_masks = physics.Masks();
    }
    // 每个目标只检查一次。瞬移、重部署或姿态突变会让所有观察者的旧遮挡结果作废。
    std::uint64_t moved = 0;
    for (auto id : alive) {
        const auto& st = slots[id].state;
        const auto eye = EyePosition(st.position, st.crouched);
        if (NeedsNewSight(previous_eye[id], eye)) moved |= UINT64_C(1) << id;
        previous_eye[id] = eye;
    }
    if (moved) {
        for (auto id : active) {
            auto& cache = bot_cache[id];
            cache.blocked &= ~moved;
            if (cache.cached_has_los && (moved & (UINT64_C(1) << cache.cached_target_slot))) {
                cache.cached_has_los = false;
            }
        }
    }
    SwapSquads(inputs, SwapTrigger::ButtonPress, active);
    for (auto id : active) {
        if (bots[id] || controlled[id] != id) {
            effective[id] = BotInput(id, weapons, active, alive, smoke);
        }
    }
    for (auto leader : active) {
        if (!bots[leader] && controlled[leader] != leader) {
            effective[controlled[leader]] = inputs[leader];
        }
    }
}

// 手动切换只承认按键刚按下的一步。自动切换发生在当前角色阵亡时；两个分支都只寻找存活且未被其他玩家操控的队友。
void TacticalRules::SwapSquads(const PlayerInputs& inputs, SwapTrigger trigger, SlotList active) {
    for (auto leader : active) {
        if (bots[leader]) continue;
        const auto current = controlled[leader];
        const auto& st = slots[current].state;
        bool requested;
        if (trigger == SwapTrigger::ButtonPress) {
            const bool held = (inputs[leader].button_mask & SIM_BTN_SQUAD_SWAP) != 0;
            requested = held && !swap_held[leader];
            swap_held[leader] = held;
        } else {
            // 只禁止自动换人。看领队本步的输入，即使正在控制电脑队员也能留在部署界面。
            requested = st.health == 0 && !(inputs[leader].button_mask & SIM_BTN_MANUAL_DEPLOY);
        }
        if (!requested) continue;

        // 按槽号从小到大扫描。两名队友同样近时保留先找到的那位，与界面提示的规则相同。
        auto nearest = kMaxPlayers;
        float distance = std::numeric_limits<float>::infinity();
        for (auto i : active) {
            const auto& candidate = slots[i].state;
            if (i == current || (!bots[i] && i != leader) || teams[i] != teams[leader] ||
                squads[i] != squads[leader] || !candidate.active || !candidate.health) continue;
            bool occupied = false;
            for (auto j : active) {
                if (j != leader && !bots[j] && controlled[j] == i) {
                    occupied = true;
                    break;
                }
            }
            if (occupied) continue;
            const float d = DistanceSq(st.position, candidate.position);
            if (d < distance) {
                nearest = i;
                distance = d;
            }
        }
        if (nearest != kMaxPlayers) {
            InvalidateBot(current);
            InvalidateBot(nearest);
            // 按住确认再用 Q 换人时，按键仍是同一次，不能让刚接管的队友也重部署。
            deploy_confirm_held[nearest] = deploy_confirm_held[current];
            controlled[leader] = std::uint8_t(nearest);
        }
    }
}

// 机器人只产生玩家也能发出的按键。占点、翻越、射击和碰撞仍走统一的模拟流程。
SimInputCmd TacticalRules::BotInput(std::size_t id, const WeaponCatalog& weapons, SlotList active,
                                    SlotList alive, std::span<const SmokeZone> smoke) {
    const auto& st = slots[id].state;
    SimInputCmd cmd{};
    cmd.client_tick = cmd.view_interp_tick = server_tick;
    cmd.yaw_q16 = st.yaw_q16;
    if (!st.active || !st.health || match.match_over || st.tactical.vault_ticks) return cmd;
    const auto team = teams[id];
    const auto& query = physics.System().GetNarrowPhaseQuery();

    // 0 队推向 +100，1 队推向 -100。附近有敌人进点或己方进度不足八成时，先赶回圈内。
    Vec3 target = st.position;
    bool defending = false;
    float closest = 40.0f * 40.0f;
    float hold_distance = 1.8f;
    for (std::size_t i = 0; i < match.flag_count; ++i) {
        const auto& f = match.flags[i];
        const int progress = team == 0 ? f.progress : -f.progress;
        if (f.owner != team || (!f.occupants[1 - team] && progress >= 80)) continue;
        const Vec3 center{f.center[0], f.center[1], f.center[2]};
        const float d = DistanceSq(st.position, center);
        if (d < closest) {
            closest = d;
            target = center;
            hold_distance = FlagRadius(i);
            defending = true;
        }
    }

    // 每步都按最新位置和动作重新排优先级。同分时保留原来的槽号顺序。
    // 前几个人可能都在墙后，只有找到可见目标才能停止搜索。
    const auto eye = EyePosition(st.position, st.crouched);
    const auto low_eye = EyePosition(st.position, true);
    const bool open_field = physics.StaticCount() == 0 && physics.BuildingCount() == 0;
    auto& cache = bot_cache[id];
    // 每步只轮到约四分之一的机器人检查周围。多留半米让正常跑动也能复用这片 6 米近区。
    const bool scheduled = !cache.initialized || (server_tick + id) % 4 == 0;
    const auto feet = Point(st.position);
    if (scheduled && !open_field) {
        cache.nearby = ClearRegion(physics.System(), {feet + JPH::Vec3(-6.5f, 0.15f, -6.5f),
                                                     feet + JPH::Vec3(6.5f, 2.5f, 6.5f)});
        cache.sight = {};
    }
    const auto clear_terrain = [&](Vec3 from, Vec3 to) {
        if (open_field && from.y > 0 && to.y > 0) return true;
        const auto a = Point(from), b = Point(to);
        if ((cache.nearby.Contains(a) && cache.nearby.Contains(b)) ||
            (cache.sight.Contains(a) && cache.sight.Contains(b))) return true;
        return HasLineOfSight(query, from, to);
    };
    const auto clear = [&](Vec3 from, Vec3 to) {
        return !CrossesSmoke(smoke, from, to) && clear_terrain(from, to);
    };
    // 走出已验证的区域时不能依靠之前的单条射线。任何移动都会让旧的单线结果失效。
    const bool refresh = scheduled || NeedsNewSight(st.position, cache.position) || st.crouched != cache.crouched;
    if (refresh) {
        cache.blocked = 0;
        cache.road_clear = cache.steering = false;
        cache.position = st.position;
    }
    cache.crouched = st.crouched;
    cache.initialized = true;
    const bool had_sight = cache.cached_has_los;
    cache.cached_has_los = false;
    if (!defending || closest <= hold_distance * hold_distance) {
        struct Candidate { float score; std::uint8_t slot; };
        std::array<Candidate, kMaxPlayers> candidates;
        std::size_t count = 0;
        for (auto i : alive) {
            if (teams[i] == team || (cache.blocked & (UINT64_C(1) << i))) continue;
            const auto& other = slots[i].state;
            const auto p = other.position;
            const float dx = st.position.x - p.x, dz = st.position.z - p.z;
            const float horizontal_sq = dx*dx + dz*dz;
            if (horizontal_sq > 28.0f * 28.0f) continue;
            // 排名沿用原来的 X、Y、Z 相加顺序，避免浮点舍入让两个接近的目标换位。
            const float d = DistanceSq(st.position, p);
            if (d > 28.0f * 28.0f) continue;
            const float score = other.tactical.fire_cooldown ? d * 0.64f : d;
            auto j = count++;
            while (j && candidates[j - 1].score > score) {
                candidates[j] = candidates[j - 1];
                --j;
            }
            candidates[j] = {score, i};
        }

        // 静态墙体才记入遮挡名单。烟雾随时可能升起或消散，连复用视线时也要检查当前瞄准线。
        for (std::size_t i = 0; i < count; ++i) {
            const auto target_id = candidates[i].slot;
            const auto& other = slots[target_id].state;
            const auto aim = EyePosition(other.position, other.crouched);
            if (CrossesSmoke(smoke, eye, aim)) continue;
            auto torso = aim;
            torso.y -= 0.35f;
            if (!refresh && had_sight && cache.cached_target_slot == target_id && smoke.empty()) {
                cache.cached_has_los = true;
                cache.target_eye = aim;
                break;
            }
            // 远处的首选目标可能在近区以外。一次验证从蹲姿到站姿、从胸口到眼睛的整段空间。
            if (scheduled && !open_field && i == 0 && !cache.nearby.Contains(Point(aim))) {
                auto region = JPH::AABox::sFromTwoPoints(Point(eye), Point(aim));
                region.Encapsulate(Point(low_eye));
                region.Encapsulate(Point(torso));
                region.ExpandBy(JPH::Vec3(0.5f, 0.20f, 0.5f));
                cache.sight = ClearRegion(physics.System(), region);
            }
            if (!clear_terrain(eye, aim)) {
                cache.blocked |= UINT64_C(1) << target_id;
                continue;
            }
            cache.cached_target_slot = target_id;
            cache.cached_has_los = true;
            cache.target_eye = aim;
            cache.crouch = st.crouched || clear(low_eye, aim);
            cache.aim_torso = clear(cache.crouch ? low_eye : eye, torso);
            break;
        }
    }
    if (cache.cached_has_los) {
        cache.road_clear = cache.steering = false;
        const bool crouch = cache.crouch;
        const auto origin = crouch ? low_eye : eye;
        auto enemy = cache.target_eye;
        // 烟区随时间改变。烟散后即使双方都没动，也要重新检查被遮住的部分。
        if (!smoke.empty()) cache.cached_has_los = false;
        if (cache.aim_torso) enemy.y -= 0.35f;
        cmd.yaw_q16 = YawToward(eye, enemy);
        cmd.pitch_q16 = PitchToward(origin, enemy);
        // 模拟瞄准散布与摆动。水平和竖直节奏不同，避免准星一直绕着目标画圆。
        // 只由步号和槽号决定相位，重演不依赖随机数或系统时间。
        const auto sway = [&](unsigned speed, float extent) {
            const auto phase = std::uint16_t(server_tick * speed + id * 25033);
            return int(extent * JPH::Sin(phase * kQ16Radians));
        };
        cmd.yaw_q16 = std::uint16_t(cmd.yaw_q16 + sway(640, 1350));
        cmd.pitch_q16 = std::uint16_t(std::clamp(std::int16_t(cmd.pitch_q16) + sway(384, 750), -16200, 16200));
        if (crouch) cmd.button_mask |= SIM_BTN_CROUCH;
        const auto& t = st.tactical;
        // 非自动武器需要先松开，再在冷却和举枪结束后重新按下。
        if (!t.ammo) cmd.button_mask |= SIM_BTN_RELOAD;
        else if (weapons.At(t.weapon).IsAutomatic() ||
                 (!(t.previous_buttons & SIM_BTN_FIRE_PRIMARY) && !t.reload_ticks &&
                  t.raise_ticks <= 1 && t.fire_cooldown <= 2)) cmd.button_mask |= SIM_BTN_FIRE_PRIMARY;
        return cmd;
    }
    // 没有回防任务时优先跟随真人领队，独立小队才直接进攻最近的旗点。
    bool following = false;
    for (auto i : active) {
        if (defending) break;
        if (bots[i] || teams[i] != team || squads[i] != squads[id]) continue;
        const auto& lead = slots[controlled[i]].state;
        if (controlled[i] == id || !lead.active || !lead.health) continue;
        target = lead.position;
        // 队员在领队侧前方掩护。把相对领队的左右、前后距离转成地图坐标，转身后队形也跟着转。
        const float side = (id % 2 ? 1.0f : -1.0f) * (1.5f + float(id % 4));
        const float forward = 1.5f + float(id % 3);
        const float yaw = lead.yaw_q16 * kQ16Radians;
        const float sin_yaw = JPH::Sin(yaw), cos_yaw = JPH::Cos(yaw);
        target.x += side * cos_yaw + forward * sin_yaw;
        target.z += forward * cos_yaw - side * sin_yaw;
        following = true;
        break;
    }
    if (!defending && !following) {
        closest = std::numeric_limits<float>::infinity();
        for (std::size_t i = 0; i < match.flag_count; ++i) {
            const auto& f = match.flags[i];
            if (f.owner == team) continue;
            const Vec3 p{f.center[0], f.center[1], f.center[2]};
            const float d = DistanceSq(st.position, p);
            if (d < closest) {
                closest = d;
                target = p;
                hold_distance = std::min(1.8f, FlagRadius(i));
            }
        }
    }
    cmd.yaw_q16 = YawToward(st.position, target);
    if (DistanceSq(st.position, target) <= hold_distance * hold_distance) return cmd;
    cmd.move_forward_q7 = 127;
    cmd.button_mask = SIM_BTN_SPRINT;
    if (st.is_supported && !open_field) {
        // 两肩各向外一个半径，再向前探一个半径加 40 厘米。整片区域都是空地就跳过六次探路射线。
        const float reach = 2.0f * config.capsule_radius + 0.40f;
        if (cache.nearby.Contains(JPH::AABox{feet + JPH::Vec3(-reach, 0.50f, -reach),
                                            feet + JPH::Vec3(reach, 1.20f, reach)})) return cmd;
        // 方向只差一格也可能擦到墙角。沿用完全相同的探路结果，才能保持重放一致。
        const bool turning = cmd.yaw_q16 != cache.approach_yaw;
        if (cache.road_clear && !turning) return cmd;
        if (!cache.steering || turning) {
            const auto direct = cmd.yaw_q16;
            cache.approach_yaw = direct;
            SteerBot(id, cmd);
            cache.steering = cmd.yaw_q16 != direct;
            cache.road_clear = !cache.steering && !(cmd.button_mask & SIM_BTN_JUMP);
            cache.cached_obstacle_steer = cmd.yaw_q16;
        } else {
            // 跳跃是一次性动作，只复用绕墙方向。
            cmd.yaw_q16 = cache.cached_obstacle_steer;
        }
    }
    return cmd;
}

// 有路就直走。遇到矮墙尝试翻越，遇到高墙沿墙边走，直至整个身体都能通过。
void TacticalRules::SteerBot(std::size_t id, SimInputCmd& cmd) const {
    // 向脚边和胸前各探一次，取离自己更近的障碍。左右试探也用相同的高度。
    const auto feet = slots[id].character->GetPosition();
    const auto& query = physics.System().GetNarrowPhaseQuery();
    const auto broad = JPH::SpecifiedBroadPhaseLayerFilter(BroadPhaseLayers::NON_MOVING);
    const auto layer = JPH::SpecifiedObjectLayerFilter(Layers::NON_MOVING);
    const auto probe = [&](JPH::RVec3Arg origin, JPH::Vec3Arg delta, JPH::RVec3* point = nullptr) {
        JPH::RayCastResult hit;
        for (float h : {0.50f, 1.20f}) {
            const JPH::RRayCast ray(origin + JPH::Vec3(0, h, 0), delta);
            const float previous = hit.mFraction;
            query.CastRay(ray, hit, broad, layer);
            // 命中记录只会变近。第二次查到更近的墙，才改用胸前射线上的交点。
            if (point && hit.mFraction < previous) *point = ray.GetPointOnRay(hit.mFraction);
        }
        return hit;
    };
    const float yaw = cmd.yaw_q16 * kQ16Radians;
    const JPH::Vec3 forward(JPH::Sin(yaw), 0, JPH::Cos(yaw));
    const auto ahead = forward * (config.capsule_radius + 0.40f);
    auto side = JPH::Vec3::sAxisY().Cross(forward);
    auto point = feet;
    auto wall = probe(feet, ahead, &point);
    bool prefer_left = id % 2 != 0;
    if (wall.mBodyID.IsInvalid()) {
        // 中线已越过墙角时，肩膀还可能卡住。哪一侧仍有阻挡，就先向另一侧让开。
        const auto offset = side * config.capsule_radius;
        wall = probe(feet + offset, ahead, &point);
        prefer_left = !wall.mBodyID.IsInvalid();
        if (!prefer_left) wall = probe(feet - offset, ahead, &point);
        if (wall.mBodyID.IsInvalid()) return;
    }

    // 和玩家共用墙高、头顶及落脚空间检查，避免撞上太高的墙仍反复起跳。
    Vec3 landing{};
    if (slots.FindVaultLanding(slots[id], forward, landing)) {
        cmd.button_mask |= SIM_BTN_JUMP;
        return;
    }

    // 沿墙面左右试走两米，选更通畅的一边。两边一样时按槽号固定选边，避免每步左右摇摆。
    {
        const JPH::BodyLockRead body(physics.System().GetBodyLockInterface(), wall.mBodyID);
        if (body.Succeeded()) {
            const auto normal = body.GetBody().GetWorldSpaceSurfaceNormal(wall.mSubShapeID2, point);
            side = normal.Cross(JPH::Vec3::sAxisY()).NormalizedOr(side);
        }
    }
    const float right = probe(feet, side * 2.0f).mFraction;
    const float left = probe(feet, side * -2.0f).mFraction;
    if (left > right || (left == right && prefer_left)) side = -side;
    cmd.yaw_q16 = YawToward({}, ToSimVec(side));
}

void TacticalRules::FinishTick(const PlayerInputs& inputs, SlotList active, SlotList alive) {
    // 名单在本步伤害结算前生成，还要排除刚倒地的人。
    for (auto i : alive) {
        auto& slot = slots[i];
        auto& state = slot.state;
        if (!state.active || !state.health || state.health >= 100) continue;
        const auto peaceful = server_tick - slot.last_damage_tick;
        const bool quick = slot.loadout.Has(QuickRegen);
        if (peaceful >= (quick ? 180u : 300u) && peaceful % (quick ? 3u : 6u) == 0) ++state.health;
    }
    SwapSquads(inputs, SwapTrigger::Death, active);
    TickFlags(alive);
}

// 每个旗点统计双方在场人数，人数差推动占领进度。按规则定期比较双方占点数，处于劣势的队伍扣票，归零后结算胜负。
void TacticalRules::TickFlags(SlotList alive) {
    if (match.match_over) return;
    int owned[2]{};
    for (std::size_t i = 0; i < match.flag_count; ++i) {
        auto& f = match.flags[i];
        const Vec3 center{f.center[0], f.center[1], f.center[2]};
        // 覆盖半径同时用于统计人数和记分，保留原始半径以便规则改回默认值。
        const float radius = FlagRadius(i);
        f.occupants[0] = f.occupants[1] = 0;
        for (auto id : alive) {
            const auto& st = slots[id].state;
            if (InCaptureRange(st, center, radius)) ++f.occupants[teams[id]];
        }
        // 0 队把进度推向 +100，1 队推向 -100。越过零先变中立，推满才换旗。
        const int delta = int(f.occupants[0]) - int(f.occupants[1]);
        f.progress = std::int16_t(std::clamp(int(f.progress) + delta, -100, 100));
        const auto prev = f.owner;
        if ((f.owner == 0 && f.progress <= 0) || (f.owner == 1 && f.progress >= 0)) f.owner = UINT8_MAX;
        if (f.progress == 100 || f.progress == -100) f.owner = f.progress == 100 ? 0 : 1;
        if (f.owner < 2) {
            ++owned[f.owner];
            if (prev != f.owner) {
                for (auto id : alive) {
                    const auto& st = slots[id].state;
                    if (teams[id] == f.owner && InCaptureRange(st, center, radius))
                        ++match.stats[id].captures;
                }
            }
        }
    }
    // 默认每 60 步（1 秒）结算一次。数量相等时不扣票。
    if (server_tick % ruleset.bleed_interval_ticks == 0 && owned[0] != owned[1]) {
        const auto losing = owned[0] > owned[1] ? 1 : 0;
        match.tickets[losing] = std::uint16_t(std::max(0, int(match.tickets[losing]) - std::abs(owned[0] - owned[1])));
    }
    if (!match.tickets[0] || !match.tickets[1]) {
        match.match_over = 1;
        match.winner_team = match.tickets[0] == match.tickets[1] ? UINT8_MAX : match.tickets[0] ? 0 : 1;
    }
}

// 战术玩法下把有效的领队槽映射到正在操控的成员；其他情况原样返回传入的槽号。
std::size_t TacticalRules::ControlledSlot(std::size_t leader) const {
    return leader < kMaxPlayers && config.tactical_gameplay ? controlled[leader] : leader;
}

// 返回 HUD 的值拷贝。基础比分来自整局，弹药、姿势及仍存活的小队成员数按传入的本机角色另行填写。
SimMatchHudState TacticalRules::MatchHud(std::size_t local_slot) const {
    auto out = match;
    if (local_slot < kMaxPlayers) {
        WriteLocalHud(out, std::uint8_t(local_slot), slots[local_slot].state.tactical);
        // squad_alive 包括当前操控的角色，同一小队内只有在场且存活的成员才计数。
        for (std::size_t i = 0; i < kMaxPlayers; ++i) {
            const auto& state = slots[i].state;
            if (squads[i] == squads[local_slot] &&
                teams[i] == teams[local_slot] && state.active && state.health) {
                ++out.squad_alive;
            }
        }
    }
    return out;
}

// 收件人的输入身份是 leader，当前操控角色可能已切换；局内显示和重演需要的是受控角色的装备与复活时间。
void TacticalRules::WriteTacticalSnapshot(SimTacticalSnapshot& out, std::size_t leader) const {
    const auto slot = ControlledSlot(leader);
    out.hud = MatchHud(slot);
    if (slot < kMaxPlayers) {
        out.local = slots[slot].state.tactical;
        out.respawn_ticks = slots[slot].state.respawn_timer_ticks;
    }
}

} // namespace sim::world_detail
