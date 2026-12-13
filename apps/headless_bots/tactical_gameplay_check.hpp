#pragma once
#include "../allocation_window.hpp"
#include "sim/client_predictor.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <vector>

namespace tactical_check {
using sim::CharacterState;
using sim::SimWorld;
constexpr float dt = SimWorld::kFixedDeltaTime;

// 逐项输出无窗口测试的名称与结果，把布尔值传回上层决定最终的验收状态。
inline bool Report(const char* label, bool pass) {
    std::printf("%s : %s\n", label, pass ? "PASS" : "FAIL");
    return pass;
}
// 按位比较两个三维位置的三个浮点分量，检测同一串输入在预测与权威世界里是否产生完全相同的结果。
inline bool Bits(sim::Vec3 a, sim::Vec3 b) {
    return std::bit_cast<std::array<std::uint32_t, 3>>(a) ==
           std::bit_cast<std::array<std::uint32_t, 3>>(b);
}

// 两份内存测试地图共用同一套 CRC 写法。跳过 16 字节文件头，只计算后面的正文。
inline void StampMapCrc(std::span<std::byte> bytes) {
    std::uint64_t crc = 0;
    for (std::size_t i = 16; i < bytes.size(); ++i) {
        crc ^= std::uint64_t(bytes[i]) << 56;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc << 1) ^ ((crc >> 63) ? UINT64_C(0x42f0e1eba9ea3693) : 0);
    }
    for (unsigned i = 0; i < 8; ++i) bytes[8+i] = std::byte(crc >> (8*i));
}

// SMAP v1 with one low obstacle, independent of legacy test geometry.
// 直接在内存里组装只含一个矮障碍的合法地图。尺寸和校验值由测试确定，翻越用例无需依赖外部关卡文件。
inline auto VaultMap() {
    std::array<std::byte, 49> bytes{};
    auto write = [&](std::size_t at, std::uint64_t value, unsigned size) {
        for (unsigned i = 0; i < size; ++i) bytes[at+i] = std::byte(value >> (8*i));
    };
    write(0, 0x50414d53, 4); write(4, 1, 2); write(16, 1, 2);
    // 这个障碍的中心 Y 和半高都是 0.45 米，所以底面在地面，顶面在 0.90 米。后面检查的翻越最高点应高于它。
    const std::array<float, 7> box{0, 0.45f, 9, 2, 0.45f, 0.15f, 0};
    for (std::size_t i = 0; i < box.size(); ++i) write(21 + 4*i, std::bit_cast<std::uint32_t>(box[i]), 4);
    StampMapCrc(bytes);
    return bytes;
}
// 一份局部世界实时预测，另一份权威世界延后收到同样的输入。用两个长度为 6 的环模拟上下行各 6 步延迟，逐帧比较滑行和翻越结果。
inline bool Movement() {
    const auto map = VaultMap();
    SimWorld auth({.tactical_gameplay = true}, map);
    SimWorld local({.tactical_gameplay = true}, map);
    sim::ClientPredictor pred(local);
    SimWorld::PlayerInputs inputs{};
    std::array<SimInputCmd, 6> up{};
    std::array<CharacterState, 6> down{};
    bool pass = true;
    unsigned slides = 0, vaults = 0, rollbacks = 0, acks = 0;
    bool jumped = false;
    float first_slide = 0, last_slide = 0, peak = 0;
    {
        const AllocationWindow track;
        for (std::uint64_t tick = 1; tick <= 220; ++tick) {
            auto before = pred.GetState();
            SimInputCmd cmd{};
            cmd.client_tick = tick;
            if (tick >= 16 && tick < 32) cmd.button_mask = SIM_BTN_SPRINT;
            if (tick >= 32 && tick < 42) cmd.button_mask = SIM_BTN_SPRINT | SIM_BTN_CROUCH;
            // 第一次请求发生在冲刺后，满足滑行条件。第 70 步再次请求时仍在冷却中，后面的滑行累计数应只有一次动作的 24 步。
            if (tick == 42 || tick == 70) cmd.button_mask = SIM_BTN_SPRINT | SIM_BTN_SLIDE;
            if (tick >= 43 && tick <= 80 && tick != 70) cmd.button_mask = SIM_BTN_SPRINT;
            if (tick >= 16 && tick <= 160) cmd.move_forward_q7 = 127;
            if (!jumped && before.position.z > 8.25f && before.position.z < 8.5f && tick > 75) {
                cmd.button_mask = SIM_BTN_JUMP;
                jumped = true;
                std::printf("Vault attempt tick %llu z %.3f grounded %d\n", (unsigned long long)tick, before.position.z, before.is_supported);
            }
            pass &= pred.Predict(cmd);
            const auto& now = pred.GetState();
            if (tick == 30) pass &= now.tactical.stance == SIM_STANCE_SPRINT &&
                std::abs(now.linear_velocity.z - 6.75f) < 0.001f;
            if (tick == 40) pass &= now.tactical.stance == SIM_STANCE_CROUCH_SPRINT &&
                now.crouched && std::abs(now.linear_velocity.z - 4.75f) < 0.001f;
            if (now.tactical.stance == SIM_STANCE_SLIDE) {
                ++slides;
                if (slides == 1) first_slide = now.linear_velocity.z;
                last_slide = now.linear_velocity.z;
                pass &= now.crouched && now.tactical.slide_ticks == 24 - slides;
            }
            if (tick == 65) pass &= now.tactical.slide_cooldown == 45;
            if (now.tactical.stance == SIM_STANCE_VAULT) {
                ++vaults;
                peak = std::max(peak, now.position.y);
            }
            // 先取出环中 6 步前的数据，再覆盖当前槽。例如第 1 步的输入在第 7 步到达独服，在第 13 步返回确认，往返 12 步即 200 毫秒。
            const auto index = std::size_t((tick - 1) % 6);
            if (tick > 12) {
                const auto& frame = pred.GetCheckpoint().frames[down[index].tick % 128].character;
                pass &= Bits(frame.position, down[index].position);
                const auto ack = pred.Reconcile(down[index]);
                pass &= ack.accepted && ack.position_error_squared == 0;
                rollbacks += ack.rolled_back;
                ++acks;
            }
            if (tick > 6) {
                inputs[0] = up[index];
                auth.StepServer(inputs);
                down[index] = auth.GetCharacterState();
            }
            up[index] = cmd;
        }
    }
    std::printf("200ms RTT: %u ACKs, %u rollbacks, slide %u ticks %.3f -> %.3f, vault %u ticks peak %.3f, alloc=%zu\n",
        acks, rollbacks, slides, first_slide, last_slide, vaults, peak, TrackedAllocations());
    return Report("Tactical movement", pass && acks == 208 && !rollbacks && slides == 24 &&
        std::abs(first_slide - 7.25f) < 0.001f && std::abs(last_slide - 3.0f) < 0.001f &&
        vaults == 18 && peak > 0.90f && pred.GetState().position.z > 9.3f && TrackedAllocations() == 0);
}
// 在同一份权威世界里检查装备状态、角色切换等游戏规则。队员摆在不同距离，便于唯一判断切换时应该选中哪位。
inline bool WeaponAndSwap() {
    SimWorld auth({.test_scene = true, .tactical_gameplay = true});
    auth.SetCharacterState(1, {.position = {0, 0.1f, 7}});
    auth.SetCharacterState(3, {.position = {24, 0.1f, 28}});
    auth.SetCharacterState(5, {.position = {35, 0.1f, 40}});
    auth.SetCharacterState(7, {.position = {50, 0.1f, 50}});
    bool pass = auth.ConfigureSlot(0, 0, 0, false, SIM_WEAPON_SNIPER) &&
        auth.ConfigureSlot(1, 1, 1, false, SIM_WEAPON_ASSAULT) &&
        auth.ConfigureSlot(3, 1, 1, true, SIM_WEAPON_SMG) &&
        auth.ConfigureSlot(5, 1, 1, true, SIM_WEAPON_ROCKET) &&
        auth.ConfigureSlot(7, 1, 1, true, SIM_WEAPON_ASSAULT);
    // Spawn squad mates with distinct distances so nearest-live selection is unambiguous.
    using Runtime = std::unique_ptr<SimClientRuntime, decltype(&sim_client_destroy)>;
    Runtime client(sim_client_create(1, SIM_COORD_RH_YUP_METERS), &sim_client_destroy);
    SimTacticalSnapshot snap{};
    SimWorld::PlayerInputs cmds{};
    unsigned damage = 0, rewound = 0;
    std::size_t chosen = 0;
    unsigned predicted_ticks = 0;
    {
        const AllocationWindow track;
        for (std::uint64_t tick = 1; tick <= 205; ++tick) {
            cmds[0] = {};
            if (tick == 48) {
                cmds[0].button_mask = SIM_BTN_FIRE_PRIMARY;
                cmds[0].view_interp_tick = 42;
                cmds[0].pitch_q16 = 110;
            }
            // 换弹也按模拟步计时，后面分别在第 49、198、199 步查看剩余时间，检查动作不会提前一帧补满。
            if (tick == 49) cmds[0].button_mask = SIM_BTN_RELOAD;
            if (chosen) {
                // The switched player moves away from the other squad members.
                SimInputCmd input{};
                input.yaw_q16 = 32768;
                input.move_forward_q7 = 127;
                input.button_mask = SIM_BTN_SPRINT;
                const auto* view = sim_client_tick_and_interpolate(client.get(), dt, &input);
                pass &= view->submitted_input_count == 1;
                cmds[1] = view->submitted_inputs[0];
            }
            auth.StepServer(cmds);
            if (chosen) {
                auth.WriteTacticalSnapshot(snap, std::uint32_t(tick), 1);
                pass &= sim_client_ingest_tactical_snapshot(client.get(), &snap);
                const auto* view = sim_client_tick_and_interpolate(client.get(), 0, nullptr);
                // 对刚接管的队员，连续 120 步核对 ACK（已处理的输入号）、位置误差和回滚次数，能发现换人后仍沿用旧角色预测历史的问题。
                if (predicted_ticks < 120) {
                    if (view->last_ack_tick != tick || view->last_position_error_squared != 0 ||
                        view->rollback_count != 0) {
                        if (predicted_ticks < 4 || predicted_ticks % 30 == 0)
                            std::printf("post-swap tick %llu ack %u error %.7f rolls %llu\n",
                                (unsigned long long)tick, view->last_ack_tick, view->last_position_error_squared,
                                (unsigned long long)view->rollback_count);
                        pass = false;
                    }
                    ++predicted_ticks;
                }
            }
            for (const auto& e : auth.BallisticEvents()) {
                if (e.fx.fx_type == SIM_FX_PLAYER_KILL && e.fx.target_slot == 1 && e.fx.shooter_slot == 0) {
                    damage = e.damage;
                    rewound = e.rewind_ticks;
                    chosen = auth.ControlledSlot(1);
                    auth.WriteTacticalSnapshot(snap, std::uint32_t(tick), 1);
                    pass &= sim_client_ingest_tactical_snapshot(client.get(), &snap);
                    pass &= sim_client_local_slot(client.get()) == chosen;
                }
            }
            if (tick == 48) pass &= auth.MatchHud(0).ammo == 4 && auth.MatchHud(0).recoil_q16 > 0 &&
                auth.GetCharacterState(0).pitch_q16 > 110;
            if (tick == 49) pass &= auth.MatchHud(0).reload_ticks == 150;
            if (tick == 198) pass &= auth.MatchHud(0).reload_ticks == 1;
            if (tick == 199) pass &= auth.MatchHud(0).reload_ticks == 0 && auth.MatchHud(0).ammo == 5 &&
                auth.GetCharacterState(0).pitch_q16 == 0;
        }
        cmds[1] = {};
        cmds[1].button_mask = SIM_BTN_SQUAD_SWAP;
        auth.StepServer(cmds);
        auth.WriteTacticalSnapshot(snap, 206, 1);
        pass &= sim_client_ingest_tactical_snapshot(client.get(), &snap);
        // 这是第 206 步的手动换人，之前那次由倒地自动触发。客户端应采用新槽号，而击杀与死亡仍归属当时的原角色。
        const auto next = auth.ControlledSlot(1);
        pass &= next != chosen && sim_client_local_slot(client.get()) == next;
        SimMatchHudState hud{};
        pass &= sim_client_get_match_hud(client.get(), &hud) && hud.local_slot_id == next &&
            hud.stats[0].headshots == 1 && hud.stats[1].deaths == 1;
    }
    std::printf("Sniper damage=%u rewind=%u; swap slot=%zu; 120 predicted ticks; alloc=%zu\n",
        damage, rewound, chosen, TrackedAllocations());
    return Report("Weapon/reload and squad transfer", pass && damage == 160 && rewound == 6 &&
        chosen == 3 && predicted_ticks == 120 && TrackedAllocations() == 0);
}
// 先建好世界和客户端，再统计从阵亡、等待到多次部署期间的内存申请。
inline bool ManualDeployAndSpawnChoice() {
    SimWorld world({.test_scene = true, .tactical_gameplay = true});
    // 另备一个本地预测世界，单独验证近距离复活时的镜头和装备。
    SimWorld local({.tactical_gameplay = true});
    sim::ClientPredictor prediction(local);
    using Runtime = std::unique_ptr<SimClientRuntime, decltype(&sim_client_destroy)>;
    Runtime client(sim_client_create(1, SIM_COORD_RH_YUP_METERS), &sim_client_destroy);
    if (!client) return Report("Manual deploy client", false);
    constexpr sim::Vec3 hq{0, 0.1f, 7}, a{-24, 0, -24}, b{24, 0, -24};
    // 地面到 x=200 米为止。6 号能从边缘占领 C，但 C 周围 4 米内没有地面。
    constexpr std::array flags{a, b, sim::Vec3{205, 0, 0}};
    SimWorld::PlayerInputs cmds{};
    SimTacticalSnapshot snap{};
    bool pass = true;
    {
        const AllocationWindow track;
        // 1 号是玩家。两个电脑队友中，3 号更近，方便检查是否只按槽号挑人。4、5 号属于别的小队，负责占点。
        world.SetCharacterState(1, {.position = hq});
        world.SetCharacterState(2, {.position = {135, 0.1f, 135}});
        world.SetCharacterState(3, {.position = {75, 0.1f, 75}});
        world.SetCharacterState(4, {.position = a});
        world.SetCharacterState(5, {.position = b});
        world.SetCharacterState(6, {.position = {199.25f, 0.1f, 0}});
        pass &= world.ConfigureFlags(flags) &&
            world.ConfigureSlot(0, 0, 0, false, SIM_WEAPON_SNIPER) &&
            world.ConfigureSlot(1, 1, 1, false, SIM_WEAPON_ASSAULT) &&
            world.ConfigureSlot(2, 1, 1, true, SIM_WEAPON_ASSAULT) &&
            world.ConfigureSlot(3, 1, 1, true, SIM_WEAPON_ASSAULT) &&
            world.ConfigureSlot(4, 1, 4, false, SIM_WEAPON_ASSAULT) &&
            world.ConfigureSlot(5, 1, 4, false, SIM_WEAPON_ASSAULT) &&
            world.ConfigureSlot(6, 1, 4, false, SIM_WEAPON_ASSAULT);

        // 每步保留手动模式。复活点编号只在点击确认时跟着发出。
        const auto step = [&](std::uint16_t buttons = 0) {
            cmds[1].button_mask = SIM_BTN_MANUAL_DEPLOY | buttons;
            world.StepServer(cmds);
            return world.GetCharacterState(1);
        };
        const auto confirm = [](unsigned id) {
            return std::uint16_t(SIM_BTN_DEPLOY_CONFIRM | (id << SIM_BTN_SPAWN_POINT_SHIFT));
        };
        // 沿用上个用例中第 48 步的命中。这里有活队友，但玩家应该保留原来的角色。
        for (int i = 1; i < 48; ++i) step();
        cmds[0] = {.view_interp_tick = 42, .pitch_q16 = 110, .button_mask = SIM_BTN_FIRE_PRIMARY};
        const auto killed = step();
        cmds[0] = {};
        pass &= killed.health == 0 && killed.respawn_timer_ticks == 180 &&
            world.ControlledSlot(1) == 1 && world.MatchHud(1).squad_alive == 2;

        // 第一步提前换好装备，之后逐步检查剩余时间，归零后再等 6 步也不能自动复活。
        const auto selected = step(SIM_BTN_SELECT_WEAPON | (SIM_WEAPON_SMG << 9));
        pass &= selected.health == 0 && selected.respawn_timer_ticks == 179 &&
            selected.tactical.weapon == SIM_WEAPON_SMG && selected.tactical.ammo == 32;
        for (int left = 178; left >= -6; --left) {
            const auto waiting = step();
            pass &= waiting.health == 0 && waiting.respawn_timer_ticks == (left > 0 ? left : 0) &&
                world.ControlledSlot(1) == 1;
        }
        pass &= world.MatchHud(1).flags[0].owner == 1 && world.MatchHud(1).flags[1].owner == 1;

        // 144 Hz 的一帧不够模拟一步。点击 A 后松手并预览 B，下一条指令仍要带着确认键和 A 的编号。
        world.WriteTacticalSnapshot(snap, std::uint32_t(world.GetCharacterState(1).tick), 1);
        pass &= sim_client_ingest_tactical_snapshot(client.get(), &snap);
        const SimInputCmd click{.button_mask = std::uint16_t(SIM_BTN_MANUAL_DEPLOY | confirm(1))};
        const SimInputCmd released{.button_mask = SIM_BTN_MANUAL_DEPLOY};
        const SimInputCmd preview{.button_mask = SIM_BTN_MANUAL_DEPLOY | (2u << SIM_BTN_SPAWN_POINT_SHIFT)};
        auto view = sim_client_tick_and_interpolate(client.get(), 1.0f / 144, &click);
        pass &= view->submitted_input_count == 0;
        view = sim_client_tick_and_interpolate(client.get(), dt, &preview);
        if (view->submitted_input_count != 1) return Report("Manual deploy input count", false);
        pass &= view->submitted_inputs[0].button_mask == click.button_mask;
        const auto deployed = step(view->submitted_inputs[0].button_mask);
        // 平地上检查脚下确有支撑。角色半径为 0.35 米，两个人中心至少相隔 0.7 米。
        const auto distance_sq = [](sim::Vec3 p, sim::Vec3 q) {
            const float x = p.x - q.x, z = p.z - q.z;
            return x*x + z*z;
        };
        const auto near_ground = [&](const CharacterState& state, sim::Vec3 center) {
            const float d2 = distance_sq(state.position, center);
            return state.health == 100 && state.is_supported && std::abs(state.position.y) < 0.1f &&
                d2 >= 0.7f * 0.7f && d2 <= 5.0f * 5.0f;
        };
        pass &= near_ground(deployed, a) && deployed.tactical.weapon == SIM_WEAPON_SMG &&
            deployed.tactical.ammo == 32;

        // 一米的小误差平时会慢慢消除，复活时必须立即归零。故意保留旧装备，验证快照能纠正它。
        auto nearby = killed;
        nearby.tick = deployed.tick - 1;
        nearby.respawn_timer_ticks = 1;
        nearby.position = deployed.position;
        nearby.position.x += 1.0f;
        prediction.SwitchSlot(1, nearby);
        pass &= prediction.Predict(view->submitted_inputs[0]) && prediction.GetState().tick == deployed.tick &&
            !prediction.GetState().health && !prediction.GetState().respawn_timer_ticks;
        pass &= prediction.Reconcile(deployed).rolled_back && Bits(prediction.GetVisualErrorOffset(), {}) &&
            Bits(prediction.GetRenderPosition(0), deployed.position) &&
            prediction.GetState().tactical.weapon == SIM_WEAPON_SMG && prediction.GetState().tactical.ammo == 32;

        // 服务器确认复活后，镜头立即到新位置。一次画面补算两步时也只允许第一条指令带部署请求。
        world.WriteTacticalSnapshot(snap, std::uint32_t(deployed.tick), 1);
        pass &= sim_client_ingest_tactical_snapshot(client.get(), &snap);
        view = sim_client_tick_and_interpolate(client.get(), 0, nullptr);
        pass &= Bits({view->camera_pos[0], view->camera_pos[1], view->camera_pos[2]}, deployed.position);
        view = sim_client_tick_and_interpolate(client.get(), 2 * dt, &click);
        pass &= view->submitted_input_count == 2 && view->submitted_inputs[0].button_mask == click.button_mask &&
            view->submitted_inputs[1].button_mask == released.button_mask;
        // 下一张画面还按着同一个键，不能因为上一张画面补了两步就再次触发。
        view = sim_client_tick_and_interpolate(client.get(), 2 * dt, &click);
        pass &= view->submitted_input_count == 2 && view->submitted_inputs[0].button_mask == released.button_mask &&
            view->submitted_inputs[1].button_mask == released.button_mask;

        // 刚复活时按住确认不能又死一次。松开再按才是菜单里的“重新部署”，只扣一张票，且没有击杀者。
        const auto redeploy = [&] {
            pass &= step(SIM_BTN_DEPLOY_CONFIRM).health == 100;
            step();
            const auto before = world.MatchHud(1);
            const auto dead = step(SIM_BTN_DEPLOY_CONFIRM);
            const auto after = world.MatchHud(1);
            pass &= dead.health == 0 && dead.respawn_timer_ticks == 60 && !dead.is_supported &&
                Bits(dead.linear_velocity, {}) && after.tickets[1] + 1 == before.tickets[1] &&
                after.stats[1].deaths == before.stats[1].deaths + 1;
            unsigned events = 0;
            for (const auto& e : world.BallisticEvents()) {
                if (e.fx.fx_type == SIM_FX_PLAYER_KILL && e.fx.shooter_slot == UINT8_MAX &&
                    e.fx.target_slot == 1 && e.fx.hit_zone == 0) ++events;
            }
            pass &= events == 1;
            for (int left = 59; left >= 0; --left) {
                const auto waiting = step();
                pass &= waiting.health == 0 && waiting.respawn_timer_ticks == left && world.ControlledSlot(1) == 1;
            }
        };
        // 让另一名角色站在 A 的第一个落点上，重复申请 A 时必须找到另一个空位。
        redeploy();
        world.SetCharacterState(4, {.position = deployed.position});
        const auto alternate = step(confirm(1));
        pass &= near_ground(alternate, a) && distance_sq(alternate.position, deployed.position) >= 0.7f * 0.7f;

        // B 仍归己方，敌人进入后形成争夺，此时只能回到最初的出生点。
        world.SetCharacterState(0, {.position = {24, 0.1f, -22}});
        redeploy();
        const auto contested = world.MatchHud(1).flags[1];
        pass &= contested.owner == 1 && contested.occupants[0] && contested.occupants[1];
        const auto at_hq = [&](const CharacterState& state) {
            return state.health == 100 && state.position.x == hq.x && state.position.z == hq.z;
        };
        pass &= at_hq(step(confirm(2)));

        // 5 号走开后给对方 200 步占领 B。再让对方离开，单独检查“无人争夺但已失守”。
        world.SetCharacterState(5, {.position = {35, 0.1f, -24}});
        redeploy();
        for (int i = 0; i < 140; ++i) step();
        world.SetCharacterState(0, {.position = {24, 0.1f, -12}});
        step();
        const auto lost = world.MatchHud(1).flags[1];
        pass &= lost.owner == 0 && !lost.occupants[0];
        pass &= at_hq(step(confirm(2)));

        // C 归己方且无人争夺，但附近全是悬空点，同样必须退回大本营。
        redeploy();
        pass &= world.MatchHud(1).flags[2].owner == 1;
        pass &= at_hq(step(confirm(3)));

        // 7 号选项应落在最近的同小队成员旁边。再等一次冷却后按 Q，仍可主动接管他。
        redeploy();
        const auto squad = step(confirm(7));
        pass &= near_ground(squad, world.GetCharacterState(3).position);
        redeploy();
        step(SIM_BTN_SQUAD_SWAP);
        pass &= world.ControlledSlot(1) == 3 && world.GetCharacterState(1).health == 100;
        // 这次操作应作用在接管的 3 号上。按住确认再换人，新接管的角色不能也跟着倒地。
        step(SIM_BTN_DEPLOY_CONFIRM);
        pass &= world.ControlledSlot(1) == 3 && world.GetCharacterState(3).respawn_timer_ticks == 60;
        step(SIM_BTN_DEPLOY_CONFIRM | SIM_BTN_SQUAD_SWAP);
        pass &= world.ControlledSlot(1) != 3 && world.GetCharacterState(world.ControlledSlot(1)).health > 0;
    }
    std::printf("Manual deploy: 180/60 ticks, flag, blocked spot, HQ, squad, alloc=%zu\n", TrackedAllocations());
    return Report("Manual deploy and spawn choice", pass && TrackedAllocations() == 0);
}
// 通过可控制的角色站位改变旗点人数和归属。测试跟踪票数与胜负，并核实比赛结束后统计值保持不变。
inline bool Conquest() {
    SimWorld world({.tactical_gameplay = true});
    SimWorld::PlayerInputs cmds{};
    bool pass = true;
    for (std::size_t i = 0; i < 64; ++i) {
        // 前 32 个槽和后 32 个槽分属两队，每四人一小队。两队起点与旗点距离不同，能在无人操作时形成争夺并推进比分。
        const auto team = std::uint8_t(i / 32);
        const std::size_t group = (i % 32) / 4;
        const float x = float(int(group % 3) - 1) * 12.0f + float(i % 4) * 1.2f - 1.8f;
        const float z = float(group / 3) * 1.5f - 2.0f + (team ? (group == 0 ? 11.0f : 36.0f) : 0.0f);
        world.SetCharacterState(i, {.position = {x, 0.1f, z}});
        pass &= world.ConfigureSlot(i, team, std::uint8_t(i / 4), i % 4 != 0, SIM_WEAPON_ASSAULT);
    }
    std::uint32_t tick = 0;
    unsigned shots = 0, bleed = 0;
    SimMatchHudState hud = world.MatchHud(0);
    {
        const AllocationWindow track;
        for (tick = 1; tick <= 14000; ++tick) {
            world.StepServer(cmds);
            for (const auto& fx : world.BallisticEvents()) shots += fx.fx.fx_type == SIM_FX_MUZZLE_FLASH;
            const auto next = world.MatchHud(0);
            const unsigned spent = unsigned(hud.tickets[0] + hud.tickets[1] - next.tickets[0] - next.tickets[1]);
            unsigned deaths = 0;
            for (std::size_t i = 0; i < 64; ++i) deaths += next.stats[i].deaths - hud.stats[i].deaths;
            // 先从本步总扣票数中减去同期死亡数。若还有剩余，应来自旗点劣势，只允许发生在每秒一次的计分步。
            if (spent > deaths) {
                pass &= tick % 60 == 0;
                bleed += spent - deaths;
            }
            hud = next;
            if (hud.match_over) break;
        }
        unsigned flags = 0;
        for (std::size_t i = 0; i < hud.flag_count; ++i) flags += hud.flags[i].owner == hud.winner_team;
        std::printf("Flags: %u,%u,%u; progress %d,%d,%d\n",hud.flags[0].owner,hud.flags[1].owner,hud.flags[2].owner,hud.flags[0].progress,hud.flags[1].progress,hud.flags[2].progress);
        pass &= hud.match_over && hud.winner_team < 2 && hud.tickets[1 - hud.winner_team] == 0 &&
            hud.flag_count == 3 && flags >= 2 && shots > 0 && bleed > 0;
        // Finished match statistics and tickets must stay locked.
        // 胜负确定后再给服务器整整一秒的输入，比较最终票数、获胜方和统计，防止结算被后续步继续修改。
        for (int i = 0; i < 60; ++i) world.StepServer(cmds);
        const auto finished = world.MatchHud(0);
        pass &= finished.match_over && finished.winner_team == hud.winner_team &&
            finished.tickets[0] == hud.tickets[0] && finished.tickets[1] == hud.tickets[1] &&
            std::memcmp(finished.stats, hud.stats, sizeof(hud.stats)) == 0;
    }
    std::printf("64 slots, %u ticks, %u shots, %u flag-bleed tickets, tickets %u:%u winner %u alloc=%zu\n", tick, shots, bleed,
        hud.tickets[0], hud.tickets[1], hud.winner_team, TrackedAllocations());
    return Report("Conquest", pass && TrackedAllocations() == 0);
}
// 只在开局前读文件。相对这个头文件找成品，既能从仓库根目录运行，也能从 build 目录运行。
inline std::vector<std::byte> ReadCookedAsset(const char* name) {
    const auto root = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
    std::ifstream file(root / "cooked_sim_data" / name, std::ios::binary | std::ios::ate);
    const std::streamoff size = file.tellg();
    if (size <= 0) return {};
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size)) return {};
    return bytes;
}

// 编号 4 的低两位为 0，高三位为 1。只保留低两位会误选回第一件装备。
constexpr std::uint16_t select_lmg = SIM_BTN_SELECT_WEAPON | (1u << SIM_BTN_WEAPON_HIGH_SHIFT);

// 三组独立的站立角色同一步触发命中，避免上一发的后坐力、冷却或剩余生命影响下一项。
inline bool CatalogDamageCheck(std::span<const std::byte> pack) {
    SimWorld world({.tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    constexpr std::array expected{60, 30, 22};
    std::array<int, 3> damage{};
    bool pass = true;
    {
        const AllocationWindow track;
        pass &= world.LoadWeaponPack(pack) && world.WeaponCount() >= 5 &&
            !world.ConfigureSlot(0, 0, 0, false, std::uint8_t(world.WeaponCount()));
        for (unsigned i = 0; i < 3; ++i) {
            const float x = 5.0f * float(i);
            world.SetCharacterState(2*i, {.position = {x, 0.1f, 0}});
            world.SetCharacterState(2*i+1, {.position = {x, 0.1f, 7}});
            pass &= world.ConfigureSlot(2*i, 0, 0, false, i == 0 ? 0 : 4);
        }
        for (int i = 0; i < 20; ++i) world.StepServer(inputs);
        inputs[0].button_mask = select_lmg;
        world.StepServer(inputs);
        pass &= world.MatchHud(0).weapon == 4 && world.MatchHud(0).ammo == 60 &&
            !world.LoadWeaponPack(pack);
        // 编号 31 不在这份目录里，不能切换或改变弹药。
        inputs[0].button_mask = SIM_BTN_SELECT_WEAPON | SIM_BTN_WEAPON_MASK | SIM_BTN_WEAPON_HIGH_MASK;
        world.StepServer(inputs);
        pass &= world.MatchHud(0).weapon == 4 && world.MatchHud(0).ammo == 60;

        // 这三组量化输入分别穿过内置站立姿态的头、躯干和左小腿碰撞体。
        inputs[0] = {.pitch_q16 = 110, .button_mask = SIM_BTN_FIRE_PRIMARY};
        inputs[2] = {.pitch_q16 = std::uint16_t(-684), .button_mask = SIM_BTN_FIRE_PRIMARY};
        inputs[4] = {.yaw_q16 = std::uint16_t(-198), .pitch_q16 = std::uint16_t(-2016),
                     .button_mask = SIM_BTN_FIRE_PRIMARY};
        world.StepServer(inputs);
        for (const auto& e : world.BallisticEvents()) {
            if (e.fx.fx_type != SIM_FX_IMPACT_PLAYER) continue;
            const auto pair = unsigned(e.fx.shooter_slot) / 2;
            if (pair >= damage.size()) return false;
            pass &= e.fx.target_slot == 2*pair+1 && e.fx.hit_zone == pair+1;
            damage[pair] = e.damage;
        }
        for (unsigned i = 0; i < 3; ++i) {
            const auto state = world.GetCharacterState(2*i).tactical;
            pass &= state.weapon == 4 && state.ammo == 59 && state.fire_cooldown == 11 &&
                state.recoil_q16 == 105 && world.GetCharacterState(2*i+1).health == 100 - expected[i];
        }
        inputs = {};
        inputs[0].button_mask = SIM_BTN_RELOAD;
        world.StepServer(inputs);
        inputs[0] = {};
        // 从按下换弹键的这一刻开始倒数。最后一步才应从 59 变回 60。
        for (int left = 195; left >= 0; --left) {
            const auto hud = world.MatchHud(0);
            pass &= hud.reload_ticks == left && hud.ammo == (left ? 59 : 60);
            if (left) world.StepServer(inputs);
        }
    }
    std::printf("LMG damage %d/%d/%d, reload 195 ticks, alloc=%zu\n",
        damage[0], damage[1], damage[2], TrackedAllocations());
    return Report("SWEP damage and reload", pass && damage == expected && TrackedAllocations() == 0);
}

// 两份视图指向不同的内存，所以要比较数组里的有效数据。直接逐字节比较浮点数组能发现哪怕一位的差异。
inline bool SameContentFrame(const SimRenderView& a, const SimRenderView& b,
                             const SimMatchHudState& x, const SimMatchHudState& y) {
    const auto same = [](const auto* p, const auto* q, std::size_t count) {
        return std::memcmp(p, q, count * sizeof(*p)) == 0;
    };
    const auto players = a.active_player_count, shots = a.active_projectile_count, fx = a.fx_event_count;
    if (players != b.active_player_count || shots != b.active_projectile_count || fx != b.fx_event_count ||
        a.local_pred_tick != b.local_pred_tick || a.last_ack_tick != b.last_ack_tick ||
        a.remote_interp_tick != b.remote_interp_tick || !same(&a.remote_interp_alpha, &b.remote_interp_alpha, 1) ||
        a.rollback_count != b.rollback_count || a.last_replayed_ticks != b.last_replayed_ticks ||
        a.last_rollback_changed_buildings != b.last_rollback_changed_buildings ||
        !same(&a.last_position_error_squared, &b.last_position_error_squared, 1) ||
        a.building_count != b.building_count || a.submitted_input_count != b.submitted_input_count ||
        a.destruction_diff_count != b.destruction_diff_count || x.flag_count != y.flag_count) return false;
    // 这两种结构体中有为内存对齐留下的空字节，它们不属于游戏数据，分开比较各字段。
    for (unsigned i = 0; i < a.destruction_diff_count; ++i) {
        const auto& d = a.destruction_diffs[i];
        const auto& e = b.destruction_diffs[i];
        if (d.building_id != e.building_id || d.newly_collapsed_count != e.newly_collapsed_count ||
            d.prev_alive_mask != e.prev_alive_mask || d.new_alive_mask != e.new_alive_mask ||
            d.collapsed_piece_mask != e.collapsed_piece_mask) return false;
    }
    for (unsigned i = 0; i < a.submitted_input_count; ++i) {
        const auto& p = a.submitted_inputs[i];
        const auto& q = b.submitted_inputs[i];
        if (p.client_tick != q.client_tick || p.view_interp_tick != q.view_interp_tick ||
            p.view_interp_alpha_q8 != q.view_interp_alpha_q8 || p.yaw_q16 != q.yaw_q16 ||
            p.pitch_q16 != q.pitch_q16 || p.move_forward_q7 != q.move_forward_q7 ||
            p.move_right_q7 != q.move_right_q7 || p.button_mask != q.button_mask) return false;
    }
    for (unsigned i = 0; i < x.flag_count; ++i) {
        const auto& f = x.flags[i];
        const auto& g = y.flags[i];
        if (!same(f.center, g.center, 3) || !same(f.occupants, g.occupants, 2) ||
            f.owner != g.owner || f.progress != g.progress) return false;
    }
    return same(a.camera_pos, b.camera_pos, 3) && same(a.player_positions, b.player_positions, 3*players) &&
        same(a.player_quaternions, b.player_quaternions, 4*players) &&
        same(a.player_health, b.player_health, players) && same(a.player_slot_ids, b.player_slot_ids, players) &&
        same(a.player_stances, b.player_stances, players) && same(a.player_anim_ids, b.player_anim_ids, players) &&
        same(a.projectile_positions, b.projectile_positions, 3*shots) &&
        same(a.projectile_prev_pos, b.projectile_prev_pos, 3*shots) &&
        same(a.building_alive_masks, b.building_alive_masks, a.building_count) &&
        same(a.fx_events, b.fx_events, fx) && same(a.fx_damage, b.fx_damage, fx) &&
        same(a.fx_rewind_ticks, b.fx_rewind_ticks, fx) && same(x.stats, y.stats, SIM_MAX_PLAYERS) &&
        same(x.tickets, y.tickets, 2) && x.local_slot_id == y.local_slot_id && x.weapon == y.weapon &&
        x.ammo == y.ammo && x.reload_ticks == y.reload_ticks && x.recoil_q16 == y.recoil_q16 &&
        x.stance == y.stance && x.squad_alive == y.squad_alive && x.winner_team == y.winner_team &&
        x.match_over == y.match_over;
}

// 这里仅送入玩家按键和视角。出生坐标、据点与建筑都由靶场地图提供。
inline bool ProvingGroundReplay(SimClientRuntime* first, SimClientRuntime* second, const SimMapInfo& map) {
    bool pass = true, grounded = false, jumped = false, impact = false, collapsed = false, captured = false;
    unsigned identical = 0;
    SimMatchHudState hud{}, replay{};
    {
        const AllocationWindow track;
        for (unsigned tick = 1; tick <= 380; ++tick) {
            const bool passed_before = pass;
            SimInputCmd cmd{.button_mask = SIM_BTN_MANUAL_DEPLOY};
            // 两次用同一视角触碰北楼的 0 号柱。轻机枪应只留下碰撞事件，随后火箭才会让柱子和上层构件消失。
            if (tick == 20 || tick == 26) {
                cmd.yaw_q16 = 5423;
                cmd.button_mask |= SIM_BTN_FIRE_PRIMARY;
                if (tick == 26) cmd.button_mask |= SIM_BTN_SELECT_WEAPON | (SIM_WEAPON_ROCKET << 9);
            }
            // 从出生区跳起、向左绕开矮墙，落地后向前冲到 A 点。
            if (tick == 56) cmd.button_mask |= SIM_BTN_JUMP;
            if (tick >= 56 && tick < 120) cmd.move_right_q7 = -127;
            if (tick >= 120 && tick < 215) {
                cmd.move_forward_q7 = 127;
                cmd.button_mask |= SIM_BTN_SPRINT;
            }
            if (tick == 315) cmd.button_mask |= SIM_BTN_DEPLOY_CONFIRM;
            // 在两次模拟步之间点一下就松手，测试锁存的高三位在两种操作中各自代表什么。
            const bool click = tick == 18 || tick == 378;
            const auto choice = std::uint16_t(tick == 18 ? select_lmg :
                SIM_BTN_SELECT_WEAPON | (SIM_WEAPON_SMG << 9) | SIM_BTN_DEPLOY_CONFIRM |
                (1u << SIM_BTN_SPAWN_POINT_SHIFT));
            if (click) {
                const SimInputCmd pulse{.button_mask = std::uint16_t(cmd.button_mask | choice)};
                for (auto* client : {first, second})
                    pass &= sim_client_tick_and_interpolate(client, dt/2, &pulse)->submitted_input_count == 0;
            }
            const auto* a = sim_client_tick_and_interpolate(first, click ? dt/2 : dt, &cmd);
            const auto* b = sim_client_tick_and_interpolate(second, click ? dt/2 : dt, &cmd);
            if (!sim_client_get_match_hud(first, &hud) || !sim_client_get_match_hud(second, &replay) ||
                hud.flag_count != map.flag_count || a->building_count != 2) return false;
            identical += SameContentFrame(*a, *b, hud, replay);
            for (const auto* frame : {a, b}) {
                pass &= frame->submitted_input_count == 1 && frame->last_ack_tick == tick &&
                    frame->submitted_inputs[0].button_mask == (cmd.button_mask | (click ? choice : 0));
            }
            if (tick == 18) {
                grounded = a->active_player_count == 16 && std::abs(a->camera_pos[1]) < 0.08f;
                pass &= hud.weapon == 4 && hud.ammo == 60;
                for (unsigned i = 0; i < map.flag_count; ++i)
                    pass &= std::memcmp(hud.flags[i].center, map.flag_centers[i], sizeof(hud.flags[i].center)) == 0;
            }
            if (tick == 20) pass &= hud.weapon == 4 && hud.ammo == 59;
            if (tick == 26) pass &= hud.weapon == SIM_WEAPON_ROCKET && hud.ammo == 3;
            if (tick < 26) {
                pass &= a->destruction_diff_count == 0 && a->building_alive_masks[0] == UINT64_C(0xfffff);
                for (unsigned i = 0; i < a->fx_event_count; ++i)
                    impact |= a->fx_events[i].shooter_slot == 0 && a->fx_events[i].fx_type == SIM_FX_IMPACT_WORLD;
            }
            for (unsigned i = 0; i < a->destruction_diff_count; ++i) {
                const auto& diff = a->destruction_diffs[i];
                // 位 0、4、8、12、16 依次是立柱、梁、楼板和两块护墙。
                collapsed |= diff.building_id == 0 && diff.collapsed_piece_mask == UINT64_C(0x11111) &&
                    diff.newly_collapsed_count == 5 && hud.stats[0].buildings_broken == 1;
            }
            if (tick == 80) jumped = a->camera_pos[1] > 0.8f;
            if (tick == 120) grounded &= std::abs(a->camera_pos[1]) < 0.08f;
            if (tick == 314) captured = hud.flags[0].owner == 0 && hud.flags[0].progress == 100;
            if (tick == 315) {
                SimLocalUiExtras ui{};
                pass &= sim_client_get_ui_extras(first, &ui) && ui.respawn_ticks == 60;
            }
            if (tick == 380) {
                // 若把据点编号当成武器高位，会选成不存在的编号 6。若丢掉了据点编号，又会回到大本营。
                const float dx = a->camera_pos[0] - map.flag_centers[0][0];
                const float dz = a->camera_pos[2] - map.flag_centers[0][2];
                pass &= hud.weapon == SIM_WEAPON_SMG && hud.ammo == 32 && dx*dx + dz*dz <= 16.0f;
            }
            // 输出第一次出现偏差时的现场，长回放也能直接定位到具体一步。
            if (passed_before && !pass)
                std::printf("First replay mismatch at %u: slot %u weapon %u ammo %u alive %u mask %llx pos %.3f %.3f %.3f\n",
                            tick, hud.local_slot_id, hud.weapon, hud.ammo, a->active_player_count,
                            (unsigned long long)a->building_alive_masks[0], a->camera_pos[0], a->camera_pos[1], a->camera_pos[2]);
        }
    }
    std::printf("Proving ground: ground=%d jump=%d impact=%d collapse=%d capture=%d replay=%u/380 alloc=%zu\n",
        grounded, jumped, impact, collapsed, captured, identical, TrackedAllocations());
    return Report("SMAP v2 local match", pass && grounded && jumped && impact && collapsed &&
        captured && identical == 380 && TrackedAllocations() == 0);
}

// 两张成品地图都给足了 16 个精确点，且旗点半径相同。再造一张只有出生区的小图，
// 把两个旗点放在距离原点 4 米处，分别给 3 米、5 米半径，原点应该只能占到第二个点。
inline bool ZoneAndRulesCheck(std::span<const std::byte> animation) {
    std::array<std::byte, 20 + 4 + 3 + 2*18 + 2*25> map{};
    std::memcpy(map.data(), "SMAP", 4);
    map[4] = std::byte{2};
    std::size_t at = 20; // 文件头和两个为零的几何计数
    const auto put = [&](unsigned n) { map[at++] = std::byte(n); };
    const auto real = [&](float value) {
        const auto bits = std::bit_cast<std::uint32_t>(value);
        for (int i = 0; i < 4; ++i) put(bits >> (8*i));
    };
    put(1); put('t'); put(1); put('m');
    put(2);
    for (unsigned i = 0; i < 2; ++i) {
        put(1); put('A' + i);
        real(i ? 4 : -4); real(0); real(0); real(i ? 5 : 3);
    }
    put(2);
    for (unsigned team = 0; team < 2; ++team) {
        put(team);
        real(0); real(0); real(team ? 20 : -20);
        // 一队的区域横放，另一队竖放，两个方向都应该容得下八人。
        real(team ? 2 : 4); real(1); real(team ? 4 : 2);
    }
    put(0);
    StampMapCrc(map);

    SimWorld world({.tactical_gameplay = true}, map);
    using Runtime = std::unique_ptr<SimClientRuntime, decltype(&sim_client_destroy)>;
    Runtime client(sim_client_create_with_map(0, SIM_COORD_RH_YUP_METERS, map.data(), map.size()), sim_client_destroy);
    if (!client || !sim_client_start_local_match(client.get(), map.data(), map.size(),
                                                 animation.data(), animation.size()))
        return Report("Start zone-only map", false);
    bool pass = true;
    {
        const AllocationWindow track;
        const auto* view = sim_client_tick_and_interpolate(client.get(), 0, nullptr);
        pass &= view->active_player_count == 16;
        for (unsigned i = 0; i < view->active_player_count; ++i) {
            const unsigned slot = view->player_slot_ids[i];
            const float* pos = view->player_positions + 3*i;
            const auto cell = slot / 2;
            if (slot % 2 == 0)
                pass &= pos[0] == 2.0f * float(cell % 4) - 3.0f && pos[2] == (cell < 4 ? -21 : -19);
            else
                pass &= pos[0] == (cell % 2 ? 1 : -1) && pos[2] == 17.0f + 2.0f * float(cell / 2);
        }
        // 先拒绝无效间隔，再设短计时，核对占领、扣票、友军伤害和两类重生。
        pass &= !world.ConfigureRuleset({.bleed_interval_ticks = 0}) &&
            world.ConfigureRuleset({.starting_tickets = 10, .bleed_interval_ticks = 7, .respawn_ticks = 4,
                                    .redeploy_ticks = 3, .friendly_fire = true}) &&
            world.ConfigureSlot(0, 0, 0, false, SIM_WEAPON_SNIPER) &&
            world.ConfigureSlot(1, 0, 1, false, SIM_WEAPON_ASSAULT);
        world.SetCharacterState(1, {.position = {0, 0.1f, 7}});
        SimWorld::PlayerInputs inputs{};
        for (int i = 0; i < 104; ++i) world.StepServer(inputs);
        const auto before = world.MatchHud(0);
        pass &= before.flag_count == 2 && before.flags[0].progress == 0 && before.flags[1].owner == 0 &&
            before.stats[0].captures == 1 && before.tickets[1] == 10 && !world.ConfigureRuleset({});
        inputs[0] = {.pitch_q16 = 110, .button_mask = SIM_BTN_FIRE_PRIMARY};
        world.StepServer(inputs);
        pass &= world.MatchHud(0).tickets[1] == 9 && world.GetCharacterState(1).respawn_timer_ticks == 4;
        // 开启友伤后击倒队友也不能增加自己的击杀或爆头统计。
        pass &= world.MatchHud(0).stats[0].kills == 0 && world.MatchHud(0).stats[0].headshots == 0;
        inputs[0] = {.button_mask = SIM_BTN_MANUAL_DEPLOY | SIM_BTN_DEPLOY_CONFIRM};
        world.StepServer(inputs);
        pass &= world.GetCharacterState(0).respawn_timer_ticks == 3;
        inputs[0] = {};
        for (int i = 0; i < 3; ++i) world.StepServer(inputs);
        pass &= world.GetCharacterState(0).health == 100 && world.GetCharacterState(1).health == 100;
        world.ResetArena();
        pass &= world.MatchHud(0).tickets[0] == 10 && world.MatchHud(0).tickets[1] == 10;
    }
    return Report("Spawn grid, flag radii and match rules", pass && TrackedAllocations() == 0);
}

inline bool DataDrivenContentCheck() {
    const auto pack = ReadCookedAsset("weapons.simwep");
    const auto range = ReadCookedAsset("maps/proving_ground.simmap");
    const auto harbor = ReadCookedAsset("maps/rotterdam_greybox.simmap");
    const auto anim = ReadCookedAsset("bf_tactical.simanim");
    if (pack.empty() || range.empty() || harbor.empty() || anim.empty()) return Report("Read cooked assets", false);
    const bool damage = CatalogDamageCheck(pack);
    const bool rules = ZoneAndRulesCheck(anim);
    using Runtime = std::unique_ptr<SimClientRuntime, decltype(&sim_client_destroy)>;
    Runtime a(sim_client_create_with_map(0, SIM_COORD_RH_YUP_METERS, range.data(), range.size()), sim_client_destroy);
    Runtime b(sim_client_create_with_map(0, SIM_COORD_RH_YUP_METERS, range.data(), range.size()), sim_client_destroy);
    Runtime other(sim_client_create_with_map(0, SIM_COORD_LH_ZUP_CENTIMETERS, harbor.data(), harbor.size()),
                  sim_client_destroy);
    if (!a || !b || !other) return Report("Create SMAP v2 clients", false);
    // 第一局先装目录再开局，第二局在开局后、第 1 步之前才装目录，验证两种次序都有效。
    const auto start = [&](SimClientRuntime* client) {
        return sim_client_start_local_match(client, range.data(), range.size(), anim.data(), anim.size());
    };
    if (!start(b.get())) return Report("Start local match", false);
    SimMapInfo map{}, rotterdam{};
    SimWeaponInfo info{};
    bool pass = true;
    {
        const AllocationWindow track;
        for (auto* client : {a.get(), b.get()}) {
            pass &= sim_client_get_weapon_count(client) == 4 &&
                sim_client_load_weapons(client, pack.data(), pack.size());
            const auto loaded_count = sim_client_get_weapon_count(client);
            pass &= loaded_count >= 5 && sim_client_get_weapons_crc64(client) != 0 &&
                !sim_client_get_weapon_info(client, std::uint8_t(loaded_count), &info) &&
                sim_client_get_weapon_info(client, 4, &info) &&
                info.id == 4 && std::strcmp(info.slug, "lmg_support") == 0 && info.ammo == 60 &&
                info.muzzle_speed_mps == 720.0f && info.flags == SIM_WEAPON_FLAG_AUTOMATIC;
            if (loaded_count >= 7) {
                SimWeaponInfo dmr{}, carbine{};
                pass &= sim_client_get_weapon_info(client, 5, &dmr) &&
                    std::strcmp(dmr.slug, "dmr_marksman") == 0 && dmr.ammo == 15 &&
                    sim_client_get_weapon_info(client, 6, &carbine) &&
                    std::strcmp(carbine.slug, "carbine_cqb") == 0 && carbine.ammo == 28;
            }
        }
        pass &= sim_client_get_map_info(a.get(), &map) && map.format_version == 2 && map.flag_count == 3 &&
            map.building_count == 2 && map.spawn_zone_count == 2 && map.local_spawn_count == 16 &&
            map.crc64 == sim_client_get_map_crc64(a.get()) && std::strcmp(map.theme_id, "training_range") == 0 &&
            std::strcmp(map.default_mode, "conquest_standard") == 0 && map.flag_radii[0] == 6.0f;
        // 即使渲染端用厘米，地图查询也要和战术界面一样返回模拟米制坐标。
        pass &= sim_client_get_map_info(other.get(), &rotterdam) && rotterdam.format_version == 2 &&
            std::strcmp(rotterdam.theme_id, "rotterdam_harbor") == 0 && rotterdam.flag_count == 3 &&
            rotterdam.building_count == 4 && rotterdam.flag_centers[0][0] == -11.5f;
        // 一帧补两步时，选装备只发一次。第二步不能丢了高位却留下选枪键，否则会误选第 0 项。
        const SimInputCmd click{.button_mask = select_lmg};
        const auto* view = sim_client_tick_and_interpolate(b.get(), 2*dt, &click);
        SimMatchHudState hud{};
        pass &= view->submitted_input_count == 2 && view->submitted_inputs[0].button_mask == select_lmg &&
            view->submitted_inputs[1].button_mask == 0 && view->last_ack_tick == 2 &&
            sim_client_get_match_hud(b.get(), &hud) && hud.weapon == 4 && hud.ammo == 60 &&
            !sim_client_load_weapons(b.get(), pack.data(), pack.size());
    }
    if (!Report("SWEP and SMAP v2 C99 queries", pass && TrackedAllocations() == 0)) return false;
    // 创建世界时 Jolt 会预留内存。把开局与重开留在计数窗口之外，两局的所有步进和查询都在窗口内。
    if (!start(a.get())) return Report("Start local match", false);
    if (!sim_client_reset_local_match(b.get())) return Report("Restart local match", false);
    return ProvingGroundReplay(a.get(), b.get(), map) && damage && rules;
}

#include "tactical_impact_bot_check.hpp"
#include "tactical_damage_check.hpp"
#include "tactical_loadout_check.hpp"

// 三名角色分别测自动、栓动和爆炸装备。第一名还要在回档前后重复同一串切换操作。
inline bool MagazineAndTriggerCheck() {
    SimWorld server({.tactical_gameplay = true}), client({.tactical_gameplay = true});
    sim::ClientPredictor prediction(client);
    SimWorld restored({.tactical_gameplay = true});
    sim::ClientPredictor resumed(restored);
    SimWorld::LocalPhysicsState physics{};
    SimWorld::PlayerInputs inputs{};
    bool pass = true;
    {
        const AllocationWindow track;
        server.SetCharacterState(2, {.position = {5, 0.1f, 0}});
        server.SetCharacterState(4, {.position = {10, 0.1f, 0}});
        pass &= server.ConfigureSlot(2, 0, 0, false, SIM_WEAPON_SNIPER) &&
                server.ConfigureSlot(4, 0, 0, false, SIM_WEAPON_ROCKET);
        CharacterState first{};
        for (std::uint64_t tick = 1; tick <= 128; ++tick) {
            auto& cmd = inputs[0];
            cmd = {.client_tick = tick};
            if (tick <= 7 || tick == 13) cmd.button_mask = SIM_BTN_FIRE_PRIMARY;
            if (tick == 2 || tick == 9 || tick == 16)
                cmd.button_mask |= SIM_BTN_SELECT_WEAPON | (SIM_WEAPON_SMG << 9);
            if (tick == 3 || tick == 15) cmd.button_mask |= SIM_BTN_SELECT_WEAPON;
            if (tick == 8) cmd.button_mask = SIM_BTN_RELOAD;
            // 长按跨过两种冷却，到第 90 步才松开一次。
            inputs[2].button_mask = inputs[4].button_mask = tick == 90 ? 0 : SIM_BTN_FIRE_PRIMARY;
            server.StepServer(inputs);
            pass &= prediction.Predict(cmd);
            const auto actual = server.GetCharacterState();
            const auto& t = actual.tactical;
            const auto& p = prediction.GetState().tactical;
            pass &= t.weapon == p.weapon && t.ammo == p.ammo && t.fire_cooldown == p.fire_cooldown &&
                    t.recoil_q16 == p.recoil_q16 && t.raise_ticks == p.raise_ticks;
            if (tick == 1) first = actual;
            if (tick == 2) pass &= t.weapon == SIM_WEAPON_SMG && t.ammo == 32 && t.fire_cooldown == 10;
            if (tick == 3) pass &= t.weapon == 0 && t.ammo == 29 && t.fire_cooldown == 8 &&
                                  t.raise_ticks && t.recoil_q16;
            if (tick == 7) pass &= t.ammo == 28 && t.fire_cooldown == 12;
            if (tick == 8) pass &= t.reload_ticks == 120;
            if (tick == 15) pass &= t.ammo == 28 && !t.reload_ticks;
            if (tick >= 16) pass &= t.weapon == SIM_WEAPON_SMG && t.ammo == 31;
            pass &= server.MatchHud(2).ammo == (tick <= 90 ? 4 : 3) &&
                    server.MatchHud(4).ammo == (tick <= 90 ? 3 : 2);
        }
        // 让最早一格发生真实的位置纠正。重算后弹匣应与首次预测相同，不能多扣或多补。
        first.position.x += 0.25f;
        const auto replay = prediction.Reconcile(first);
        pass &= replay.rolled_back && replay.replayed_ticks == 127 && prediction.GetState().tactical.ammo == 31;
        auto latest = server.GetCharacterState();
        latest.position.x += 0.25f;
        latest.tactical.slide_dir[0] = latest.tactical.vault_start[1] = latest.tactical.vault_end[2] = -0.0f;
        const auto ack = prediction.Reconcile(latest);
        pass &= ack.accepted && !ack.rolled_back;
        // 重新载入后切回第一件装备，检查收起的弹匣也随预测历史恢复。
        client.SaveLocalPhysics(0, physics);
        pass &= restored.IsValidLocalPhysics(0, physics);
        if (pass) {
            resumed.RestoreCheckpoint(prediction.GetCheckpoint());
            restored.RestoreLocalPhysics(0, physics);
            pass &= resumed.Predict({.client_tick = 129, .button_mask = SIM_BTN_SELECT_WEAPON}) &&
                    resumed.GetState().tactical.ammo == 28;
        }
    }
    return Report("Magazine history, trigger edges and signed zero", pass && TrackedAllocations() == 0);
}

// 从矮墙前的蹲姿起跳。先让客户端给提示，再验证从第一步撑墙到最后一步落脚都不能开火或发起换弹。
inline bool VaultActionCheck() {
    const auto map = VaultMap();
    SimWorld world({.tactical_gameplay = true}, map);
    using Runtime = std::unique_ptr<SimClientRuntime, decltype(&sim_client_destroy)>;
    Runtime client(sim_client_create_with_map(0, SIM_COORD_RH_YUP_METERS, map.data(), map.size()), sim_client_destroy);
    SimWorld::PlayerInputs input{};
    bool pass = true;
    {
        const AllocationWindow track;
        world.SetCharacterState({.position = {0, 0.02f, 8.3f}, .crouched = true,
                                 .tactical = {.stance = SIM_STANCE_CROUCH, .ammo = 10}});
        // 先让角色落稳，确保两边都已建立脚与地面的接触。
        input[0].button_mask = SIM_BTN_CROUCH;
        for (int i = 0; i < 20; ++i) world.StepServer(input);
        SimTacticalSnapshot snapshot{};
        world.WriteTacticalSnapshot(snapshot, 20, 0);
        SimLocalUiExtras ui{};
        pass &= sim_client_ingest_tactical_snapshot(client.get(), &snapshot) &&
                sim_client_get_ui_extras(client.get(), &ui) && ui.can_vault_hint;
        if (!pass) std::printf("Vault hint=%d supported=%d\n", ui.can_vault_hint, world.GetCharacterState().is_supported);
        for (int step = 0; step < 18; ++step) {
            input[0].move_forward_q7 = 127;
            input[0].button_mask = SIM_BTN_FIRE_PRIMARY | (step == 0 ? SIM_BTN_JUMP : SIM_BTN_RELOAD);
            world.StepServer(input);
            const auto t = world.GetCharacterState().tactical;
            if (t.stance != SIM_STANCE_VAULT && pass) std::printf("Vault stopped at step %d\n", step);
            pass &= t.stance == SIM_STANCE_VAULT && t.vault_ticks == 17 - step &&
                    t.raise_ticks == world.WeaponAt(0).raise_ticks && !t.reload_ticks &&
                    t.ammo == 10 && world.BallisticEvents().empty();
        }
        input[0] = {.button_mask = SIM_BTN_FIRE_PRIMARY};
        for (unsigned i = 0; i < world.WeaponAt(0).raise_ticks; ++i) world.StepServer(input);
        pass &= world.MatchHud(0).ammo == 9;
        if (!pass) std::printf("Vault end ammo %u, reload %u\n", world.MatchHud(0).ammo, world.MatchHud(0).reload_ticks);
    }
    return Report("Crouch hint and vault actions", pass && TrackedAllocations() == 0);
}

// 在第 21 步实际受伤，避免把从开局计时误当成从受伤计时。对账时只同步生命值，无需重演移动。
inline bool RegenerationCheck() {
    SimWorld world({.tactical_gameplay = true}), local({.tactical_gameplay = true});
    world.SetCharacterState(1, {.position = {0, 0.1f, 7}});
    local.SetCharacterState(0, {.active = false});
    local.SetCharacterState(1, world.GetCharacterState(1));
    sim::ClientPredictor prediction(local, 1);
    SimWorld::PlayerInputs inputs{};
    bool pass = true;
    {
        const AllocationWindow track;
        for (unsigned tick = 1; tick <= 530; ++tick) {
            inputs[0].button_mask = tick == 21 ? SIM_BTN_FIRE_PRIMARY | SIM_BTN_CROUCH : 0;
            inputs[1].client_tick = tick;
            world.StepServer(inputs);
            pass &= prediction.Predict(inputs[1]);
            const auto state = world.GetCharacterState(1);
            const auto result = prediction.Reconcile(state);
            const auto recovered = tick < 321 ? 0u : 1u + (tick - 321) / 6;
            const auto expected = tick < 21 ? 100u : std::min(100u, 66u + recovered);
            pass &= state.health == expected && result.accepted && !result.rolled_back &&
                    prediction.GetState().health == expected;
        }
    }
    return Report("Regeneration after 300 ticks", pass && TrackedAllocations() == 0);
}

// 领队断线时，先看控制权是否归还，再看机器人能否真的继续向前走。
inline bool DisconnectAndResetCheck() {
    SimWorld world({.tactical_gameplay = true});
    SimWorld::PlayerInputs inputs{};
    bool pass = true;
    {
        const AllocationWindow track;
        constexpr std::array centers{sim::Vec3{0, 0, 10}};
        pass &= world.ConfigureFlags(centers) && world.ConfigureRuleset({.capture_radius_m = 11, .squad_size = 2}) &&
                !world.ConfigureTickets(0) && world.ConfigureTickets(2000) && !world.ConfigureTickets(2001) &&
                world.ConfigureSlot(0, 0, 0, false, 0) && world.ConfigureSlot(2, 0, 0, true, 0);
        world.SetCharacterState(2, {.position = {0, 0.1f, 2}});
        inputs[0].button_mask = SIM_BTN_SQUAD_SWAP;
        world.StepServer(inputs);
        pass &= world.ControlledSlot(0) == 2 && world.MatchHud(0).tickets[0] == 2000 &&
                world.MatchHud(0).flags[0].occupants[0] == 2;
        world.SetCharacterState(0, {.active = false});
        world.StepServer(inputs);
        pass &= world.ControlledSlot(0) == 0 && world.GetCharacterState(2).linear_velocity.z > 0;
        world.SetCharacterState(0, {.position = {0, 0.1f, 0}});
        world.StepServer(inputs);
        pass &= world.ControlledSlot(0) == 2;
        inputs[0].button_mask = SIM_BTN_MANUAL_DEPLOY | SIM_BTN_DEPLOY_CONFIRM;
        world.StepServer(inputs);
        const auto dead = world.GetCharacterState(2);
        pass &= !dead.health && dead.respawn_timer_ticks;
        world.ResetArena(2);
        const auto retained = world.GetCharacterState(2);
        pass &= world.ControlledSlot(0) == 0 && retained.health == 100 && !retained.respawn_timer_ticks &&
                Bits(retained.position, dead.position) && world.MatchHud(0).tickets[0] == 2000;
    }
    return Report("Disconnect, reset, ticket cap and capture radius", pass && TrackedAllocations() == 0);
}

// 每组检查都有自己的初始世界。单项失败也继续检查其余规则。
inline int Verify() {
    const bool movement = Movement();
    const bool weapon = WeaponAndSwap();
    const bool deploy = ManualDeployAndSpawnChoice();
    const bool conquest = Conquest();
    const bool content = DataDrivenContentCheck();
    const bool interactions = ImpactAndBotChecks();
    const bool damage = TacticalDamageCheck();
    const bool magazines = MagazineAndTriggerCheck();
    const bool vault = VaultActionCheck();
    const bool healing = RegenerationCheck();
    const bool disconnect = DisconnectAndResetCheck();
    // 新增的道具和技能各自开一局，逐项打印结果，避免前一项失败后漏跑其他场景。
    const bool perks = LoadoutPerksCheck();
    const bool full_replay = FullPredictionRingCheck();
    const bool armor = ArmorCheck();
    const bool medkit = MedkitCheck();
    const bool crate = AmmoCrateCheck();
    const bool frag = FragGrenadeCheck();
    const bool smoke = SmokeGrenadeCheck();
    return movement && weapon && deploy && conquest && content && interactions && damage &&
           magazines && vault && healing && disconnect && perks && armor && medkit && crate &&
           frag && smoke && full_replay ? 0 : 1;
}
} // namespace tactical_check
