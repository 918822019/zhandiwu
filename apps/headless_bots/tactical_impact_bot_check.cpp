#include "tactical_gameplay_check.hpp"
#include "allocation_window.hpp"
#include "sim/sim_world.hpp"
#include <array>
#include <cmath>
#include <cstdint>

namespace tactical_check {
using sim::SimWorld;

// 由 tactical_gameplay_check.hpp 在测试命名空间内引入，复用其中的矮墙地图和结果输出。
bool RocketAndPitchCheck() {
    SimWorld world({.test_scene = true, .tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    unsigned direct_hits = 0;
    sim::Vec3 center{};
    bool explosion = false, upward = false;
    bool pass = true;
    {
        const AllocationWindow track;
        // 内置场景的墙在 z=8。1 号挡在墙前，3、5 号在同侧，7 号在墙后但仍在三米范围内。
        world.SetCharacterState(0, {.position = {-4, 0.1f, 0}});
        world.SetCharacterState(1, {.position = {-4, 0.1f, 7}});
        world.SetCharacterState(3, {.position = {-3, 0.1f, 7}});
        world.SetCharacterState(5, {.position = {-1.5f, 0.1f, 7}});
        world.SetCharacterState(7, {.position = {-4, 0.1f, 9}});
        pass &= world.ConfigureSlot(0, 0, 0, false, SIM_WEAPON_ROCKET);
        for (int i = 0; i < 20; ++i) world.StepServer(inputs);

        // 另一个角色已有后坐力。既要看玩家视角，也要看实际发射方向，防止只修好其中一个。
        world.SetCharacterState(2, {.position = {30, 0.1f, 0}, .tactical = {.recoil_q16 = 512}});
        inputs[2] = {.pitch_q16 = 16190, .button_mask = SIM_BTN_FIRE_PRIMARY};
        // 蹲姿使轨迹穿过躯干。直击应只扣一次 60 点，若穿过角色撞墙，爆心位置也会错误。
        inputs[0] = {.view_interp_tick = 21, .button_mask = SIM_BTN_CROUCH | SIM_BTN_FIRE_PRIMARY};
        for (int i = 0; i < 8; ++i) {
            world.StepServer(inputs);
            for (const auto& e : world.BallisticEvents()) {
                if (e.fx.shooter_slot == 2 && e.fx.fx_type == SIM_FX_MUZZLE_FLASH)
                    upward = e.fx.normal[1] > 0.99f && e.fx.normal[2] > 0;
                if (e.fx.shooter_slot != 0) continue;
                if (e.fx.fx_type == SIM_FX_IMPACT_PLAYER && e.fx.target_slot == 1) {
                    ++direct_hits;
                    pass &= e.fx.hit_zone == 2 && e.damage == 60;
                }
                if (e.fx.fx_type == SIM_FX_IMPACT_WORLD) {
                    explosion = e.fx.pos[2] > 6.5f && e.fx.pos[2] < 7;
                    center = {e.fx.pos[0], e.fx.pos[1], e.fx.pos[2]};
                }
            }
            if (!i) pass &= world.GetCharacterState(2).pitch_q16 == 16200;
            inputs = {};
            inputs[2].pitch_q16 = std::uint16_t(-20000);
        }
        pass &= world.GetCharacterState(2).pitch_q16 == std::uint16_t(-16200);
        // 爆心处扣 60 点，三米外缘扣 21 点，每远一米少扣 13 点。按躯干算，允许有 1 点取整误差。
        for (const auto id : {3, 5}) {
            const auto target = world.GetCharacterState(id);
            const auto p = target.position;
            const float x = p.x - center.x, y = p.y + 0.9f - center.y, z = p.z - center.z;
            const float expected_hp = 40 + 13 * std::sqrt(x*x + y*y + z*z);
            pass &= std::abs(target.health - expected_hp) <= 1.0f;
        }
        pass &= world.GetCharacterState(1).health == 40 && world.GetCharacterState(7).health == 100;
    }
    return Report("Rocket direct hit, splash cover and pitch limits",
                  pass && direct_hits == 1 && explosion && upward && TrackedAllocations() == 0);
}

bool BotDefenseAndSightCheck() {
    SimWorld world({.test_scene = true, .tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    bool pass = true;
    {
        const AllocationWindow track;
        // 先让 0 号独自占领南面的旗点，再让不同小队的机器人从两个旗点中间出发。
        constexpr std::array flags{sim::Vec3{-4, 0, 6}, sim::Vec3{-4, 0, 23}};
        world.SetCharacterState(0, {.position = {-4, 0.1f, 6}});
        pass &= world.ConfigureFlags(flags) && world.ConfigureSlot(2, 0, 2, true, SIM_WEAPON_ASSAULT);
        for (int i = 0; i < 100; ++i) world.StepServer(inputs);
        pass &= world.MatchHud(0).flags[0].owner == 0;
        world.SetCharacterState(2, {.position = {-4, 0.1f, 16}});
        world.StepServer(inputs);
        pass &= world.GetCharacterState(2).linear_velocity.z > 0;

        // 敌人从墙后进入己方旗点。双方人数相同，进度仍是满的，只有看争夺人数才能决定回防。
        world.SetCharacterState(1, {.position = {-4, 0.1f, 7}});
        world.StepServer(inputs);
        // 输入先于本步的据点结算。在得知争夺之前仍继续进攻，可单独证明视线被墙挡住。
        const auto hidden = world.GetCharacterState(2);
        pass &= hidden.linear_velocity.z > 0 && !(hidden.tactical.previous_buttons & SIM_BTN_FIRE_PRIMARY);
        const auto flag = world.MatchHud(0).flags[0];
        pass &= flag.progress == 100 && flag.occupants[0] == 1 && flag.occupants[1] == 1;
        world.StepServer(inputs);
        const auto defending = world.GetCharacterState(2);
        pass &= defending.linear_velocity.z < 0 && !(defending.tactical.previous_buttons & SIM_BTN_FIRE_PRIMARY);

        // 让敌人离开一整步，清空上一帧的争夺人数。再放到两米高的墙顶，机器人移到 21 米外。
        world.SetCharacterState(1, {.active = false});
        world.StepServer(inputs);
        world.SetCharacterState(1, {.position = {-4, 2.02f, 8}});
        world.SetCharacterState(2, {.position = {-4, 0.02f, -13}});
        world.StepServer(inputs);
        const auto aiming = world.GetCharacterState(2);
        pass &= (aiming.tactical.previous_buttons & SIM_BTN_FIRE_PRIMARY) && aiming.pitch_q16 > 0 &&
                aiming.pitch_q16 <= 16200;
        bool fired_up = false;
        for (const auto& e : world.BallisticEvents())
            if (e.fx.shooter_slot == 2 && e.fx.fx_type == SIM_FX_MUZZLE_FLASH)
                fired_up = e.fx.normal[1] > 0.05f && e.fx.normal[2] > 0.95f;
        pass &= fired_up;
    }
    return Report("Bot cover, flag defense and elevated target", pass && TrackedAllocations() == 0);
}

bool BotVaultCheck() {
    const auto map = VaultMap();
    SimWorld world({.tactical_gameplay = true}, map);
    SimWorld high({.spawn_pos = {-4, 0.1f, 6.5f}, .test_scene = true, .tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    bool vaulted = false;
    bool pass = true;
    {
        const AllocationWindow track;
        // 旗点在矮墙正后方。既要看到翻越动作，也要确认机器人最终到了墙的另一侧。
        constexpr std::array flags{sim::Vec3{0, 0, 15}};
        pass &= world.ConfigureFlags(flags) && world.ConfigureSlot(0, 0, 0, true, SIM_WEAPON_ASSAULT);
        for (int i = 0; i < 140; ++i) {
            world.StepServer(inputs);
            vaulted |= world.GetCharacterState().tactical.stance == SIM_STANCE_VAULT;
        }
        pass &= world.GetCharacterState().position.z > 9.5f;
        // 内置高墙宽四米，必须从某个墙角绕到后方，不能一直正对墙面跳跃。
        constexpr std::array beyond{sim::Vec3{-4, 0, 15}};
        pass &= high.ConfigureFlags(beyond) && high.ConfigureSlot(0, 0, 0, true, SIM_WEAPON_ASSAULT);
        for (int i = 0; i < 180; ++i) {
            high.StepServer(inputs);
            pass &= !(high.GetCharacterState().tactical.previous_buttons & SIM_BTN_JUMP);
        }
        pass &= high.GetCharacterState().position.z > 12;
    }
    return Report("Bot vault and high wall detour", pass && vaulted && TrackedAllocations() == 0);
}

bool ImpactAndBotChecks() {
    const bool impacts = RocketAndPitchCheck();
    const bool defense = BotDefenseAndSightCheck();
    const bool vault = BotVaultCheck();
    return impacts && defense && vault;
}

} // namespace tactical_check
