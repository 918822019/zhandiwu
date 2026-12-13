#include "tactical_gameplay_check.hpp"
#include "allocation_window.hpp"
#include "sim/client_predictor.hpp"
#include "sim/sim_world.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdint>

namespace tactical_check {
using sim::SimWorld;

// 由 tactical_gameplay_check.hpp 引入。每组先创建世界，再开始统计，连配置、步进和读取结果一起检查。
constexpr std::uint16_t kUseGadget = SIM_BTN_FIRE_EXPLOSIVE;

// 环内最早的确认只能重算后面的 127 步。这里另外在环外保存起点，完整重放 128 条指令。
bool FullPredictionRingCheck() {
    SimWorld local({.tactical_gameplay = true});
    bool pass = local.ConfigureSlotLoadout(0, 2, 1 | 8);
    sim::ClientPredictor predictor(local);
    SimWorld::LocalPhysicsState contacts{};
    constexpr auto steps = sim::ClientPredictor::kHistorySize;
    static_assert(steps == 128);
    {
        const AllocationWindow track;
        const auto start = predictor.GetCheckpoint();
        local.SaveLocalPhysics(0, contacts);
        for (std::size_t tick = 1; tick <= steps; ++tick) {
            SimInputCmd cmd{.client_tick = tick, .yaw_q16 = std::uint16_t(35 * tick), .move_forward_q7 = 127};
            if (tick == 1) cmd.button_mask = SIM_BTN_FIRE_PRIMARY;
            if (tick == 2) cmd.button_mask = SIM_BTN_RELOAD;
            if (tick >= 12 && tick < 64) cmd.button_mask = SIM_BTN_SPRINT;
            if (tick == 100) cmd.button_mask = SIM_BTN_SELECT_WEAPON | (SIM_WEAPON_SMG << 9);
            if (tick == 102) cmd.button_mask = SIM_BTN_FIRE_PRIMARY;
            if (tick == 113) cmd.button_mask = SIM_BTN_SELECT_WEAPON;
            pass &= predictor.Predict(cmd);
        }
        const auto first = predictor.GetCheckpoint();
        pass &= local.IsValidLocalPhysics(0, contacts);
        if (pass) {
            predictor.RestoreCheckpoint(start);
            local.RestoreLocalPhysics(0, contacts);
            for (std::size_t tick = 1; tick <= steps; ++tick) {
                const auto i = tick % steps;
                pass &= predictor.Predict(first.inputs[i]);
                const auto& a = first.frames[i].character;
                const auto& b = predictor.GetState();
                pass &= a.tick == b.tick && Bits(a.position, b.position) && Bits(a.linear_velocity, b.linear_velocity)
                        && a.tactical.stance == b.tactical.stance && a.tactical.weapon == b.tactical.weapon
                        && a.tactical.ammo == b.tactical.ammo && a.tactical.reload_ticks == b.tactical.reload_ticks
                        && a.tactical.fire_cooldown == b.tactical.fire_cooldown && a.pitch_q16 == b.pitch_q16;
            }
        }
    }
    std::printf("128-tick checkpoint replay, allocations %zu\n", TrackedAllocations());
    return Report("Full prediction ring with perks", pass && TrackedAllocations() == 0);
}

bool LoadoutPerksCheck() {
    SimWorld world({.tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    bool pass = true;
    {
        const AllocationWindow track;
        world.SetCharacterState(1, {.position = {0, 0.1f, 7}});
        // 0 号同时装备快速换弹和冲刺加速，1 号只装备快速恢复。失败的配置不能覆盖已选的技能。
        pass &= world.ConfigureSlotLoadout(0, 0, 1 | 8) && world.ConfigureSlotLoadout(1, 0, 4) &&
                !world.ConfigureSlotLoadout(sim::kMaxPlayers, 0, 0) &&
                !world.ConfigureSlotLoadout(0, 4, 0) && !world.ConfigureSlotLoadout(0, 0, 16);
        for (unsigned tick = 1; tick <= 305; ++tick) {
            auto& cmd = inputs[0];
            cmd = {};
            if (tick == 21) cmd.button_mask = SIM_BTN_FIRE_PRIMARY | SIM_BTN_CROUCH;
            if (tick == 22) cmd.button_mask = SIM_BTN_RELOAD;
            if (tick >= 115 && tick <= 140) {
                cmd.move_forward_q7 = 127;
                if (tick <= 135) cmd.button_mask = SIM_BTN_SPRINT;
                if (tick >= 126 && tick <= 135) cmd.button_mask |= SIM_BTN_CROUCH;
            }
            world.StepServer(inputs);
            if (tick == 1) pass &= !world.ConfigureSlotLoadout(0, 0, 0);
            const auto state = world.GetCharacterState();
            // 第 22 步开始换弹，120 步缩短为 90 步，第 112 步才补满。
            if (tick >= 22 && tick < 112)
                pass &= state.tactical.reload_ticks == 112 - tick && state.tactical.ammo == 29;
            if (tick == 112) pass &= state.tactical.reload_ticks == 0 && state.tactical.ammo == 30;
            if (tick == 125) pass &= std::abs(state.linear_velocity.z - 6.75f * 1.10f) < 0.001f;
            if (tick == 135) pass &= std::abs(state.linear_velocity.z - 4.75f * 1.10f) < 0.001f;
            if (tick == 140) pass &= std::abs(state.linear_velocity.z - 5.0f) < 0.001f;

            // 第 21 步实际受伤，180 步后加第一点，随后每三步加一点。
            const auto recovered = tick < 201 ? 0u : 1u + (tick - 201) / 3;
            pass &= world.GetCharacterState(1).health == (tick < 21 ? 100u : std::min(100u, 66u + recovered));
        }
    }
    return Report("Loadout limits, fast reload, sprint and quick regeneration", pass && TrackedAllocations() == 0);
}

bool ArmorCheck() {
    SimWorld world({.test_scene = true, .tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    bool pass = true;
    {
        const AllocationWindow track;
        // 左右两人离爆心一样远，只有 3 号穿了护甲。用 5 号实际受到的伤害作对照。
        world.SetCharacterState(1, {.position = {0, 0.1f, 7}});
        world.SetCharacterState(3, {.position = {-1.5f, 0.1f, 7}});
        world.SetCharacterState(5, {.position = {1.5f, 0.1f, 7}});
        pass &= world.ConfigureSlot(0, 0, 0, false, SIM_WEAPON_ROCKET) &&
                world.ConfigureSlotLoadout(3, 0, 2);

        // 同时在远处拆门楼。6 号和 8 号站在横梁两侧，关闭友伤后只会受到落石伤害。
        world.SetCharacterState(2, {.position = {16.55f, 0.1f, 2}});
        world.SetCharacterState(4, {.position = {19.45f, 0.1f, 2}});
        world.SetCharacterState(6, {.position = {18, 0.1f, 6.5f}});
        world.SetCharacterState(8, {.position = {18, 0.1f, 9.5f}});
        pass &= world.ConfigureSlot(2, 0, 2, false, SIM_WEAPON_ROCKET) &&
                world.ConfigureSlot(4, 0, 4, false, SIM_WEAPON_ROCKET) &&
                world.ConfigureSlotLoadout(6, 0, 2);
        for (int i = 0; i < 20; ++i) world.StepServer(inputs);
        inputs[0] = {.view_interp_tick = 21, .button_mask = SIM_BTN_CROUCH | SIM_BTN_FIRE_PRIMARY};
        inputs[2].button_mask = inputs[4].button_mask = SIM_BTN_FIRE_PRIMARY;
        for (int i = 0; i < 8; ++i) {
            world.StepServer(inputs);
            inputs = {};
        }
        const int splash = 100 - world.GetCharacterState(5).health;
        pass &= splash > 0 && world.GetCharacterState(3).health == 100 - splash * 65 / 100 &&
                world.GetCharacterState(6).health == 100 - 35 * 65 / 100 &&
                world.GetCharacterState(8).health == 65 && world.GetBuildingMasks()[0] == 0;
    }
    return Report("Flak armor against splash and falling pieces", pass && TrackedAllocations() == 0);
}

bool MedkitCheck() {
    SimWorld world({.tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    bool pass = true;
    {
        const AllocationWindow track;
        world.SetCharacterState(0, {.health = 10});
        world.SetCharacterState(2, {.position = {8, 0.1f, 0}, .health = 90});
        pass &= world.ConfigureSlot(0, 0, 0, false, SIM_WEAPON_ROCKET) &&
                world.ConfigureSlotLoadout(0, 0, 0) && world.ConfigureSlotLoadout(2, 0, 0);
        // 两人同时按下医疗包。0 号还带着爆炸型主武器，按道具键不能消耗主武器弹药。
        for (unsigned tick = 1; tick <= 925; ++tick) {
            if (tick == 915) {
                for (const auto id : {0, 2}) {
                    auto hurt = world.GetCharacterState(id);
                    hurt.health = 20;
                    world.SetCharacterState(id, hurt);
                }
            }
            inputs[0].button_mask = (tick == 21 || tick == 24 || tick == 920 || tick == 922)
                ? kUseGadget : 0;
            // 2 号在冷却完毕前一直按着，直到第 924 步才重新按下。
            inputs[2].button_mask = ((tick >= 21 && tick <= 922) || tick == 924)
                ? kUseGadget : 0;
            if (tick == 925) inputs[0].button_mask = SIM_BTN_FIRE_PRIMARY;
            world.StepServer(inputs);
            const auto state = world.GetCharacterState();
            if (tick >= 21 && tick < 321) pass &= state.health == 45;
            if (tick == 321) pass &= state.health == 46;
            if (tick == 21) pass &= world.GetCharacterState(2).health == 100;
            if (tick == 920) pass &= state.health == 20;
            if (tick == 922) pass &= state.health == 55 && world.GetCharacterState(2).health == 20;
            if (tick == 924) pass &= world.GetCharacterState(2).health == 55;
            pass &= state.tactical.ammo == (tick == 925 ? 3 : 4);
        }
        // 和服务器广播一样，只收集一次场景数据。第二个人收到自己的装备信息，通用数据和输入确认号不变。
        SimTacticalSnapshot frame{};
        world.WriteSnapshot(frame.base, 123);
        world.WriteTacticalDetails(frame, 0);
        pass &= frame.hud.local_slot_id == 0 && frame.local.weapon == SIM_WEAPON_ROCKET && frame.local.ammo == 3;
        world.WriteTacticalDetails(frame, 2);
        pass &= frame.hud.local_slot_id == 2 && frame.local.weapon == SIM_WEAPON_ASSAULT && frame.local.ammo == 30 &&
                frame.base.server_tick == 925 && frame.base.ack_client_tick_for_receiver == 123 &&
                frame.base.player_count == 2 && frame.base.projectile_count == 1;
    }
    return Report("Medkit, held input and primary trigger", pass && TrackedAllocations() == 0);
}

bool AmmoCrateCheck() {
    SimWorld world({.tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    bool pass = true;
    {
        const AllocationWindow track;
        // 四人平行朝前，互不挡路。2 号在五米内，4 号超出范围，1 号虽近却是敌人。
        world.SetCharacterState(1, {.position = {-2, 0.1f, 0}});
        world.SetCharacterState(2, {.position = {4, 0.1f, 0}});
        world.SetCharacterState(4, {.position = {6, 0.1f, 0}});
        pass &= world.ConfigureSlotLoadout(0, 1, 0);
        constexpr auto group = std::array{0, 1, 2, 4};
        for (unsigned tick = 1; tick <= 909; ++tick) {
            // 每人先各用掉两种弹匣里的一发。补给后切回原来的装备，检查收起的弹匣。
            std::uint16_t buttons = 0;
            if (tick == 1 || tick == 8 || tick == 16) buttons = SIM_BTN_FIRE_PRIMARY;
            if (tick == 2) buttons = SIM_BTN_SELECT_WEAPON | (SIM_WEAPON_SMG << 9);
            if (tick == 10) buttons = SIM_BTN_SELECT_WEAPON;
            for (const auto id : group) inputs[id].button_mask = buttons;
            if (tick == 9 || tick == 17 || tick == 907 || tick == 909)
                inputs[0].button_mask = SIM_BTN_FIRE_EXPLOSIVE;
            world.StepServer(inputs);
            if (tick == 8 || tick == 9 || tick == 10 || tick == 17 || tick == 907 || tick == 909) {
                for (const auto id : group) {
                    const bool eligible = id == 0 || id == 2;
                    int expected = tick < 10 ? 31 : 29;
                    if (eligible && (tick == 9 || tick == 10 || tick == 909)) ++expected;
                    if (!eligible && tick >= 16) --expected;
                    pass &= world.GetCharacterState(id).tactical.ammo == expected;
                }
            }
        }
    }
    return Report("Ammo crate, cached magazines, team and distance", pass && TrackedAllocations() == 0);
}

// 一枚先碰墙再落地，另一枚在门楼前直接碰到对手。两条路线相隔二十米，事件可按来源区分。
bool FragGrenadeCheck() {
    SimWorld world({.test_scene = true, .tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    bool pass = true, arcing = false, wall_bounce = false, floor_bounce = false;
    unsigned timed = 0, direct = 0, launches = 0;
    {
        const AllocationWindow track;
        world.SetCharacterState(0, {.position = {-4, 0.1f, 6}});
        world.SetCharacterState(2, {.position = {16.55f, 0.1f, 2}});
        world.SetCharacterState(1, {.position = {16.55f, 0.1f, 6.5f}});
        world.SetCharacterState(3, {.position = {15, 0.1f, 6.5f}});
        world.SetCharacterState(5, {.position = {12.5f, 0.1f, 6.5f}});
        // 7 号在柱子后方，离爆心不足五米，同时离柱子足够远，避免受到落石伤害。
        world.SetCharacterState(7, {.position = {16.55f, 0.1f, 10.1f}});
        pass &= world.ConfigureSlotLoadout(0, 2, 0) && world.ConfigureSlotLoadout(2, 2, 0);
        for (unsigned tick = 1; tick <= 721; ++tick) {
            inputs[0].button_mask = (tick == 1 || tick == 91 || tick == 719 || tick == 721)
                ? kUseGadget : 0;
            inputs[2].button_mask = tick == 1 ? SIM_BTN_CROUCH | SIM_BTN_FIRE_EXPLOSIVE : 0;
            world.StepServer(inputs);
            for (const auto& p : world.Projectiles()) {
                if (!p.active || p.shooter_slot != 0) continue;
                pass &= p.bounces <= 2;
                if (p.spawn_tick == tick) {
                    ++launches;
                    pass &= (tick == 1 || tick == 721) && std::abs(p.velocity.z - 22.0f) < 0.05f;
                }
                // 水平投出后先向下加速。撞墙后水平速度变成负值，接触地面后垂直速度转为正值。
                arcing |= tick == 3 && p.position.y < p.previous_position.y && p.velocity.y < -0.3f;
                wall_bounce |= p.velocity.z < 0 && p.velocity.z > -22.0f;
                floor_bounce |= p.velocity.y > 0 && p.position.y < 1.0f;
            }
            for (const auto& e : world.BallisticEvents()) {
                if (e.fx.fx_type != SIM_FX_IMPACT_WORLD) continue;
                if (e.fx.shooter_slot == 0) {
                    ++timed;
                    pass &= tick == 90;
                } else if (e.fx.shooter_slot == 2) {
                    ++direct;
                    pass &= tick < 20 && e.fx.pos[2] > 5.5f && e.fx.pos[2] < 6.5f;
                }
            }
            if (tick == 20) {
                const auto near_hp = world.GetCharacterState(3).health;
                const auto far_hp = world.GetCharacterState(5).health;
                pass &= world.GetCharacterState(1).health < 100 && near_hp < far_hp && far_hp < 100 &&
                        world.GetCharacterState(7).health == 100 && world.GetBuildingMasks()[0] != 0xfff;
            }
        }
    }
    std::printf("Frag: arc=%d wall=%d floor=%d timed=%u direct=%u throws=%u alloc=%zu\n",
                arcing, wall_bounce, floor_bounce, timed, direct, launches, TrackedAllocations());
    return Report("Frag trajectory, direct hit, cover, breach and cooldown",
                  pass && arcing && wall_bounce && floor_bounce && timed == 1 && direct == 1 &&
                  launches == 2 && TrackedAllocations() == 0);
}

// 0 号在原点投烟，1 号电脑与 3 号敌人各离原点八米。两人都在烟外，只有视线穿过烟雾。
bool SmokeGrenadeCheck() {
    SimWorld world({.tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    bool pass = true;
    unsigned landed = 0, resumed = 0, smoke_events = 0;
    {
        const AllocationWindow track;
        constexpr std::array flags{sim::Vec3{8, 0, 0}};
        world.SetCharacterState(1, {.position = {8, 0.1f, 0}});
        world.SetCharacterState(3, {.position = {-8, 0.1f, 0}});
        pass &= world.ConfigureFlags(flags) && world.ConfigureSlotLoadout(0, 3, 0) &&
                world.ConfigureSlot(1, 0, 1, true, SIM_WEAPON_ASSAULT);
        for (unsigned tick = 1; tick <= 930; ++tick) {
            // 直接朝脚下投出，首次落点靠近原点。冷却即将结束时提前按一次，再在满 900 步时重试。
            inputs[0].pitch_q16 = std::uint16_t(-16200);
            inputs[0].button_mask = (tick == 1 || tick == 100 || tick == 899 || tick == 901)
                ? kUseGadget : 0;
            world.StepServer(inputs);
            // 投出到落地之间，电脑应该已经找到对手。烟雾出现后必须立刻挡住缓存中的目标。
            const bool firing = (world.GetCharacterState(1).tactical.previous_buttons & SIM_BTN_FIRE_PRIMARY) != 0;
            if (tick == 1) pass &= firing;
            for (const auto& e : world.BallisticEvents()) {
                if (e.fx.shooter_slot != 0 || e.fx.fx_type != SIM_FX_IMPACT_WORLD) continue;
                ++smoke_events;
                if (landed) {
                    pass &= tick > 901;
                    continue;
                }
                landed = tick;
                pass &= landed > 1 && landed < 30 && std::abs(e.fx.pos[1]) < 0.2f;
            }
            // 电脑在己方旗点原地等候。检查它的开火意图，避免把一次射偏误判成视线被挡。
            if (landed && tick > landed && !resumed && firing) {
                resumed = tick;
                world.SetCharacterState(1, {.active = false});
            }
        }
        // 烟区必须挡满 480 步。电脑分四组轮流检查视线，所以最多再等四步。
        pass &= landed && resumed > landed + 480 && resumed <= landed + 484 && smoke_events == 2;
    }
    std::printf("Smoke: landed=%u bot resumed=%u events=%u alloc=%zu\n",
                landed, resumed, smoke_events, TrackedAllocations());
    return Report("Smoke, bot visibility and cooldown", pass && TrackedAllocations() == 0);
}

} // namespace tactical_check
