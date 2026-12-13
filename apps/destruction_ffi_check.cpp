#include "allocation_window.hpp"
#include "sim/sim_world.hpp"
#include "sim_ffi.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <memory>
#include <span>
#include <vector>

extern "C" bool sim_ffi_c99_smoke(void);

namespace {

using Runtime = std::unique_ptr<SimClientRuntime, decltype(&sim_client_destroy)>;
constexpr float kDt = sim::SimWorld::kFixedDeltaTime;
constexpr std::uint64_t kGateMask = 0xFFF;

// 测试使用带自定义销毁函数的智能指针托管 C 接口返回的运行时，后面即使提前返回也由核心负责释放自己的对象。
Runtime MakeClient(SimCoordSystem coords = SIM_COORD_RH_YUP_METERS) {
    return {sim_client_create(0, coords), &sim_client_destroy};
}

// 把建筑与接口检查的名称和结果写入控制台，调用方仍可用返回值统计整组是否通过。
bool Report(const char* name, bool passed) {
    std::printf("%s: %s\n", name, passed ? "PASS" : "FAIL");
    return passed;
}

// 观察门楼每个构件的存活位。支撑柱失去后，检查上方无支撑构件的连锁变化、事件记录和实际碰撞，再验证复位。
bool CheckGatehouse() {
    sim::SimWorld world({.spawn_pos = {16.55f, 0.1f, 2.0f}, .test_scene = true});
    world.SetCharacterState(1, {.position = {19.45f, 0.1f, 2.0f}});
    sim::SimWorld::PlayerInputs commands{};
    bool passed = world.BuildingCount() == 1 && world.GetBuildingMasks()[0] == kGateMask;
    std::size_t diff_count = 0;
    std::size_t break_count = 0;
    {
        const AllocationWindow track;
        for (std::uint64_t tick = 1; tick <= 24; ++tick) {
            commands[0].button_mask = tick == 1 ? SIM_BTN_FIRE_EXPLOSIVE : 0;
            commands[1].button_mask = tick == 12 ? SIM_BTN_FIRE_EXPLOSIVE : 0;
            world.StepServer(commands);
            for (const auto& diff : world.DestructionDiffs()) {
                ++diff_count;
                passed &= diff.building_id == 0;
                // 0xFFF 的低 12 位全是 1，代表 12 个构件都在。第一次只移除第 0 位，另一根柱子还能托住上层，所以应读到 0xFFE。
                if (diff_count == 1) {
                    passed &= diff.prev_alive_mask == kGateMask && diff.new_alive_mask == 0xFFE &&
                              diff.collapsed_piece_mask == 0x001 && diff.newly_collapsed_count == 1;
                } else {
                    passed &= diff.prev_alive_mask == 0xFFE && diff.new_alive_mask == 0 &&
                              diff.collapsed_piece_mask == 0xFFE && diff.newly_collapsed_count == 11;
                }
            }
            for (const auto& fx : world.BallisticEvents()) {
                // 一次破坏可能让多块一起消失。这里按建筑破坏事件计数，配合上面的构件计数，应看到两次事件分别对应 1 块和 11 块。
                break_count += fx.fx.fx_type == SIM_FX_BUILDING_BREAK;
            }
        }
        passed &= world.GetBuildingMasks()[0] == 0;
        world.ResetArena();
        passed &= world.GetBuildingMasks()[0] == kGateMask;
        // 复位后，新射线须再次命中同一个预创建的承重柱。
        for (std::uint64_t tick = 25; tick <= 31; ++tick) {
            commands[1].button_mask = tick == 25 ? SIM_BTN_FIRE_EXPLOSIVE : 0;
            world.StepServer(commands);
        }
        passed &= world.GetBuildingMasks()[0] == 0xFFD;
    }
    std::printf("Gatehouse masks FFF -> FFE -> 000, counts 1 + 11, reset-and-hit, allocations %zu\n",
                TrackedAllocations());
    return Report("Gatehouse collapse, event and collision reuse",
                  passed && diff_count == 2 && break_count == 2 && TrackedAllocations() == 0);
}

// 给客户端延迟投递建筑状态，即使角色位置没有偏差，也要能仅因建筑位图变化而纠正预测；否则下次移动仍可能撞在已经消失的墙上。
bool CheckMaskRollback() {
    sim::SimWorld authority({.spawn_pos = {16.55f, 0.1f, 6.55f}, .test_scene = true});
    authority.SetCharacterState(1, {.position = {16.55f, 0.1f, 10.50f}});
    auto client = MakeClient();
    if (!client) {
        return Report("Delayed mask-only rollback", false);
    }
    sim_client_set_render_options(client.get(), false, true);
    constexpr std::uint32_t lag = 12;
    std::array<SimWorldSnapshot, lag + 1> downlink{};
    sim::SimWorld::PlayerInputs inputs{};
    inputs[1].yaw_q16 = 32768;
    bool passed = true;
    std::uint32_t collapse_tick = 0;
    float before_z = 0;
    float after_z = 0;
    float ack_error = -1.0f;
    float final_error = -1.0f;
    std::uint32_t replayed = 0;
    bool saw_restore = false;
    bool saw_diff = false;
    {
        const AllocationWindow track;
        for (std::uint32_t tick = 1; tick <= 65; ++tick) {
            const SimInputCmd input{.move_forward_q7 = std::int8_t(tick > 1 ? 127 : 0)};
            const auto* view = sim_client_tick_and_interpolate(client.get(), kDt, &input);
            passed &= view->submitted_input_count == 1;
            inputs[0] = view->submitted_inputs[0];
            inputs[1].button_mask = tick == 13 ? SIM_BTN_FIRE_EXPLOSIVE : 0;
            authority.StepServer(inputs);
            if (!authority.DestructionDiffs().empty()) {
                collapse_tick = tick;
            }
            if (tick == 44) {
                authority.ResetArena();
            }
            authority.WriteSnapshot(downlink[tick % downlink.size()], tick);
            // 第一份快照立即送达，让两端从同一起点出发。随后客户端每步都预测，但只收 12 步前的确认；例如第 26 步收到第 14 步的权威位图。
            const auto source = tick == 1 ? 1 : tick > lag + 1 ? tick - lag : 0;
            if (source != 0) {
                if (collapse_tick != 0 && source == collapse_tick) {
                    before_z = view->camera_pos[2];
                }
                sim_client_ingest_snapshot(client.get(), &downlink[source % downlink.size()]);
                view = sim_client_tick_and_interpolate(client.get(), 0.0f, nullptr);
                if (collapse_tick != 0 && source == collapse_tick) {
                    // ack_error 比较的是第 14 步的两个位置，此时它们应相同。before_z 和 after_z 比较当前画面在重演前后的变化：挡路的柱子消失后，后续 12 步可走得更远。
                    ack_error = view->last_position_error_squared;
                    replayed = view->last_replayed_ticks;
                    after_z = view->camera_pos[2];
                    saw_diff = view->destruction_diff_count == 1 &&
                               view->destruction_diffs[0].collapsed_piece_mask == 1;
                    passed &= view->last_rollback_changed_buildings && view->building_alive_masks[0] == 0xFFE;
                }
                // 把门楼恢复完整也属于一次碰撞状态改变。只有客户端重演时重新挂回柱子，才能继续与已复位的独服保持一致。
                if (source == 44) {
                    saw_restore = view->last_rollback_changed_buildings && view->building_alive_masks[0] == kGateMask;
                }
                final_error = view->last_position_error_squared;
            }
        }
    }
    std::printf("Delayed ack %u, mask-only error squared %.9f, replay %u ticks, Z %.3f -> %.3f m, "
                "final squared error %.9f, allocations %zu\n",
                collapse_tick, ack_error, replayed, before_z, after_z, final_error, TrackedAllocations());
    return Report("Delayed mask-only rollback with contact restore",
                  passed && collapse_tick == 14 && replayed == lag && ack_error == 0.0f &&
                  before_z < 7.25f && after_z > 8.05f && final_error == 0.0f &&
                  saw_diff && saw_restore && TrackedAllocations() == 0);
}

// 用导出的四元数旋转测试向量，再与预期朝向比较。即使平移坐标正确，旋转的轴序互换也会在此暴露。
sim::Vec3 Rotate(const float* q, sim::Vec3 value) {
    const auto cross = [](sim::Vec3 a, sim::Vec3 b) {
        return sim::Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    };
    const sim::Vec3 xyz{q[0], q[1], q[2]};
    const auto a = cross(xyz, value);
    const auto b = cross(xyz, a);
    return {value.x + 2 * (q[3] * a.x + b.x), value.y + 2 * (q[3] * a.y + b.y),
            value.z + 2 * (q[3] * a.z + b.z)};
}

// 给两种坐标模式相同的场景，比较视图里的位置与旋转。收到新快照后，旧视图的数据会保持到下一次取帧，这里也检查了这条约定。
bool CheckCoordinates() {
    auto rh = MakeClient();
    auto lh = MakeClient(SIM_COORD_LH_ZUP_CENTIMETERS);
    if (!rh || !lh) {
        return Report("SoA coordinates", false);
    }
    SimWorldSnapshot packet{};
    packet.server_tick = 1;
    packet.player_count = 1;
    packet.building_count = 1;
    packet.building_alive_masks[0] = kGateMask;
    packet.players[0] = {.slot_id = 7, .active = 1, .stance = 1, .ground_status = 0,
                         .health = 75, .anim_id = 2, .anim_frame = 0, .yaw_q16 = 16384,
                         .pitch_q16 = 4096, .pos = {1.25f, -0.5f, 3.0f}, .vel = {}};
    packet.projectile_count = 1;
    packet.projectiles[0] = {{-4, 2, 3}, {-5, 2, 3}};
    packet.fx_event_count = 1;
    packet.fx_events[0] = {{SIM_FX_IMPACT_WORLD, 0, 0, UINT8_MAX, {1, 2, 3}, {0.6f, 0.8f, 0}}, 0, 6};
    bool passed = true;
    float error = 0.0f;
    {
        const AllocationWindow track;
        sim_client_ingest_snapshot(rh.get(), &packet);
        sim_client_ingest_snapshot(lh.get(), &packet);
        const auto* a = sim_client_tick_and_interpolate(rh.get(), 0, nullptr);
        const auto* b = sim_client_tick_and_interpolate(lh.get(), 0, nullptr);
        // 本机角色占第 0 行，远端槽号 7 在第 1 行，因此位置从下标 3 读。模拟坐标 (1.25, -0.5, 3) 米应导出为 UE 坐标 (300, 125, -50) 厘米。
        passed &= a->active_player_count == 2 && b->active_player_count == 2 && b->player_slot_ids[1] == 7 &&
                  b->player_anim_ids[1] == 2 && b->player_stances[1] == 1 && b->player_health[1] == 75 &&
                  b->player_positions[3] == 300 && b->player_positions[4] == 125 && b->player_positions[5] == -50 &&
                  b->active_projectile_count == 1 && b->projectile_positions[0] == 300 &&
                  b->projectile_positions[1] == -400 && b->projectile_positions[2] == 200 &&
                  b->projectile_prev_pos[1] == -500 && b->fx_event_count == 1 &&
                  b->fx_events[0].pos[0] == 300 && b->fx_events[0].pos[1] == 100 &&
                  b->fx_events[0].pos[2] == 200 && b->fx_events[0].normal[0] == 0.0f &&
                  b->fx_events[0].normal[1] == 0.6f && b->fx_events[0].normal[2] == 0.8f &&
                  b->camera_pos[2] == 100 * a->camera_pos[1];
        // 右手核心的前方是 +Z，UE 模式下对应 +X。分别把前向量旋转到世界坐标再换轴对照，这比直接比较两端四元数的四个数更有意义。
        const auto r = Rotate(a->player_quaternions + 4, {0, 0, 1});
        const auto l = Rotate(b->player_quaternions + 4, {1, 0, 0});
        const auto left_side = Rotate(b->player_quaternions + 4, {0, 1, 0});
        float norm = 0;
        for (std::size_t i = 4; i < 8; ++i) {
            norm += b->player_quaternions[i] * b->player_quaternions[i];
        }
        error = std::abs(std::sqrt(norm) - 1.0f);
        passed &= std::abs(r.z - l.x) < 1.0e-5f && std::abs(r.x - l.y) < 1.0e-5f &&
                  std::abs(r.y - l.z) < 1.0e-5f &&
                  std::abs(l.x * left_side.x + l.y * left_side.y + l.z * left_side.z) < 1.0e-5f &&
                  error < 1.0e-5f;
        ++packet.server_tick;
        packet.projectiles[0].pos[2] = 10.0f;
        sim_client_ingest_snapshot(lh.get(), &packet);
        passed &= b->projectile_positions[0] == 300.0f &&
                  sim_client_tick_and_interpolate(lh.get(), 0, nullptr) == b &&
                  b->projectile_positions[0] == 1000.0f;
    }
    std::printf("UE coordinates x100, quaternion norm error %.9f, rotated basis and normals, allocations %zu\n",
                error, TrackedAllocations());
    return Report("C99 SoA lifetime and coordinate mapping", passed && TrackedAllocations() == 0);
}

// 比较浮点值的二进制位，供热重载验收使用。目测位置相近不足以说明两个运行时后续能完全一致地重放。
bool SameFloat(float a, float b) {
    return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b);
}

// 先核对帧号和各数组有效长度，再逐项比较两个运行时的输出。各自数据在内存中的地址本来就不同，所以这里检查的是内容。
bool SameView(const SimRenderView& a, const SimRenderView& b) {
    if (a.local_pred_tick != b.local_pred_tick || a.remote_interp_tick != b.remote_interp_tick ||
        a.active_player_count != b.active_player_count || a.active_projectile_count != b.active_projectile_count ||
        a.building_count != b.building_count || a.rollback_count != b.rollback_count ||
        a.last_replayed_ticks != b.last_replayed_ticks || a.last_ack_tick != b.last_ack_tick ||
        a.last_rollback_changed_buildings != b.last_rollback_changed_buildings ||
        a.submitted_input_count != b.submitted_input_count ||
        a.fx_event_count != b.fx_event_count || a.destruction_diff_count != b.destruction_diff_count ||
        !SameFloat(a.remote_interp_alpha, b.remote_interp_alpha) ||
        !SameFloat(a.last_position_error_squared, b.last_position_error_squared)) {
        return false;
    }
    bool same = true;
    for (std::size_t i = 0; i < a.active_player_count; ++i) {
        same &= a.player_slot_ids[i] == b.player_slot_ids[i] && a.player_stances[i] == b.player_stances[i] &&
                a.player_anim_ids[i] == b.player_anim_ids[i] && a.player_health[i] == b.player_health[i];
        for (std::size_t j = 0; j < 3; ++j) {
            same &= SameFloat(a.player_positions[3 * i + j], b.player_positions[3 * i + j]);
        }
        for (std::size_t j = 0; j < 4; ++j) {
            same &= SameFloat(a.player_quaternions[4 * i + j], b.player_quaternions[4 * i + j]);
        }
    }
    for (std::size_t i = 0; i < a.building_count; ++i) {
        same &= a.building_alive_masks[i] == b.building_alive_masks[i];
    }
    for (std::size_t i = 0; i < a.destruction_diff_count; ++i) {
        const auto& x = a.destruction_diffs[i];
        const auto& y = b.destruction_diffs[i];
        same &= x.building_id == y.building_id && x.newly_collapsed_count == y.newly_collapsed_count &&
                x.prev_alive_mask == y.prev_alive_mask && x.new_alive_mask == y.new_alive_mask &&
                x.collapsed_piece_mask == y.collapsed_piece_mask;
    }
    for (std::size_t i = 0; i < a.fx_event_count; ++i) {
        const auto& x = a.fx_events[i];
        const auto& y = b.fx_events[i];
        same &= x.fx_type == y.fx_type && x.hit_zone == y.hit_zone && x.shooter_slot == y.shooter_slot &&
                x.target_slot == y.target_slot && a.fx_damage[i] == b.fx_damage[i] &&
                a.fx_rewind_ticks[i] == b.fx_rewind_ticks[i];
        for (std::size_t j = 0; j < 3; ++j) {
            same &= SameFloat(x.pos[j], y.pos[j]) && SameFloat(x.normal[j], y.normal[j]);
        }
    }
    // 即使两份快照暂时画得一样，恢复时丢了按键或观察时间也会影响后续服务器结果，因此连本步送出的输入都逐字段核对。
    for (std::size_t i = 0; i < a.submitted_input_count; ++i) {
        const auto& x = a.submitted_inputs[i];
        const auto& y = b.submitted_inputs[i];
        same &= x.client_tick == y.client_tick && x.view_interp_tick == y.view_interp_tick &&
                x.yaw_q16 == y.yaw_q16 && x.pitch_q16 == y.pitch_q16 &&
                x.move_forward_q7 == y.move_forward_q7 && x.move_right_q7 == y.move_right_q7 &&
                x.button_mask == y.button_mask && x.view_interp_alpha_q8 == y.view_interp_alpha_q8;
    }
    for (std::size_t i = 0; i < 3 * a.active_projectile_count; ++i) {
        same &= SameFloat(a.projectile_positions[i], b.projectile_positions[i]) &&
                SameFloat(a.projectile_prev_pos[i], b.projectile_prev_pos[i]);
    }
    for (std::size_t i = 0; i < 3; ++i) {
        same &= SameFloat(a.camera_pos[i], b.camera_pos[i]);
    }
    return same;
}

// 把运行中的状态保存成字节，再恢复到新建实例。给恢复前后的对照实例继续送输入，比较 300 个固定步的结果。
bool CheckReload() {
    sim::SimWorld authority({.spawn_pos = {-4, 0.1f, 0}, .test_scene = true});
    authority.SetCharacterState(1, {.position = {5, 0.1f, 13}});
    auto original = MakeClient();
    auto restored = MakeClient();
    if (!original || !restored) {
        return Report("Hot reload", false);
    }
    std::vector<std::byte> bytes(sim_client_serialize_size(original.get()));
    std::array<SimWorldSnapshot, 7> packets{};
    sim::SimWorld::PlayerInputs commands{};
    bool passed = true;
    bool reloaded = false;
    std::size_t identical = 0;
    {
        const AllocationWindow track;
        for (std::uint32_t tick = 1; tick <= 355; ++tick) {
            const SimInputCmd input{
                .yaw_q16 = std::uint16_t(tick > 150 ? 49152 : 0),
                .move_forward_q7 = std::int8_t(tick > 1 ? 127 : 0),
                .button_mask = std::uint16_t(tick % 96 == 0 ? SIM_BTN_JUMP : 0)
            };
            // 第 55 步保存时刻还余半个物理步，下一次只给 0.75 步的时间。正确恢复累积量后合计 1.25 步，恰好能提交一条输入。
            const float dt = tick == 56 ? 0.75f * kDt : kDt;
            const auto* a = sim_client_tick_and_interpolate(original.get(), dt, &input);
            if (reloaded) {
                const auto* b = sim_client_tick_and_interpolate(restored.get(), dt, &input);
                const bool same = SameView(*a, *b);
                passed &= same;
                identical += same && a->submitted_input_count == 1;
            }
            if (a->submitted_input_count != 1) {
                passed = false;
                break;
            }
            commands[0] = a->submitted_inputs[0];
            commands[1].yaw_q16 = std::uint16_t(tick * 731);
            commands[1].move_right_q7 = tick % 100 < 50 ? 60 : -60;
            commands[1].button_mask = tick % 53 == 0 ? SIM_BTN_FIRE_PRIMARY : 0;
            authority.StepServer(commands);
            if (tick == 75) {
                auto pushed = authority.GetCharacterState(0);
                pushed.position.x += 0.5f;
                authority.SetCharacterState(0, pushed);
            }
            authority.WriteSnapshot(packets[tick % packets.size()], tick);
            const auto deliver = tick == 1 ? 1 : tick > packets.size() ? tick - 6 : 0;
            if (deliver != 0) {
                const auto* packet = &packets[deliver % packets.size()];
                sim_client_ingest_snapshot(original.get(), packet);
                if (reloaded) {
                    sim_client_ingest_snapshot(restored.get(), packet);
                }
            }
            if (tick == 55) {
                // 捕获非零渲染余量与未消费的按键边沿，随后继续真实的 300 个固定帧。
                const SimInputCmd press{.button_mask = SIM_BTN_JUMP};
                static_cast<void>(sim_client_tick_and_interpolate(original.get(), 0.5f * kDt, &press));
                passed &= sim_client_serialize_memory(original.get(), bytes.data(), bytes.size());
                bytes.back() ^= std::byte{1};
                // 末字节翻转一位应被拒绝。下一行再次翻转同一位以恢复原内容，随后要能成功载入，继续与原实例对照。
                passed &= !sim_client_deserialize_memory(restored.get(), bytes.data(), bytes.size());
                bytes.back() ^= std::byte{1};
                reloaded = sim_client_deserialize_memory(restored.get(), bytes.data(), bytes.size());
                passed &= reloaded;
            }
        }
    }
    std::printf("Hot reload %zu bytes, %zu bit-identical subsequent ticks, allocations %zu\n",
                bytes.size(), identical, TrackedAllocations());
    return Report("Hot reload into a fresh runtime", passed && reloaded && identical == 300 && TrackedAllocations() == 0);
}

// 在内存中按 SMAP 文件顺序写测试地图，让满容量建筑和最高位部件都有固定样本，运行用例时无需另找关卡文件。
std::vector<std::byte> MakeMap() {
    std::vector<std::byte> bytes;
    const auto write = [&](std::uint64_t value, std::size_t size) {
        for (std::size_t i = 0; i < size; ++i) {
            bytes.push_back(std::byte(std::uint8_t(value >> (8 * i))));
        }
    };
    const auto floats = [&](std::initializer_list<float> values) {
        for (const auto value : values) {
            write(std::bit_cast<std::uint32_t>(value), 4);
        }
    };
    // 先拼出头部并暂留 8 字节 CRC，再写地图负载。最后只对第 16 字节起的负载求 CRC，回填头部腾出的位置。
    write(0x50414D53, 4);
    write(1, 4);
    write(0, 8);
    write(1, 2);
    write(sim::kMaxBuildings, 2);
    write(1, 1);
    floats({0, 1, 6});
    write(8, 1);
    for (float x : {-0.5f, 0.5f}) {
        for (float y : {-1.0f, 1.0f}) {
            for (float z : {-0.5f, 0.5f}) {
                floats({x, y, z});
            }
        }
    }
    for (std::size_t building = 0; building < sim::kMaxBuildings; ++building) {
        write(64, 1);
        write(1, 8);
        for (std::size_t piece = 0; piece < 64; ++piece) {
            // 本例刻意规定 0 号构件直接支撑 1 到 63 号构件。移除 0 号应导致全部 64 位一起清零，可检验最高位也参与统计。
            write(piece == 0 ? UINT64_MAX - 1 : 0, 8);
        }
        for (std::size_t piece = 0; piece < 64; ++piece) {
            write(0, 1);
            floats({40.0f + 1.25f * float(piece), 1, 6.0f + 6.0f * float(building), 0.45f, 1, 0.5f, 0});
        }
    }
    std::uint64_t crc = 0;
    for (const auto byte : std::span(bytes).subspan(16)) {
        crc ^= std::uint64_t(std::to_integer<unsigned>(byte)) << 56;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc << 1) ^ ((crc >> 63) != 0 ? UINT64_C(0x42F0E1EBA9EA3693) : 0);
        }
    }
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[8 + i] = std::byte(std::uint8_t(crc >> (i * 8)));
    }
    return bytes;
}

// 同一份字节分别给服务端世界和 C 接口客户端读取，核对 CRC；随后改动文件末字节，检查有损内容能否被拒绝。
bool CheckMap() {
    auto map = MakeMap();
    sim::SimWorld world({}, map);
    const Runtime client(sim_client_create_with_map(0, SIM_COORD_RH_YUP_METERS, map.data(), map.size()),
                         &sim_client_destroy);
    bool passed = client && sim_client_get_map_crc64(client.get()) == world.GetMapCRC64() &&
                  world.BuildingCount() == sim::kMaxBuildings && world.GetBuildingMasks()[0] == UINT64_MAX;
    map.back() ^= std::byte{1};
    const Runtime invalid(sim_client_create_with_map(0, SIM_COORD_RH_YUP_METERS, map.data(), map.size()),
                          &sim_client_destroy);
    passed &= !invalid;
    bool hit_hull = false;
    bool all_64 = false;
    sim::SimWorld::PlayerInputs cmd{};
    cmd[0].button_mask = SIM_BTN_FIRE_PRIMARY;
    cmd[1].button_mask = SIM_BTN_FIRE_EXPLOSIVE;
    world.SetCharacterState(1, {.position = {40.0f, 0.1f, 2.0f}});
    {
        const AllocationWindow track;
        for (int tick = 0; tick < 8; ++tick) {
            world.StepServer(cmd);
            for (const auto& fx : world.BallisticEvents()) {
                hit_hull |= fx.fx.shooter_slot == 0 && fx.fx.fx_type == SIM_FX_IMPACT_WORLD &&
                            std::abs(fx.fx.pos[2] - 5.5f) < 0.01f;
            }
            for (const auto& diff : world.DestructionDiffs()) {
                all_64 |= diff.prev_alive_mask == UINT64_MAX && diff.collapsed_piece_mask == UINT64_MAX &&
                          diff.new_alive_mask == 0 && diff.newly_collapsed_count == 64;
            }
        }
        sim::BuildingMasks full{};
        full.fill(UINT64_MAX);
        for (std::size_t round = 0; round < 32; ++round) {
            auto partial = full;
            partial[round % sim::kMaxBuildings] = 0;
            // 同一次更新中清空一栋楼，再仅移除另一栋楼的最高位构件。循环恢复检验能否反复使用碰撞体且不波及无关建筑。
            partial[(round + 3) % sim::kMaxBuildings] &= ~(UINT64_C(1) << 63);
            world.ApplyBuildingMasks(partial);
            passed &= world.GetBuildingMasks() == partial;
            world.ApplyBuildingMasks(full);
        }
        passed &= world.GetBuildingMasks() == full;
    }
    std::printf("SMAP %zu buildings x 64 pieces, resumed 32 mask cycles, allocations %zu\n",
                world.BuildingCount(), TrackedAllocations());
    return Report("SMAP CRC, static convex hull, bit 63 and full map reuse",
                  passed && hit_hull && all_64 && TrackedAllocations() == 0);
}

} // namespace

// 把语言边界和游戏行为放在同组验收。核心内部算对建筑状态后，还要确认 C 调用方能读出相同结果。
int VerifyDestructionAndFfi() {
    const bool c99 = Report("Strict C99 caller", sim_ffi_c99_smoke());
    const bool gatehouse = CheckGatehouse();
    const bool rollback = CheckMaskRollback();
    const bool coordinates = CheckCoordinates();
    const bool reload = CheckReload();
    const bool map = CheckMap();
    return c99 && gatehouse && rollback && coordinates && reload && map ? 0 : 1;
}
