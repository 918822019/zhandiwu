#include "allocation_window.hpp"
#include "prediction_sandbox.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace {

// 输出本项槽位或插值检查的名称和成败，同时保留布尔结果给整组测试汇总。
bool Report(const char* label, bool passed) {
    std::printf("%s: %s\n", label, passed ? "PASS" : "FAIL");
    return passed;
}

// 在含 63 个远端机器人的沙盘里，让服务端在已知帧单独推一下本地角色。正常预测应只在这个差异到达时回滚一次。
// 把远端槽位填满，再只向本地玩家注入一次权威偏移。连同计数窗口检查满员时的重演耗时和临时内存申请。
bool CheckFullSandbox() {
    constexpr std::uint64_t kPushTick = 740;
    PredictionSandbox sandbox({}, sim::kMaxPlayers - 1);
    sandbox.SetJitter(true);
    bool passed = true;
    double rollback_us = 0.0;
    std::size_t rollbacks = 0;
    std::array<bool, sim::kMaxPlayers> saw_crouch{};
    std::array<bool, sim::kMaxPlayers> saw_jump{};
    std::array<sim::Vec3, sim::kMaxPlayers> previous_position{};
    {
        const AllocationWindow track;
        for (std::uint64_t tick = 1; tick <= 1000 + PredictionSandbox::kOneWayTicks; ++tick) {
            if (tick == kPushTick) {
                sandbox.QueueServerPush();
            }
            const auto view = sandbox.RemoteView();
            const auto ack = sandbox.Step({
                .client_tick = tick,
                .view_interp_tick = view.view_interp_tick,
                .button_mask = std::uint16_t(tick % 90 < 30 ? SIM_BTN_CROUCH : 0),
                .view_interp_alpha_q8 = view.view_interp_alpha_q8
            });
            // 服务端单独把玩家推开 0.5 米，预期误差平方是 0.25 平方米。确认号来回落后 12 步，因此本机应只为这次变化回滚并重算 12 条输入。
            if (ack.result.rolled_back) {
                ++rollbacks;
                rollback_us = ack.rollback_us;
                passed &= tick == kPushTick + 6 && ack.result.replayed_ticks == 12 &&
                          ack.result.position_error_squared == 0.25f;
            } else if (tick > 12) {
                passed &= ack.result.accepted && ack.result.position_error_squared == 0.0f;
            }
            sandbox.AdvanceRemotes(sim::SimWorld::kFixedDeltaTime);
            const auto rendered = sandbox.RemoteView();
            // 跳过插值器起播阶段。之后逐名检查远端角色是否活跃，并用相邻两次取样的位移发现单帧跳跃式的位置变化。
            if (tick > 40) {
                for (std::size_t slot = 1; slot < sim::kMaxPlayers; ++slot) {
                    const auto bot = rendered.Sample(slot);
                    passed &= bot.active && bot.health == 100;
                    if (tick > 41) {
                        const auto previous = previous_position[slot];
                        const float dx = bot.position.x - previous.x;
                        const float dy = bot.position.y - previous.y;
                        const float dz = bot.position.z - previous.z;
                        passed &= dx * dx + dy * dy + dz * dz < 0.20f * 0.20f;
                    }
                    previous_position[slot] = bot.position;
                    saw_crouch[slot] |= bot.crouched;
                    saw_jump[slot] |= bot.position.y > 0.5f;
                }
            }
        }
    }
    for (std::size_t slot = 1; slot < sim::kMaxPlayers; ++slot) {
        passed &= saw_crouch[slot] && saw_jump[slot];
    }
    passed &= sandbox.ServerState().tick == 1000;
    std::printf("64 players, 1000 server ticks, tracked allocations %zu, 12-tick rollback %.2f us\n",
                TrackedAllocations(), rollback_us);
    return Report("Full sandbox", passed && TrackedAllocations() == 0 && rollbacks == 1 && rollback_us < 50.0);
}

// 第 31 槽先预测到 84 步，再收到对第 72 步的修正。测试要求只重演本机的 12 步，其余 63 个已激活角色保持原状。
bool CheckPackedLocalReplay() {
    constexpr std::size_t local_slot = 31;
    sim::SimWorld world;
    std::array<sim::CharacterState, sim::kMaxPlayers> before{};
    for (std::size_t slot = 0; slot < sim::kMaxPlayers; ++slot) {
        world.SetCharacterState(slot, {.position = {float(slot % 8) * 4, 0.1f, float(slot / 8) * 9}});
        before[slot] = world.GetCharacterState(slot);
    }
    sim::ClientPredictor predictor(world, local_slot);
    bool passed = true;
    double elapsed_us = 0.0;
    {
        const AllocationWindow track;
        for (std::uint64_t tick = 1; tick <= 72; ++tick) {
            passed &= predictor.Predict({.client_tick = tick, .move_forward_q7 = 127});
        }
        // 保存第 72 步作为稍后送回的服务器答案。随后本机多走 12 步，再将这份旧答案侧移半米，模拟服务器纠正。
        auto authoritative = predictor.GetState();
        for (std::uint64_t tick = 73; tick <= 84; ++tick) {
            passed &= predictor.Predict({.client_tick = tick, .move_forward_q7 = 127});
        }
        authoritative.position.x += 0.5f;
        const auto start = std::chrono::steady_clock::now();
        const auto result = predictor.Reconcile(authoritative);
        elapsed_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
        passed &= result.rolled_back && result.replayed_ticks == 12 && result.position_error_squared == 0.25f &&
                  predictor.GetState().tick == 84 && predictor.GetState().position.x == authoritative.position.x;
    }
    for (std::size_t slot = 0; slot < sim::kMaxPlayers; ++slot) {
        if (slot == local_slot) {
            continue;
        }
        const auto state = world.GetCharacterState(slot);
        // 固定槽表里每个角色都在场。比较其他人的帧号、朝向和位置；如果重演时误推了全局一步，它们也会跟着变。
        const auto& original = before[slot];
        passed &= state.active && state.tick == original.tick && state.yaw_q16 == original.yaw_q16 &&
                  state.crouched == original.crouched &&
                  state.position.x == original.position.x && state.position.y == original.position.y &&
                  state.position.z == original.position.z;
    }
    std::printf("64 active client slots, local slot %zu, replay %.2f us, tracked allocations %zu\n",
                local_slot, elapsed_us, TrackedAllocations());
    return Report("Local replay isolation", passed && TrackedAllocations() == 0 && elapsed_us < 50.0);
}

// 生成匀速直线和持续旋转的角色，故意让快照一阵快一阵慢。每个物理步取 4 次画面，检查匀速程度和朝向跨零时的误差。
bool CheckInterpolation() {
    constexpr float dt = sim::SimWorld::kFixedDeltaTime * 0.25f;
    RemoteSnapshotLink link;
    link.SetJitter(true);
    sim::RemoteInterpolator interpolator;
    float max_first_diff_jump = 0.0f;
    float max_yaw_error = 0.0f;
    float last_x = 0.0f;
    float last_delta = 0.0f;
    std::uint64_t last_received = 0;
    bool saw_burst = false;
    bool saw_gap = false;
    bool saw_wrap = false;
    bool passed = true;
    std::uint16_t last_yaw = 0;
    for (std::uint64_t clock = 1; clock <= 1000; ++clock) {
        sim::WorldSnapshot snapshot{.server_tick = clock};
        snapshot.players[1] = {
            .position = {float(clock) * 0.08f, 0.0f, 0.0f},
            .yaw_q16 = std::uint16_t(65024u + 511u * clock),
            .active = true
        };
        link.Send(clock, snapshot);
        link.Deliver(clock, interpolator);
        // 关闭插值取到最后到达的新帧号，用它判断网络是否真的有间隙和集中到包。随后打开插值，再检查这种抖动是否仍然出现在画面里。
        const auto received = interpolator.GetView(false).view_interp_tick;
        if (clock > 60) {
            saw_burst |= received > last_received + 1;
            saw_gap |= received == last_received;
        }
        last_received = received;
        for (int subframe = 0; subframe < 4; ++subframe) {
            interpolator.Advance(dt);
            const auto view = interpolator.GetView();
            // 模拟角色每个物理步走 0.08 米，等分成 4 次渲染时，理想每次约 0.02 米。delta 检查是否持续向前，delta 与上一帧之差检查画面速度是否突变。
            const auto state = view.Sample(1);
            const float delta = state.position.x - last_x;
            if (clock > 60) {
                passed &= state.active && delta > 0.0f && delta < 0.025f &&
                          state.position.x <= interpolator.GetView(false).Sample(1).position.x;
                max_first_diff_jump = std::max(max_first_diff_jump, std::abs(delta - last_delta));
                // 位置与朝向在本例都随时间匀速变化，因此能由当前显示的 X 反推出应有朝向。用一圈的余数比较，避免零度两侧的小差被当成整圈。
                const float expected = std::fmod(65024.0f + (state.position.x / 0.08f) * 511.0f, 65536.0f);
                const float error = std::abs(std::remainder(float(state.yaw_q16) - expected, 65536.0f));
                max_yaw_error = std::max(max_yaw_error, error * (360.0f / 65536.0f));
                saw_wrap |= last_yaw > 65000 && state.yaw_q16 < 500;
            }
            last_x = state.position.x;
            last_delta = delta;
            last_yaw = state.yaw_q16;
        }
    }
    std::printf("Jitter +/-2 ticks, 240 Hz samples, max first-difference change %.6f m, yaw error %.6f deg\n",
                max_first_diff_jump, max_yaw_error);
    return Report("Jitter and wrapped yaw", passed && saw_burst && saw_gap && saw_wrap &&
                  max_first_diff_jump < 0.006f && max_yaw_error < 2.0f);
}

// 普通移动应平滑，但超过阈值的瞬移应直接跳到新位置；过期快照也不能覆盖刚好用了相同环形槽位的新快照。
bool CheckInterpolationEdges() {
    sim::RemoteInterpolator interpolator;
    for (std::uint64_t tick = 1; tick <= 35; ++tick) {
        sim::WorldSnapshot snapshot{.server_tick = tick};
        snapshot.players[1] = {
            .position = {tick < 33 ? 0.0f : 3.0f, 0.0f, 0.0f},
            .yaw_q16 = std::uint16_t(tick < 33 ? 65535 : 0), .active = true
        };
        snapshot.players[2] = {.yaw_q16 = snapshot.players[1].yaw_q16, .active = true};
        snapshot.players[3] = {.yaw_q16 = std::uint16_t(tick < 33 ? 0 : 65535), .active = true};
        interpolator.PushSnapshot(snapshot);
        interpolator.Advance(sim::SimWorld::kFixedDeltaTime);
    }
    const auto at_a = interpolator.GetView();
    bool passed = at_a.view_interp_tick == 32 && at_a.view_interp_alpha_q8 == 0 &&
                  at_a.Sample(1).position.x == 0.0f;
    interpolator.Advance(sim::SimWorld::kFixedDeltaTime * 0.5f);
    // 播放时刻从整数步 32 再走半步。角色 1 一步位移 3 米，应直接采用新位置；另外两名角色分别沿两种方向跨零，只差一个角度编码单位。
    const auto between = interpolator.GetView();
    const float boundary_error = std::abs(std::remainder(
        float(between.Sample(2).yaw_q16) - (65535.0f + between.alpha), 65536.0f)) * (360.0f / 65536.0f);
    passed &= between.view_interp_tick == 32 && between.view_interp_alpha_q8 >= 120 &&
              between.view_interp_alpha_q8 <= 128 && between.Sample(1).position.x == 3.0f &&
              between.Sample(2).yaw_q16 == 65535 && between.Sample(3).yaw_q16 == 0 &&
              boundary_error < 2.0f;
    interpolator.PushSnapshot({.server_tick = 3}); // 已落出窗口，不能覆盖第 35 帧。
    passed &= interpolator.GetView(false).view_interp_tick == 35 &&
              interpolator.GetView(false).Sample(1).position.x == 3.0f;
    std::printf("Exact 65535 -> 0 midpoint yaw error %.6f deg\n", boundary_error);
    return Report("Steady delay, teleport and stale wraparound", passed);
}

// 在上方有遮挡的位置尝试从蹲姿起身，再在不同世界重跑角色间碰撞。这样能同时看出姿态净空检查和槽位更新顺序是否稳定。
bool CheckStanceAndCollision() {
    sim::SimWorld world({.test_scene = true});
    world.SetCharacterState({.position = {4.35f, 0.0f, 4.0f}, .crouched = true});
    sim::SimWorld first;
    sim::SimWorld second;
    for (auto* collision_world : {&first, &second}) {
        collision_world->SetCharacterState(0, {.position = {0.0f, 0.0f, -1.5f}});
        collision_world->SetCharacterState(63, {.position = {0.0f, 0.0f, 1.5f}});
        collision_world->SetCharacterState(62, {.position = {0.0f, 0.0f, -0.8f}, .health = 0});
    }
    bool passed = true;
    {
        const AllocationWindow track;
        world.Step({.client_tick = 1});
        passed &= world.GetCharacterState().crouched;
        world.SetCharacterState({.tick = 1, .position = {0.0f, 0.0f, 0.0f}, .crouched = true});
        // 把另一个角色放在正上方，分离“撞地形”和“撞人”两种无法起身的原因。移除头顶角色后，角色应能起身并恢复站立速度。
        world.SetCharacterState(63, {.position = {0.0f, 1.28f, 0.0f}});
        world.Step({.client_tick = 2});
        passed &= world.GetCharacterState().crouched;
        world.SetCharacterState(63, {.active = false});
        world.Step({.client_tick = 3, .move_forward_q7 = 127});
        passed &= !world.GetCharacterState().crouched &&
                  std::abs(world.GetCharacterState().linear_velocity.z - 5.0f) < 0.001f;
        world.Step({.client_tick = 4, .move_forward_q7 = 127, .button_mask = SIM_BTN_CROUCH});
        passed &= world.GetCharacterState().crouched &&
                  std::abs(world.GetCharacterState().linear_velocity.z - 3.0f) < 0.001f;

        sim::SimWorld::PlayerInputs inputs{};
        inputs[0].move_forward_q7 = inputs[63].move_forward_q7 = 127;
        inputs[63].yaw_q16 = 32768;
        for (std::uint64_t tick = 1; tick <= 40; ++tick) {
            first.StepServer(inputs);
            second.StepServer(inputs);
            // 槽 0 和 63 迎面移动，比较两份世界在相同输入下得到的坐标位模式。槽 62 倒地且未设复活倒计时，应保持原帧号。
            const auto left = first.GetCharacterState(0);
            const auto right = first.GetCharacterState(63);
            passed &= left.tick == tick && right.tick == tick &&
                      first.GetCharacterState(62).tick == 0 &&
                      right.position.z - left.position.z > 0.68f &&
                      std::bit_cast<std::uint32_t>(left.position.z) ==
                          std::bit_cast<std::uint32_t>(second.GetCharacterState(0).position.z) &&
                      std::bit_cast<std::uint32_t>(right.position.z) ==
                          std::bit_cast<std::uint32_t>(second.GetCharacterState(63).position.z);
        }
        passed &= first.GetCharacterState(0).position.z > -0.5f;
    }
    return Report("Crouch clearance, speed and repeatable slot collision", passed && TrackedAllocations() == 0);
}

} // namespace

// 分别检查满员负载、单槽回滚、显示插值和角色姿态。统一在这个入口汇总，程序输出中的测试标签可以定位是哪项没有达到预期。
int VerifySlotsAndInterpolation() {
    const bool full = CheckFullSandbox();
    const bool isolation = CheckPackedLocalReplay();
    const bool jitter = CheckInterpolation();
    const bool edge = CheckInterpolationEdges();
    const bool stance = CheckStanceAndCollision();
    return full && isolation && jitter && edge && stance ? 0 : 1;
}
