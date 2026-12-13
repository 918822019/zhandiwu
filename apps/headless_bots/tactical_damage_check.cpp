#include "tactical_gameplay_check.hpp"
#include "allocation_window.hpp"
#include "sim/sim_world.hpp"
#include <cstdint>
#include <iterator>

namespace tactical_check {
using sim::SimWorld;

// 由战术验收入口收进同一个命名空间。各组沿不同的直线摆放，互不挡路。
// 发起者蹲下，目标站立，保证远近命中都落在躯干，方便单独检查距离系数。
bool RangeDamageCheck() {
    struct Case {
        std::uint8_t weapon;
        float distance;
        std::uint8_t damage;
    };
    // 依次检查开始衰减处、中点和超过最远距离后的下限。狙击枪在远处仍是原伤害。
    constexpr Case cases[] = {
        {SIM_WEAPON_SMG, 25, 25}, {SIM_WEAPON_SMG, 42.5f, 20}, {SIM_WEAPON_SMG, 62, 15},
        {SIM_WEAPON_ASSAULT, 45, 34}, {SIM_WEAPON_ASSAULT, 72.5f, 30}, {SIM_WEAPON_ASSAULT, 102, 26},
        {SIM_WEAPON_SNIPER, 120, 80}
    };
    SimWorld world({.tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    bool pass = true;
    unsigned hits = 0;
    {
        const AllocationWindow track;
        for (std::size_t i = 0; i < std::size(cases); ++i) {
            const float x = 5.0f * float(i);
            world.SetCharacterState(2*i, {.position = {x, 0.1f, 0}});
            world.SetCharacterState(2*i+1, {.position = {x, 0.1f, cases[i].distance}});
            pass &= world.ConfigureSlot(2*i, 0, 0, false, cases[i].weapon);
        }
        for (int i = 0; i < 20; ++i) world.StepServer(inputs);
        for (std::size_t i = 0; i < std::size(cases); ++i) {
            inputs[2*i] = {.view_interp_tick = 21, .button_mask = SIM_BTN_CROUCH | SIM_BTN_FIRE_PRIMARY};
        }
        for (int step = 0; step < 15; ++step) {
            world.StepServer(inputs);
            inputs = {};
            if (step == 0) {
                // 第三组发射后马上靠近目标。伤害仍应按原来的 62 米计算。
                auto moved = world.GetCharacterState(4);
                moved.position.z = 40;
                world.SetCharacterState(4, moved);
            }
            for (const auto& hit : world.BallisticEvents()) {
                if (hit.fx.fx_type != SIM_FX_IMPACT_PLAYER) continue;
                const auto i = std::size_t(hit.fx.shooter_slot) / 2;
                pass &= i < std::size(cases) && hit.fx.target_slot == 2*i+1 &&
                    hit.fx.hit_zone == 2 && hit.damage == cases[i].damage;
                ++hits;
            }
        }
        for (std::size_t i = 0; i < std::size(cases); ++i) {
            pass &= world.GetCharacterState(2*i+1).health == 100 - cases[i].damage;
        }
    }
    return Report("Tactical range damage", pass && hits == std::size(cases) && TrackedAllocations() == 0);
}

// 两名队员先后拆掉同一座门楼的两根柱子。所有人同队且关闭友伤，便于只观察落石。
bool FallingPiecesCheck() {
    SimWorld world({.spawn_pos = {16.55f, 0.1f, 2}, .test_scene = true, .tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    bool pass = true;
    unsigned injuries = 0, deaths = 0;
    {
        const AllocationWindow track;
        world.SetCharacterState(2, {.position = {19.45f, 0.1f, 2}});
        pass &= world.ConfigureSlot(0, 0, 0, false, SIM_WEAPON_ROCKET) &&
                world.ConfigureSlot(2, 0, 0, false, SIM_WEAPON_ROCKET);
        // 这两人距横梁中心都是 1.5 米，距柱子都超过 1.8 米。8 号则在落石范围外。
        world.SetCharacterState(4, {.position = {18, 0.1f, 6.5f}});
        world.SetCharacterState(6, {.position = {18, 0.1f, 9.5f}, .health = 35});
        world.SetCharacterState(8, {.position = {18, 0.1f, 11}});
        const auto remove_pillar = [&](std::size_t shooter) {
            inputs[shooter].button_mask = SIM_BTN_FIRE_PRIMARY;
            for (int step = 0; step < 8; ++step) {
                world.StepServer(inputs);
                inputs[shooter] = {};
                for (const auto& event : world.BallisticEvents()) {
                    if (event.fx.fx_type != SIM_FX_IMPACT_PLAYER && event.fx.fx_type != SIM_FX_PLAYER_KILL)
                        continue;
                    pass &= event.fx.shooter_slot == UINT8_MAX && event.damage == 35;
                    injuries += event.fx.fx_type == SIM_FX_IMPACT_PLAYER;
                    deaths += event.fx.fx_type == SIM_FX_PLAYER_KILL;
                }
            }
        };
        remove_pillar(0);
        pass &= world.GetBuildingMasks()[0] == 0xffe && world.MatchHud(0).stats[0].buildings_broken == 1 &&
                injuries == 0 && deaths == 0;
        remove_pillar(2);
        const auto hud = world.MatchHud(0);
        pass &= world.GetBuildingMasks()[0] == 0 && hud.stats[0].buildings_broken == 1 &&
                hud.stats[2].buildings_broken == 0 && hud.stats[0].kills == 0 && hud.stats[2].kills == 0 &&
                hud.stats[6].deaths == 1 && world.GetCharacterState(4).health == 65 &&
                world.GetCharacterState(6).health == 0 && world.GetCharacterState(8).health == 100 &&
                injuries == 2 && deaths == 1;
        // 重开后同一栋楼可以再次得分，这次由另一名队员先击中。
        world.ResetArena();
        pass &= world.GetBuildingMasks()[0] == 0xfff && world.MatchHud(0).stats[0].buildings_broken == 0 &&
                world.GetCharacterState(6).health == 100;
        remove_pillar(2);
        pass &= world.GetBuildingMasks()[0] == 0xffd && world.MatchHud(2).stats[2].buildings_broken == 1 &&
                injuries == 2 && deaths == 1;
    }
    return Report("Tactical collapse damage and reset", pass && TrackedAllocations() == 0);
}

// 分开报告，便于失败时直接定位是哪条规则没有满足。
bool TacticalDamageCheck() {
    const bool range = RangeDamageCheck();
    const bool collapse = FallingPiecesCheck();
    return range && collapse;
}

} // namespace tactical_check
