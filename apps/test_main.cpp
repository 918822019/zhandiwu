// headless_bots 控制台入口。默认验证平地移动、落地和位级重放一致性，
// --prediction-check 通过延迟沙盘验证地形表现、预测回滚与历史边界。
#include "sim/sim_world.hpp"
#include "prediction_sandbox.hpp"
#include "headless_bots/tactical_gameplay_check.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

int VerifySlotsAndInterpolation();
int VerifyBallisticsAndRewind();
int VerifyDestructionAndFfi();

namespace {

// 胶水区 · 编排无头验收，生成量化指令并检查核心输出。

// 把物理枚举转成日志。可站立的地面、过陡的坡面和悬空会得到不同标签，方便调试时判断角色为什么没有起跳。
const char* GroundStatusLabel(sim::GroundStatus status) {
    switch (status) {
    case sim::GroundStatus::OnGround:
        return "OnGround";
    case sim::GroundStatus::OnSteepGround:
        return "OnSteepGround";
    case sim::GroundStatus::NotSupported:
        return "NotSupported";
    case sim::GroundStatus::InAir:
    default:
        return "InAir";
    }
}

bool CheckCourse(const char* name, sim::Vec3 spawn, std::uint16_t yaw, std::uint64_t jump_tick,
                 float minimum_height, float maximum_height) {
    // 服务端的起跳前峰值用于区分台阶、缓坡和陡坡的攀爬表现，
    // 同一确认帧的位置误差用于验证两个世界是否同步。
    PredictionSandbox sandbox({.spawn_pos = spawn, .test_scene = true});
    bool passed = true;
    float peak_height_before_jump = 0.0f;
    for (std::uint64_t tick = 1; tick <= 160; ++tick) {
        const auto ack = sandbox.Step({
            .client_tick = tick,
            .yaw_q16 = yaw,
            .move_forward_q7 = 127,
            .button_mask = static_cast<std::uint16_t>(tick == jump_tick ? SIM_BUTTON_JUMP : 0)
        });
        if (tick > 6) {
            passed &= sandbox.ServerState().tick == tick - 6;
            if (sandbox.ServerState().tick < jump_tick) {
                peak_height_before_jump = std::max(peak_height_before_jump, sandbox.ServerState().position.y);
            }
        }
        if (tick > 12) {
            passed &= ack.result.accepted && ack.tick == tick - 12 &&
                      ack.result.position_error_squared == 0.0f && !ack.result.rolled_back;
        } else {
            passed &= !ack.result.accepted;
        }
    }
    passed &= peak_height_before_jump >= minimum_height && peak_height_before_jump <= maximum_height;
    std::printf("%s, 160 ticks, pre-jump peak %.3f m, lockstep: %s\n",
                name, peak_height_before_jump, passed ? "PASS" : "FAIL");
    return passed;
}

bool CheckRollback() {
    PredictionSandbox sandbox({.test_scene = true});
    bool passed = true;
    std::size_t rollbacks = 0;
    double rollback_us = 0.0;
    constexpr std::uint64_t kPushTick = 140;
    for (std::uint64_t tick = 1; tick <= 180; ++tick) {
        // 本地第 140 帧时，服务端正在执行第 134 帧的跳跃指令。
        // 横推随第 134 帧快照返回，本地在第 146 帧收到确认并重演 12 帧。
        if (tick == kPushTick) {
            sandbox.QueueServerPush();
        }
        const auto ack = sandbox.Step({
            .client_tick = tick,
            .move_forward_q7 = 127,
            .button_mask = static_cast<std::uint16_t>(tick == kPushTick - 6 ? SIM_BUTTON_JUMP : 0)
        });
        const auto& client = sandbox.Client();
        if (ack.result.rolled_back) {
            ++rollbacks;
            rollback_us = ack.rollback_us;
            passed &= tick == kPushTick + 6 && ack.tick == kPushTick - 6 &&
                      ack.result.replayed_ticks == 12 && ack.result.position_error_squared == 0.25f &&
                      client.GetState().position.x == 0.5f && client.GetRenderPosition(1.0f).x == 0.0f;
        } else if (ack.result.accepted) {
            passed &= ack.result.position_error_squared == 0.0f;
        }
        sandbox.Client().DecayVisualError(sim::SimWorld::kFixedDeltaTime);
    }
    passed &= rollbacks == 1 && std::abs(sandbox.Client().GetVisualErrorOffset().x) < 1.0e-4f;
    std::printf("0.5 m push during jump, %zu rollback(s), 12-tick replay %.1f us, visual decay: %s\n",
                rollbacks, rollback_us, passed ? "PASS" : "FAIL");
    return passed;
}

// 人为构造未来、过期和很小的误差等确认，观察哪些会被忽略、哪些会触发重演；用例还检查传送后显示位置和物理状态是否同步。
bool CheckHistoryBounds() {
    sim::SimWorld world;
    sim::ClientPredictor client(world);
    bool passed = !client.Predict({.client_tick = 2});
    for (std::uint64_t tick = 1; tick <= 140; ++tick) {
        passed &= client.Predict({.client_tick = tick});
    }
    // 128 个槽位此时保留第 13 至 140 帧的快照，第 12 帧已经被覆盖。
    auto snapshot = client.GetState();
    snapshot.tick = 141;
    passed &= !client.Reconcile(snapshot).accepted;
    snapshot.tick = 12;
    passed &= !client.Reconcile(snapshot).accepted;
    snapshot.tick = 13;
    snapshot.position.x = 0.005f;
    const auto small = client.Reconcile(snapshot);
    passed &= small.accepted && !small.rolled_back && !client.Reconcile(snapshot).accepted;

    snapshot = client.GetState();
    snapshot.position.x += 3.0f;
    const auto teleport = client.Reconcile(snapshot);
    passed &= teleport.rolled_back && teleport.replayed_ticks == 0 &&
              client.GetRenderPosition(0.5f).x == snapshot.position.x &&
              client.GetState().ground_status == sim::GroundStatus::OnGround;

    std::printf("Wrapped history, stale acks, sub-centimeter error, grounded teleport: %s\n",
                passed ? "PASS" : "FAIL");
    return passed;
}

// 把地形、延迟回滚和历史容量三组结果汇总成进程退出码。自动测试使用这个数判断成败，控制台每组 PASS 则帮助定位出问题的环节。
int VerifyPrediction() {
    const bool course = CheckCourse("Stairs and wall", {-4.0f, 0.1f, 0.0f}, 0, 96, 0.74f, 0.80f);
    const bool ramp = CheckCourse("30-degree ramp", {0.1f, 0.1f, 4.0f}, 16384, 70, 1.50f, 2.10f);
    const bool steep_ramp = CheckCourse("50-degree ramp", {6.0f, 0.1f, 4.0f}, 16384, 70, 0.0f, 0.50f);
    const bool rollback = CheckRollback();
    const bool history = CheckHistoryBounds();
    return course && ramp && steep_ramp && rollback && history ? 0 : 1;
}

} // namespace

int VerifyNet64Players();

// 第一次读本项目可以从这里单步调试。无头程序只在终端打印结果，无需 UE、显卡窗口或网络服务。
int main(int argc, char* argv[]) {
    // --fast 跳过实时等待，--ticks N 设置平地模式的帧数（默认 600 帧）。
    bool realtime_pacing = true;
    std::uint64_t total_ticks = 600;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--tactical-gameplay-check") return tactical_check::Verify();
        if (arg == "--net-64p-check") return VerifyNet64Players();
        if (arg == "--prediction-check") {
            return VerifyPrediction();
        } else if (arg == "--slots-interp-check") {
            return VerifySlotsAndInterpolation();
        } else if (arg == "--ballistics-rewind-check") {
            return VerifyBallisticsAndRewind();
        } else if (arg == "--destruction-ffi-check") {
            return VerifyDestructionAndFfi();
        } else if (arg == "--fast") {
            realtime_pacing = false;
        } else if (arg == "--ticks" && i + 1 < argc) {
            const long parsed = std::strtol(argv[++i], nullptr, 10);
            if (parsed > 0) {
                total_ticks = static_cast<std::uint64_t>(parsed);
            }
        }
    }

    sim::WorldConfig config{};
    config.move_speed = 5.0f;                        // 5.0 m/s forward speed
    config.spawn_pos = sim::Vec3{0.0f, 0.10f, 0.0f}; // Spawn 10 cm above Y=0 floor

    sim::SimWorld world(config);

    // Fixed "walk forward (+Z)" input fed every 60Hz tick (dt = 1/60 s ~= 16.6667 ms)
    // 127 是前进轴能表达的最大正值。一条指令只描述这一拍想做什么，最终移动多少由物理核心计算。
    SimInputCmd forward_input{.move_forward_q7 = 127};

    constexpr auto kTickInterval = std::chrono::microseconds(16667);
    auto next_tick_deadline = std::chrono::steady_clock::now();

    std::printf("==========================================================================\n");
    std::printf(" Phase 1 Headless Jolt CharacterVirtual Verification (60Hz, dt = 1/60 s)\n");
    std::printf(" Mode: %s | Total Ticks: %llu\n",
                realtime_pacing ? "60Hz Paced (16.67ms)" : "Fast Pure Math",
                static_cast<unsigned long long>(total_ticks));
    std::printf("==========================================================================\n");

    const sim::CharacterState initial = world.GetCharacterState();
    std::printf("[Tick %04llu | t=%6.3fs] Pos=(%8.4f, %8.4f, %8.4f) Vel=(%6.3f, %6.3f, %6.3f) State=%s\n",
                static_cast<unsigned long long>(initial.tick),
                0.0,
                static_cast<double>(initial.position.x),
                static_cast<double>(initial.position.y),
                static_cast<double>(initial.position.z),
                static_cast<double>(initial.linear_velocity.x),
                static_cast<double>(initial.linear_velocity.y),
                static_cast<double>(initial.linear_velocity.z),
                GroundStatusLabel(initial.ground_status));

    float min_y = initial.position.y;
    float prev_z = initial.position.z;
    bool monotonic_forward = true;

    for (std::uint64_t t = 0; t < total_ticks; ++t) {
        if (realtime_pacing) {
            next_tick_deadline += kTickInterval;
            std::this_thread::sleep_until(next_tick_deadline);
        }

        // 实时等待只控制输出节奏。物理时间由 SimWorld 每步固定推进。
        forward_input.client_tick = t + 1;
        world.Step(forward_input);

        const sim::CharacterState s = world.GetCharacterState();
        if (s.position.y < min_y) {
            min_y = s.position.y;
        }
        if (s.position.z + 1.0e-6f < prev_z) {
            monotonic_forward = false;
        }
        prev_z = s.position.z;

        // Print every tick for the first 15 ticks (landing phase), then every 10 ticks, plus the final tick
        if (s.tick <= 15 || s.tick % 10 == 0 || s.tick == total_ticks) {
            const double sim_time = static_cast<double>(s.tick) * static_cast<double>(sim::SimWorld::kFixedDeltaTime);
            std::printf("[Tick %04llu | t=%6.3fs] Pos=(%8.4f, %8.4f, %8.4f) Vel=(%6.3f, %6.3f, %6.3f) State=%s\n",
                        static_cast<unsigned long long>(s.tick),
                        sim_time,
                        static_cast<double>(s.position.x),
                        static_cast<double>(s.position.y),
                        static_cast<double>(s.position.z),
                        static_cast<double>(s.linear_velocity.x),
                        static_cast<double>(s.linear_velocity.y),
                        static_cast<double>(s.linear_velocity.z),
                        GroundStatusLabel(s.ground_status));
        }
    }

    const sim::CharacterState final_run1 = world.GetCharacterState();

    // 用相同配置和指令推进一个新世界，再逐位比较两次运行的最终坐标。
    sim::SimWorld replay_world(config);
    for (std::uint64_t t = 0; t < total_ticks; ++t) {
        forward_input.client_tick = t + 1;
        replay_world.Step(forward_input);
    }
    const sim::CharacterState final_run2 = replay_world.GetCharacterState();

    const std::uint32_t x_bits_1 = std::bit_cast<std::uint32_t>(final_run1.position.x);
    const std::uint32_t y_bits_1 = std::bit_cast<std::uint32_t>(final_run1.position.y);
    const std::uint32_t z_bits_1 = std::bit_cast<std::uint32_t>(final_run1.position.z);

    // 位级重放检查直接比较浮点数在内存中的编码。屏幕上小数点后四位相同，仍可能掩盖两次运算的细微差异。
    const bool bit_exact =
        (x_bits_1 == std::bit_cast<std::uint32_t>(final_run2.position.x)) &&
        (y_bits_1 == std::bit_cast<std::uint32_t>(final_run2.position.y)) &&
        (z_bits_1 == std::bit_cast<std::uint32_t>(final_run2.position.z));

    const bool no_penetration = (min_y >= -1.0e-3f) && (final_run1.ground_status == sim::GroundStatus::OnGround);
    const bool moved_forward = monotonic_forward && (final_run1.position.z > 0.5f);

    std::printf("--------------------------------------------------------------------------\n");
    std::printf(" Final IEEE-754 Hex : X=0x%08X  Y=0x%08X  Z=0x%08X\n", x_bits_1, y_bits_1, z_bits_1);
    std::printf(" Min Y Observed     : %.6f m (Floor Top = 0.000000 m)\n", static_cast<double>(min_y));
    std::printf(" Forward Progress   : %s (Final Z = %.4f m)\n",
                moved_forward ? "PASS" : "FAIL",
                static_cast<double>(final_run1.position.z));
    std::printf(" Ground / No-Tunnel : %s (Final State = %s)\n",
                no_penetration ? "PASS" : "FAIL",
                GroundStatusLabel(final_run1.ground_status));
    std::printf(" Bit-Exact Replay   : %s\n", bit_exact ? "PASS" : "FAIL");
    std::printf("==========================================================================\n");

    return (moved_forward && no_penetration && bit_exact) ? 0 : 1;
}

