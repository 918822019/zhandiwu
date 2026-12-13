#include "allocation_window.hpp"
#include "sim/remote_interpolator.hpp"
#include "sim/sim_anim_library.hpp"
#include "sim/sim_world.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <numbers>

namespace {

// 模拟场景的朝向以弧度算得，测试输入要求一圈为 65536 个单位。四舍五入后转为 16 位整数，负角也映射到这一圈内。
std::uint16_t Angle(float radians) {
    constexpr float scale = 65536.0f / (2.0f * std::numbers::pi_v<float>);
    return std::uint16_t(std::lround(radians * scale));
}

// 给定游戏场景中的测试点，把朝向和观察时间编码成玩家输入。viewed 与 alpha 分别是客户端当时显示的历史步号和步内进度。
SimInputCmd Aim(const sim::CharacterState& shooter, sim::Vec3 point, std::uint64_t viewed,
                std::uint8_t alpha = 0) {
    const float dx = point.x - shooter.position.x;
    const float dz = point.z - shooter.position.z;
    const float dy = point.y - shooter.position.y - sim::kStandingMuzzleHeight;
    return {.view_interp_tick = viewed, .yaw_q16 = Angle(std::atan2(dx, dz)),
            .pitch_q16 = Angle(std::atan2(dy, std::sqrt(dx * dx + dz * dz))),
            .button_mask = SIM_BTN_FIRE_PRIMARY, .view_interp_alpha_q8 = alpha};
}

// 打印本条回溯用例是否通过，并把同一布尔值交给总入口汇总退出码。
bool Report(const char* label, bool passed) {
    std::printf("%s: %s\n", label, passed ? "PASS" : "FAIL");
    return passed;
}

struct Trial {
    const char* name;
    float range = 7.0f;
    float height = 1.69f;
    float lateral = 0.0f;
    std::uint8_t damage = 68;
    std::uint8_t zone = 1;
    std::uint8_t flight_ticks = 0;
    bool forged = false;
    bool subframe = false;
    bool strip_subframe = false;
};

// 这个场景用同一个循环模拟客户端收到旧快照和服务器推进世界。角色横向移动，因此同一帧里，画面上的位置落后于服务器位置。
bool MovingTrial(Trial trial) {
    constexpr std::uint64_t fire_tick = 48;
    constexpr std::uint64_t delivery_delay = 3;
    sim::SimWorld world({.move_speed = 6.0f});
    world.SetCharacterState(1, {.position = {0, 0.1f, trial.range}});
    sim::RemoteInterpolator client;
    std::array<sim::WorldSnapshot, 32> snapshots{};
    sim::SimWorld::PlayerInputs inputs{};
    inputs[1].move_right_q7 = 127;
    bool passed = true;
    std::uint8_t rewind = 255;
    std::uint8_t damage = 0;
    std::uint8_t zone = 0;
    std::uint64_t hit_tick = 0;
    std::uint8_t locked_alpha = 0;
    for (std::uint64_t tick = 1; tick <= fire_tick + 8; ++tick) {
        // 只把足够早的快照交给显示端，模拟 3 步传输延迟。插值器还会额外留 3 步缓冲，所以第 48 步看到的是第 42 步附近的角色。
        if (tick > delivery_delay) {
            client.PushSnapshot(snapshots[(tick - delivery_delay) % snapshots.size()]);
            client.Advance(sim::SimWorld::kFixedDeltaTime);
        }
        inputs[0] = {};
        if (tick == fire_tick) {
            if (trial.subframe) {
                // 这组用例让显示时间再走半步。服务器历史只存整步，因此指令还需要携带 8 位的步内进度。
                client.Advance(0.5f * sim::SimWorld::kFixedDeltaTime);
            }
            const auto viewed = client.GetView();
            const auto rendered = viewed.Sample(1);
            passed &= viewed.view_interp_tick == fire_tick - 6 && rendered.active &&
                      std::abs(world.GetCharacterState(1).linear_velocity.x - 6.0f) < 0.001f;
            if (trial.subframe) {
                passed &= viewed.view_interp_alpha_q8 > 100 && viewed.view_interp_alpha_q8 < 150;
            }
            // 普通用例取插值器刚显示的目标位置；另一个用例故意要求查看 20 步前的状态，用来检查核心是否执行 9 步回溯上限。
            const auto aim = trial.forged
                ? snapshots[(tick - 20) % snapshots.size()].players[1].position : rendered.position;
            const float lead = trial.flight_ticks * 6.0f * sim::SimWorld::kFixedDeltaTime;
            locked_alpha = trial.forged || trial.strip_subframe ? 0 : viewed.view_interp_alpha_q8;
            inputs[0] = Aim(world.GetCharacterState(0), {aim.x + trial.lateral + lead,
                                                       aim.y + trial.height, aim.z},
                            trial.forged ? tick - 20 : viewed.view_interp_tick,
                            trial.forged ? 255 : locked_alpha);
        }
        world.StepServer(inputs);
        if (tick == fire_tick) {
            passed &= world.Projectiles()[0].rewind_alpha_q8 == locked_alpha &&
                      world.Projectiles()[0].spawn_tick == fire_tick;
        }
        for (const auto& event : world.BallisticEvents()) {
            if (event.fx.fx_type == SIM_FX_MUZZLE_FLASH) {
                // 动作开始与游戏命中可能发生在不同步。先记下开始时采用的历史偏移，再用后续结果与角色生命值交叉核对。
                rewind = event.rewind_ticks;
            } else if (event.fx.fx_type == SIM_FX_IMPACT_PLAYER) {
                passed &= hit_tick == 0 && event.fx.target_slot == 1 && event.rewind_ticks == rewind;
                hit_tick = tick;
                damage = event.damage;
                zone = event.fx.hit_zone;
            }
        }
        const auto bot = world.GetCharacterState(1);
        auto& snapshot = snapshots[tick % snapshots.size()];
        snapshot.server_tick = tick;
        snapshot.players[1] = {.position = bot.position, .yaw_q16 = bot.yaw_q16, .health = bot.health, .active = true};
    }
    passed &= rewind == (trial.forged ? 9 : 6) && damage == trial.damage && zone == trial.zone &&
              world.GetCharacterState(1).health == 100 - trial.damage &&
              hit_tick == (damage > 0 ? fire_tick + trial.flight_ticks : 0);
    std::printf("%s, rewind %u ticks, alpha %u, zone %u, damage %u, health %u, impact tick %llu\n",
                trial.name, unsigned(rewind), unsigned(locked_alpha), unsigned(zone), unsigned(damage),
                unsigned(world.GetCharacterState(1).health), static_cast<unsigned long long>(hit_tick));
    return Report(trial.name, passed);
}

// 分别统计游戏动作的触发次数及墙面事件，墙后角色的生命值应保持原值。用结果可以区分碰撞错误和冷却时间错误。
bool CheckEnvironmentAndCooldown() {
    sim::SimWorld world({.spawn_pos = {-4.0f, 0.10f, 6.0f}, .test_scene = true});
    world.SetCharacterState(1, {.position = {-4.0f, 0.1f, 10.0f}});
    sim::SimWorld::PlayerInputs inputs{};
    inputs[0].button_mask = SIM_BTN_FIRE_PRIMARY | SIM_BTN_FIRE_EXPLOSIVE;
    // 极大的未来帧同样钳制到有效范围，并清掉插值权重。
    inputs[0].view_interp_tick = UINT64_MAX;
    inputs[0].view_interp_alpha_q8 = 255;
    bool passed = true;
    unsigned muzzle_count = 0;
    unsigned world_hits = 0;
    for (std::uint64_t tick = 1; tick <= 47; ++tick) {
        world.StepServer(inputs);
        for (const auto& event : world.BallisticEvents()) {
            if (event.fx.fx_type == SIM_FX_MUZZLE_FLASH) {
                ++muzzle_count;
                passed &= event.rewind_ticks == 0;
            } else if (event.fx.fx_type == SIM_FX_IMPACT_WORLD) {
                ++world_hits;
                passed &= std::abs(event.fx.pos[2] - 7.8f) < 0.02f &&
                          event.fx.normal[2] < -0.99f && event.fx.target_slot == UINT8_MAX;
            } else {
                passed = false;
            }
        }
        if (tick == 1) {
            const auto shots = world.Projectiles();
            passed &= !shots[0].active && shots[0].rewind_alpha_q8 == 0 &&
                      shots[1].active && shots[1].explosive && shots[1].rewind_alpha_q8 == 0 &&
                      std::abs(shots[0].velocity.z - 650.0f * (1.0f - 0.08f / 60.0f)) < 0.001f &&
                      std::abs(shots[1].velocity.z - 85.0f * (1.0f - 0.02f / 60.0f)) < 0.001f &&
                      std::abs(shots[1].velocity.y + 9.81f / 60.0f) < 0.001f;
        }
    }
    return Report("Static wall clips both weapons, 6/45 tick cooldowns and future timestamps",
                  passed && muzzle_count == 10 && world_hits == 10 && world.GetCharacterState(1).health == 100);
}

// 两个独立世界同时跑。一边填满投射物池并等待释放重用，另一边观察角色生命与复活计时的循环。只统计循环内的分配。
bool CheckFullPoolAndRespawns() {
    sim::SimWorld pressure;
    sim::SimWorld arena;
    arena.SetCharacterState(1, {.position = {0, 0.1f, 7.0f}});
    sim::SimWorld::PlayerInputs mass{};
    sim::SimWorld::PlayerInputs duel{};
    for (std::size_t slot = 0; slot < sim::kMaxPlayers; ++slot) {
        pressure.SetCharacterState(slot, {.position = {5.0f * float(slot % 8), 0.1f, 5.0f * float(slot / 8)}});
        mass[slot].pitch_q16 = 16384;
        mass[slot].button_mask = SIM_BTN_FIRE_PRIMARY;
    }
    bool passed = true;
    std::size_t peak = 0;
    unsigned kills = 0;
    unsigned respawns = 0;
    std::uint64_t dead_since = 0;
    {
        const AllocationWindow track;
        for (std::uint64_t tick = 1; tick <= 620; ++tick) {
            for (auto& input : mass) {
                input.view_interp_tick = tick;
            }
            pressure.StepServer(mass);
            const auto active = std::size_t(std::count_if(pressure.Projectiles().begin(),
                pressure.Projectiles().end(), [](const sim::ProjectileState& shot) { return shot.active; }));
            peak = std::max(peak, active);
            // 64 个游戏角色每隔 6 步同时占用新槽，预期第 1、7、13、19 步在用数为 64、128、192、256。到达上限后不能再增长。
            if (tick <= 19) {
                passed &= active == 64 * std::size_t(1 + (tick - 1) / 6);
            } else if (tick < 600) {
                passed &= active == sim::kMaxProjectiles;
            } else if (tick == 600 || tick == 601) {
                passed &= active == (tick == 600 ? 192 : 256);
            }

            const auto before = arena.GetCharacterState(1);
            duel[0] = {};
            if (before.health > 0 && kills < 3) {
                duel[0] = Aim(arena.GetCharacterState(0), {0, 1.69f, 7.0f}, tick);
            }
            arena.StepServer(duel);
            const auto after = arena.GetCharacterState(1);
            for (const auto& event : arena.BallisticEvents()) {
                if (event.fx.fx_type == SIM_FX_PLAYER_KILL) {
                    ++kills;
                    dead_since = tick;
                    passed &= event.fx.hit_zone == 1 && event.damage == 68 &&
                              after.health == 0 && after.respawn_timer_ticks == sim::kRespawnTicks;
                }
            }
            // 生命从零变为正数才计一次复活。用当前步减去倒地步，检查正好过去 180 步，同时比较复活位置和生命是否恢复。
            if (before.health == 0 && after.health > 0) {
                ++respawns;
                passed &= tick - dead_since == sim::kRespawnTicks &&
                          after.health == 100 && after.position.x == 0.0f && after.position.z == 7.0f;
            } else if (after.health == 0) {
                passed &= after.respawn_timer_ticks == sim::kRespawnTicks - (tick - dead_since);
            }
        }
    }
    std::printf("HistoryPose %zu B, history ring %zu B, peak %zu projectiles, %u kills, %u respawns, allocations %zu\n",
                sizeof(sim::HistoryPose), sizeof(sim::HistoryRing), peak, kills, respawns, TrackedAllocations());
    return Report("Pool saturation, release/reuse and 180-tick respawn loops",
                  passed && peak == sim::kMaxProjectiles && kills == 3 && respawns == 3 && TrackedAllocations() == 0);
}

// 在内存中构造一份骨骼形状已知的动画包。先验证能读合法文件，再用截断和改动字节的副本检查拒收逻辑。
bool CheckAnimationPack() {
    sim::SimAnimLibrary library;
    const bool default_motion = library.Sample(sim::AnimId::Run, 0)[8].b.z !=
                                library.Sample(sim::AnimId::Run, 12)[8].b.z;
    constexpr auto actions = std::size_t(sim::AnimId::Count);
    std::array<std::byte, 16 + actions * (2 + sim::kBonesPerPose * 7 * 4)> packet{};
    std::size_t offset = 0;
    const auto write = [&](std::uint64_t value, std::size_t size) {
        for (std::size_t index = 0; index < size; ++index) {
            packet[offset++] = std::byte((value >> (index * 8)) & 0xff);
        }
    };
    write(0x4D4E4153, 4);
    write(1, 2);
    write(60, 2);
    write(0x42B632FF72F76587ULL, 8); // 独立生成的小端负载 CRC-64/ECMA-182。
    for (std::size_t action = 0; action < actions; ++action) {
        write(1, 2);
        for (std::size_t bone = 0; bone < sim::kBonesPerPose; ++bone) {
            for (const float value : {0.0f, 0.60f, 0.0f, 0.0f, 0.70f, 0.0f, 0.05f}) {
                write(std::bit_cast<std::uint32_t>(value), 4);
            }
        }
    }
    sim::SimWorld world;
    world.SetCharacterState(1, {.position = {0, 0.0f, 7.0f}});
    const bool loaded = library.Load(packet) && world.LoadAnimationPack(packet);
    // 少掉最后一字节属于不完整文件，翻转最后一位则长度正常但内容损坏。两个输入都必须被拒绝，并保留此前载入的有效姿态。
    const bool truncated_rejected = !library.Load(std::span(packet).first(packet.size() - 1));
    packet.back() ^= std::byte{1};
    const bool corrupt_rejected = !library.Load(packet) && !world.LoadAnimationPack(packet);
    sim::SimWorld::PlayerInputs inputs{};
    inputs[0] = Aim(world.GetCharacterState(0), {0, 0.65f, 7.0f}, 1);
    world.StepServer(inputs);
    return Report("Built-in animations, validated SANM load and loaded-capsule hit",
                  default_motion && loaded && truncated_rejected && corrupt_rejected &&
                  library.Sample(sim::AnimId::Stand, 30)[0].a.y == 0.60f &&
                  world.GetCharacterState(1).health == 32 && !world.LoadAnimationPack(packet));
}

} // namespace

// 多个用例共用 MovingTrial，分别改变测试观察时间、部位或步内进度，以区分历史回溯与直接使用当前状态。
int VerifyBallisticsAndRewind() {
    const bool head = MovingTrial({.name = "100 ms moving head", .lateral = 0.115f, .subframe = true});
    // 这组对照保持目标、观察时刻和游戏输入的方向一致，只去掉随指令发送的步内权重。与上一个用例的不同结果说明权重确实用于历史查询。
    const bool without_alpha = MovingTrial({.name = "Same aim without subframe weight", .lateral = 0.115f,
        .damage = 0, .zone = 0, .subframe = true, .strip_subframe = true});
    const bool limb = MovingTrial({.name = "100 ms moving lower leg", .height = 0.25f,
                                   .lateral = -0.133f, .damage = 25, .zone = 3});
    const bool torso = MovingTrial({.name = "100 ms moving torso", .height = 1.16f, .damage = 34, .zone = 2});
    const bool miss = MovingTrial({.name = "20 cm aiming miss", .lateral = 0.20f, .damage = 0, .zone = 0});
    const bool forged = MovingTrial({.name = "Forged 20-tick packet", .damage = 0, .zone = 0, .forged = true});
    const bool flight = MovingTrial({.name = "Moving head after three flight ticks", .range = 34.0f,
                                     .flight_ticks = 3});
    const bool world = CheckEnvironmentAndCooldown();
    const bool full = CheckFullPoolAndRespawns();
    const bool animation = CheckAnimationPack();
    return head && without_alpha && limb && torso && miss && forged && flight && world && full && animation ? 0 : 1;
}
