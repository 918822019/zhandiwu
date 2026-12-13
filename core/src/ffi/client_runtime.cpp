#include "client_runtime.hpp"
#include "coord_export.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

using namespace sim::ffi;

namespace {

constexpr auto kStep = sim::SimWorld::kFixedDeltaTime;
// 一次点击可能比一个模拟步还短，先把这些按钮记下来，等下一步再用。
constexpr std::uint16_t kPulseButtons = SIM_BTN_JUMP | SIM_BTN_FIRE_PRIMARY | SIM_BTN_FIRE_EXPLOSIVE |
    SIM_BTN_SLIDE | SIM_BTN_SQUAD_SWAP | SIM_BTN_RELOAD | SIM_BTN_DEPLOY_CONFIRM;
// 确认时一起记住当时的部署模式和复活点，避免下一帧的选择改变这次点击。
constexpr std::uint16_t kDeployChoice = SIM_BTN_MANUAL_DEPLOY | SIM_BTN_SPAWN_POINT_MASK;
// 选装备和确认部署共用最高三位。单独选装备时必须连同这三位一起记录和清空。
constexpr std::uint16_t kWeaponChoice = SIM_BTN_SELECT_WEAPON | SIM_BTN_WEAPON_MASK | SIM_BTN_WEAPON_HIGH_MASK;

// 默认世界已激活槽 0。如果宿主指定其他本地槽，就把活动身份移过去，让预测器从真正要控制的角色读取初值。
sim::SimWorld& ActivateLocal(sim::SimWorld& world, std::uint8_t local_slot) {
    if (local_slot != 0) {
        auto local = world.GetCharacterState(local_slot);
        local.active = true;
        world.SetCharacterState(0, {.active = false});
        world.SetCharacterState(local_slot, local);
    }
    return world;
}

// 网络快照用 32 位帧号，本地历史用 64 位。取与参考帧相邻的有符号差值，才能跨过 32 位计数从最大值回到零的边界。
std::uint64_t ExpandTick(std::uint32_t wire, std::uint64_t reference) {
    // 例如参考帧低 32 位是 0xFFFFFFFE，收到的低位是 1。有符号差值是 +3，扩展后对应第 4294967297 步（参考帧为 4294967294 时）。
    // 这个算法按最邻近的前后帧解释编号，适用于两次比较的真实间隔小于半个 32 位计数周期。
    const auto difference = std::int64_t(std::int32_t(wire - std::uint32_t(reference)));
    if (difference < 0) {
        return reference - std::min(reference, std::uint64_t(-difference));
    }
    return reference + std::uint64_t(difference);
}

bool IsValidTactical(const SimTacticalSnapshot& snapshot, const sim::SimWorld& world) {
    const auto& state = snapshot.local;
    // 先检查目录下标，再按这件装备的容量检查弹药；不同装备的上限不一定相同。
    return snapshot.hud.flag_count <= SIM_MAX_FLAGS &&
           state.weapon < world.WeaponCount() && state.ammo <= world.WeaponAt(state.weapon).ammo &&
           state.fire_cooldown <= 600 && state.raise_ticks <= 60 && state.reload_ticks <= 600 &&
           state.stance <= SIM_STANCE_VAULT && state.vault_ticks <= 18 &&
           state.slide_ticks <= 24 && state.slide_cooldown <= 45 &&
           IsFinite(ReadXYZ(state.slide_dir)) && IsFinite(ReadXYZ(state.vault_start)) &&
           IsFinite(ReadXYZ(state.vault_end));
}

// 快照只发送本次可见的角色。例如列表第 2 项可能是槽 17，必须按 slot_id 分发。
// 本机只借用一条记录做预测对账，其余角色展开到定长数组，等画面更新时按槽号插值。
bool SplitPlayers(const SimWorldSnapshot& snapshot, std::uint8_t target_slot,
                  const SimPlayerSnapshot*& local, sim::WorldSnapshot& remote) {
    static_assert(SIM_MAX_PLAYERS <= std::numeric_limits<std::uint64_t>::digits);
    std::uint64_t seen_slots = 0;
    for (std::size_t index = 0; index < snapshot.player_count; ++index) {
        const auto& player = snapshot.players[index];
        if (player.slot_id >= SIM_MAX_PLAYERS || player.active > 1 || player.stance > 1 ||
            player.health > 100 || player.anim_id >= std::uint8_t(sim::AnimId::TacticalCount) ||
            player.ground_status > std::uint8_t(sim::GroundStatus::InAir) ||
            !IsFinite(ReadXYZ(player.pos)) || !IsFinite(ReadXYZ(player.vel))) {
            return false;
        }
        // seen_slots 是本快照内已出现角色的位图。先检查槽号小于 64，才可安全地移位；同一槽出现两次时整份快照被拒绝。
        const auto bit = UINT64_C(1) << player.slot_id;
        if ((seen_slots & bit) != 0) {
            return false;
        }
        seen_slots |= bit;
        if (player.slot_id == target_slot) {
            local = &player;
        } else {
            remote.players[player.slot_id] = {ReadXYZ(player.pos), player.yaw_q16, player.health,
                player.active != 0 && player.health != 0, player.stance != 0, player.pitch_q16, player.anim_id};
        }
    }
    return true;
}

} // namespace

// 首次连上服务器和单机重开都要丢弃旧局历史，两个画面选项由玩家决定，跨局保留。
void ClientData::ResetHistory() {
    const bool keep_smoothing = smooth;
    const bool keep_interpolation = interpolate;
    *this = {};
    smooth = keep_smoothing;
    interpolate = keep_interpolation;
}

// 远端有 32 格环形历史。第 1 步和第 33 步都会用第 1 格，所以除了记录哪格用过，还要核对完整步号。
void ClientData::QueueEffects(const SimWorldSnapshot& snapshot, std::uint64_t tick) {
    static_assert(sim::kRemoteSnapRingSize <= std::numeric_limits<std::uint32_t>::digits);
    if (latest_tick - tick >= sim::kRemoteSnapRingSize) return;
    const auto slot = tick % sim::kRemoteSnapRingSize;
    const auto bit = UINT32_C(1) << slot;
    if ((fx_packet_mask & bit) && fx_packet_ticks[slot] == tick) return;
    fx_packet_mask |= bit;
    fx_packet_ticks[slot] = tick;
    // 两次画面之间若收到太多事件，队列满后只丢弃多出的瞬时特效，生命值等持续状态仍从快照读取。
    for (std::size_t index = 0; index < snapshot.fx_event_count && pending_fx_count < pending_fx.size(); ++index) {
        const auto& fx = snapshot.fx_events[index];
        if (IsFinite(ReadXYZ(fx.event.pos)) && IsFinite(ReadXYZ(fx.event.normal))) {
            pending_fx[pending_fx_count++] = fx;
        }
    }
}

RenderStorage::RenderStorage() {
    view.player_slot_ids = player_slot.data();
    view.player_positions = player_pos.data();
    view.player_quaternions = player_quat.data();
    view.player_anim_ids = anim.data();
    view.player_stances = stance.data();
    view.player_health = health.data();
    view.projectile_positions = projectile_pos.data();
    view.projectile_prev_pos = projectile_prev.data();
    view.destruction_diffs = diffs.data();
    view.fx_events = fx.data();
    view.building_alive_masks = masks.data();
    view.fx_damage = fx_damage.data();
    view.fx_rewind_ticks = fx_rewind.data();
    view.submitted_inputs = commands.data();
}

// 只为本帧可见角色追加一行。各属性数组共享同一紧凑下标，另存 slot 才能跨帧认出同一玩家。
void RenderStorage::PushPlayer(std::uint8_t slot, const sim::RemotePlayerState& player, SimCoordSystem coords) {
    const auto index = view.active_player_count++;
    player_slot[index] = slot;
    stance[index] = player.crouched;
    health[index] = player.health;
    anim[index] = player.anim_id;
    ExportXYZ(player_pos.data() + 3 * index, player.position, coords);
    ExportQuaternion(player_quat.data() + 4 * index, player.yaw_q16, player.pitch_q16, coords);
}

void RenderStorage::WriteProjectiles(const SimWorldSnapshot& snapshot, SimCoordSystem coords) {
    view.active_projectile_count = 0;
    for (std::size_t i = 0; i < snapshot.projectile_count; ++i) {
        const auto& shot = snapshot.projectiles[i];
        const auto pos = ReadXYZ(shot.pos);
        const auto prev = ReadXYZ(shot.prev_pos);
        if (IsFinite(pos) && IsFinite(prev)) {
            const auto index = view.active_projectile_count++;
            ExportXYZ(projectile_pos.data() + index * 3, pos, coords);
            ExportXYZ(projectile_prev.data() + index * 3, prev, coords);
        }
    }
}

void RenderStorage::WriteBuildings(ClientData& data, std::size_t building_count) {
    view.building_count = std::uint32_t(building_count);
    masks = data.latest_masks;
    view.destruction_diff_count = 0;
    for (std::size_t index = 0; index < view.building_count; ++index) {
        // 画面更新间可能已收到多份快照，这里与上次实际画出的建筑比较，一次汇总中间消失的构件。
        const auto old_mask = data.rendered_masks[index];
        const auto new_mask = masks[index];
        const auto collapsed = old_mask & ~new_mask;
        if (collapsed != 0) {
            diffs[view.destruction_diff_count++] = {std::uint16_t(index),
                std::uint16_t(std::popcount(collapsed)), old_mask, new_mask, collapsed};
        }
    }
    data.rendered_masks = masks;
}

void RenderStorage::WriteEffects(ClientData& data, SimCoordSystem coords) {
    // 把两次画面更新之间累积的事件一次交给宿主，再清空待发数量，避免同一次特效在下一帧重复播放。
    view.fx_event_count = data.pending_fx_count;
    for (std::size_t index = 0; index < data.pending_fx_count; ++index) {
        const auto& packet = data.pending_fx[index];
        auto& event = fx[index];
        event = packet.event;
        ExportXYZ(event.pos, ReadXYZ(packet.event.pos), coords);
        ExportXYZ(event.normal, ReadXYZ(packet.event.normal), coords, false);
        fx_damage[index] = packet.damage;
        fx_rewind[index] = packet.rewind_ticks;
    }
    data.pending_fx_count = 0;
}

// 创建可能因地图损坏或内存不足而失败。把异常留在 C++ 这一侧，宿主收到空指针即可处理。
SimClientRuntime* SimClientRuntime::Create(std::uint8_t slot, SimCoordSystem coords, const void* map, std::size_t size) {
    if (slot >= SIM_MAX_PLAYERS || (coords != SIM_COORD_RH_YUP_METERS && coords != SIM_COORD_LH_ZUP_CENTIMETERS) ||
        (map == nullptr && size != 0)) {
        return nullptr;
    }
    try {
        return new SimClientRuntime(slot, coords, {static_cast<const std::byte*>(map), size});
    } catch (...) {
        return nullptr;
    }
}

// 先建立用于预测的世界并激活本机槽，再用这个世界构造预测器。初始显示掩码也取自同一张地图，避免第一帧误报墙体变化。
SimClientRuntime::SimClientRuntime(std::uint8_t slot, SimCoordSystem system, std::span<const std::byte> map)
    : world({.test_scene = true}, map), predictor(ActivateLocal(world, slot), slot),
      vault_hint(map), local_slot(slot), coords(system) {
    data.latest_masks = data.rendered_masks = world.GetBuildingMasks();
}

// 每画一帧，先取服务端快照，再预测本机输入，最后把结果写进宿主可读的视图。
const SimRenderView* SimClientRuntime::TickAndInterpolate(float dt, const SimInputCmd* input) {
    // 未完成联网初始化时跳过预测，仍允许宿主取得渲染视图。正常情况下把每个固定步实际生成的指令按顺序交给连接。
    if (PollNetwork()) {
        Advance(dt, input);
        if (network.send_input) {
            for (std::uint32_t i = 0; i < render.view.submitted_input_count; ++i) {
                network.send_input(network.user, &render.commands[i]);
            }
        }
    } else {
        render.view.submitted_input_count = 0;
    }
    Publish();
    return &render.view;
}

// 接收快照。握手完成后，网络回调借给我们的数据要在下一次轮询前读完。
bool SimClientRuntime::PollNetwork() {
    if (!network.poll) return true;
    SimClientNetFrame frame{UINT8_MAX, nullptr, nullptr};
    network_state = network.poll(network.user, &frame);
    if (network_state != SIM_NET_CONNECTED || frame.assigned_slot >= SIM_MAX_PLAYERS) return false;
    // 连接完成后，以服务端分配的槽号和初始建筑状态作为预测起点；这一步只在此连接首次就绪时进行。
    if (!network_initialized) {
        if (!frame.initial_masks) return false;
        sim::BuildingMasks masks{};
        std::copy_n(frame.initial_masks, world.BuildingCount(), masks.begin());
        if (!world.CanApplyBuildingMasks(masks)) return false;
        world.ApplyBuildingMasks(masks);
        if (local_slot != frame.assigned_slot) {
            world.SetCharacterState(local_slot, {.active = false});
            local_slot = frame.assigned_slot;
        }
        auto spawn = world.GetCharacterState(local_slot);
        spawn.active = true;
        spawn.tick = 0;
        world.SetCharacterState(local_slot, spawn);
        predictor.StartSession(local_slot);
        data.ResetHistory();
        data.latest_masks = data.rendered_masks = masks;
        network_initialized = true;
    }
    if (frame.latest && (!data.received || frame.latest->server_tick != data.latest.server_tick)) {
        const auto* tactical = tactical_fetch ? tactical_fetch(network.user) : nullptr;
        // 基础位置和附加的战术信息是一对。如果两个回调给出不同步号，不能用上一帧的弹药、姿态去解释这一帧的角色。
        if (tactical && tactical->base.server_tick != frame.latest->server_tick) return false;
        Ingest(*frame.latest, tactical);
    }
    return true;
}

bool SimClientRuntime::Ingest(const SimWorldSnapshot& snapshot, const SimTacticalSnapshot* tactical) {
    // 先检查计数，再读取数组。整份快照通过校验后才改变世界，避免一半是旧状态、一半是新状态。
    if (snapshot.player_count > SIM_MAX_PLAYERS || snapshot.building_count != world.BuildingCount() ||
        snapshot.projectile_count > SIM_MAX_PROJECTILES || snapshot.fx_event_count > SIM_MAX_FX_EVENTS ||
        (snapshot.map_crc64 != 0 && snapshot.map_crc64 != world.GetMapCRC64())) {
        return false;
    }
    sim::BuildingMasks masks{};
    std::copy_n(snapshot.building_alive_masks, snapshot.building_count, masks.begin());
    if (masks != data.latest_masks && !world.CanApplyBuildingMasks(masks)) return false;
    const auto tick = data.received ? ExpandTick(snapshot.server_tick, data.latest_tick) : snapshot.server_tick;
    const auto target_slot = tactical ? tactical->hud.local_slot_id : local_slot;
    if (target_slot >= SIM_MAX_PLAYERS || (tactical && data.tactical && tick <= data.tactical_tick)) return false;
    if (tactical && !IsValidTactical(*tactical, world)) return false;

    sim::WorldSnapshot remote{.server_tick = tick};
    const SimPlayerSnapshot* local = nullptr;
    if (!SplitPlayers(snapshot, target_slot, local, remote) || (tactical && !local)) return false;

    // 初次进入战术模式或切换队员时重新设定预测起点。清空暂存按键，避免在上一名角色上按的动作被派给新角色。
    if (tactical && (!data.tactical || target_slot != local_slot)) {
        world.EnableTacticalGameplay();
        world.ApplyBuildingMasks(masks);
        const auto anchor = ExpandTick(snapshot.ack_client_tick_for_receiver, tick);
        predictor.SwitchSlot(target_slot, ReadLocalState(*local, tactical, anchor));
        local_slot = target_slot;
        data.latched_buttons = 0;
        data.last_error_squared = 0;
        data.last_replayed_ticks = 0;
        data.last_mask_change = false;
        data.last_ack_tick = snapshot.ack_client_tick_for_receiver;
    }
    if (tactical) {
        data.tactical = true;
        data.hud = tactical->hud;
        data.tactical_tick = tick;
    }
    data.remotes.PushSnapshot(remote);
    // 插值历史可接纳晚到的普通快照来补空档。这里单独记录最新快照，确保已显示的建筑与轨迹不会因为旧包到达而倒退。
    if (!data.received || tick > data.latest_tick) {
        data.received = true;
        data.latest_tick = tick;
        data.latest = snapshot;
        data.latest_masks = masks;
    }
    data.QueueEffects(snapshot, tick);

    if (local != nullptr && snapshot.ack_client_tick_for_receiver != 0 && (!data.tactical || tactical)) {
        // server_tick 服务于所有接收者；本机输入确认号要围绕本机预测帧展开。两条时间轴即使都以 60 Hz 运行，也可以有不同起点。
        const auto ack = ExpandTick(snapshot.ack_client_tick_for_receiver, predictor.GetState().tick);
        // 例如本机已算到第 12 步，服务端确认第 10 步。若结果有偏差，就从确认状态重演第 11、12 步。
        const auto reconciliation = predictor.Reconcile(ReadLocalState(*local, tactical, ack), masks);
        if (reconciliation.accepted) {
            data.last_ack_tick = snapshot.ack_client_tick_for_receiver;
            data.last_error_squared = reconciliation.position_error_squared;
        }
        if (reconciliation.rolled_back) {
            ++data.rollback_count;
            data.last_replayed_ticks = std::uint32_t(reconciliation.replayed_ticks);
            data.last_mask_change = reconciliation.building_mask_changed;
        }
    }
    return true;
}

// 固定步长预测与画面输出。确定性要求相同起点和相同指令序列能重演相同结果，物理步长不能跟着帧率改变。
void SimClientRuntime::Advance(float dt, const SimInputCmd* latest_local_cmd) {
    // 一次卡顿 0.5 秒时这里只接收 0.25 秒来补步，避免下一次渲染长时间忙于追帧。传入无穷、非数或负值都不会增加时间余额。
    dt = std::isfinite(dt) ? std::clamp(dt, 0.0f, 0.25f) : 0.0f;
    predictor.DecayVisualError(dt);
    SimInputCmd input = latest_local_cmd != nullptr ? *latest_local_cmd : SimInputCmd{};
    // 一张画面可能补算多步。只有松开再按才产生下一次点击，尚未发出的选择仍可更新。
    const bool confirm = (input.button_mask & SIM_BTN_DEPLOY_CONFIRM) != 0;
    if (confirm && deploy_confirm_down && !(data.latched_buttons & SIM_BTN_DEPLOY_CONFIRM)) {
        input.button_mask &= std::uint16_t(~(SIM_BTN_DEPLOY_CONFIRM | kWeaponChoice));
    }
    deploy_confirm_down = confirm;
    if (input.button_mask & SIM_BTN_SELECT_WEAPON) {
        // 一条指令只能带一个高三位编号。若本步还要确认部署，保留出生点，只更新装备的低两位。
        const auto choice = ((input.button_mask | data.latched_buttons) & SIM_BTN_DEPLOY_CONFIRM)
            ? (SIM_BTN_SELECT_WEAPON | SIM_BTN_WEAPON_MASK) : kWeaponChoice;
        data.latched_buttons = (data.latched_buttons & ~choice) | (input.button_mask & choice);
    }
    if (input.button_mask & SIM_BTN_DEPLOY_CONFIRM) {
        // 同一步前点了两次，以最后一次为准。先清旧编号，才能选回编号为 0 的大本营。
        data.latched_buttons = (data.latched_buttons & ~kDeployChoice) | (input.button_mask & kDeployChoice);
    }
    // 例如这一画面采到了跳跃，时间余额却不够一步。即使下一画面按键已松开，暂存的这次跳跃仍能交给下一条固定步指令。
    data.latched_buttons |= input.button_mask & kPulseButtons;
    // 物理步长固定为 1/60 秒。把距上次画面的秒数加到余额，够一步就消费一步，余数留给下一帧。
    // 比如每次渲染间隔 1/120 秒，通常两次画面才够一步；间隔较长时则会在同一次调用内连续推进。
    data.accumulator += dt;
    render.view.submitted_input_count = 0;
    while (data.accumulator >= kStep && render.view.submitted_input_count < render.commands.size()) {
        auto& command = render.commands[render.view.submitted_input_count++];
        command = input;
        command.client_tick = predictor.GetState().tick + 1;
        // 把上一次真正显示的远端时间随输入记录下来，服务端才知道本机做出操作时看见的是哪个时刻。
        command.view_interp_tick = data.displayed_tick;
        command.view_interp_alpha_q8 = data.displayed_alpha;
        // 用点击时的选择完整替换当前选择，直接合并两个编号可能会得到第三个复活点。
        if (data.latched_buttons & SIM_BTN_DEPLOY_CONFIRM) {
            command.button_mask &= std::uint16_t(~kDeployChoice);
        }
        if (data.latched_buttons & SIM_BTN_SELECT_WEAPON) {
            command.button_mask &= std::uint16_t(~kWeaponChoice);
        }
        command.button_mask |= data.latched_buttons;
        data.latched_buttons = 0;
        static_cast<void>(predictor.Predict(command));
        // 本地单机模式也显式区分预测和裁决。先预测，再在同一进程内推进另一份权威世界并接收它的快照。
        if (local_match.Running()) {
            SimTacticalSnapshot snapshot{};
            local_match.Step(command, snapshot);
            Ingest(snapshot.base, &snapshot);
        }
        // 一帧补多步时，选装备、部署等点击只发一次。否则清掉高三位后，第 4 号会被误读成第 0 号。
        input.button_mask &= std::uint16_t(~(SIM_BTN_JUMP | SIM_BTN_SLIDE | SIM_BTN_SQUAD_SWAP |
                                            SIM_BTN_DEPLOY_CONFIRM | kWeaponChoice));
        data.accumulator -= kStep;
    }
    data.remotes.Advance(dt);
}

void SimClientRuntime::Publish() {
    // 本机用前后两个预测位置和剩余时间得到显示位置，远端从略微滞后的快照历史采样；最后才转成宿主坐标。
    const auto remote = data.remotes.GetView(data.interpolate);
    data.displayed_tick = remote.InputTick();
    data.displayed_alpha = remote.InputAlphaQ8();
    auto& view = render.view;
    view.remote_interp_tick = std::uint32_t(data.displayed_tick);
    view.remote_interp_alpha = remote.InputFraction();
    const auto& local = predictor.GetState();
    const auto position = predictor.GetRenderPosition(data.accumulator / kStep, data.smooth);
    ExportXYZ(view.camera_pos, position, coords);
    view.local_pred_tick = std::uint32_t(local.tick);
    view.active_player_count = 0;
    for (std::size_t slot = 0; slot < SIM_MAX_PLAYERS; ++slot) {
        // 同一张画面里，本机角色用预测位置，其他人按快照历史采样。最后只把活动角色写进紧凑显示数组。
        const auto player = slot == local_slot
            ? sim::RemotePlayerState{position, local.yaw_q16, local.health, local.active && local.health != 0,
                                     local.crouched, local.pitch_q16, std::uint16_t(sim::PlayerAnimation(local))}
            : remote.Sample(slot);
        if (player.active) {
            render.PushPlayer(std::uint8_t(slot), player, coords);
        }
    }

    render.WriteProjectiles(data.latest, coords);
    render.WriteBuildings(data, world.BuildingCount());
    render.WriteEffects(data, coords);
    view.rollback_count = data.rollback_count;
    view.last_ack_tick = data.last_ack_tick;
    view.last_replayed_ticks = data.last_replayed_ticks;
    view.last_position_error_squared = data.last_error_squared;
    view.last_rollback_changed_buildings = data.last_mask_change;
}

// 两个开关各管一条显示路径：本机回滚偏移的平滑，以及其他角色在两份快照间的插值。开关不改变固定步长。
void SimClientRuntime::SetRenderOptions(bool smoothing, bool interpolation) {
    data.smooth = smoothing;
    data.interpolate = interpolation;
}

bool SimClientRuntime::LoadAnimation(std::span<const std::byte> bytes) {
    return world.LoadAnimationPack(bytes);
}

bool SimClientRuntime::LoadWeapons(std::span<const std::byte> bytes) {
    // 第一条预测指令或服务器进度到来后就不能更换目录，否则回放旧指令会得到不同结果。
    if (predictor.GetState().tick || data.latest_tick) return false;
    // 先在栈上读完并校验，再把同一份目录交给单机裁决和本机预测。坏文件不会覆盖旧目录。
    sim::WeaponCatalog catalog;
    if (!catalog.Load(bytes) || !local_match.SetWeapons(catalog, world)) return false;
    // 已经开局但还没步进时，初始弹药也要和新目录一致。
    predictor.StartSession(local_slot);
    return true;
}

bool SimClientRuntime::GetWeaponInfo(std::uint8_t weapon_id, SimWeaponInfo& out) const {
    // 越界直接报告查询失败，避免让界面把第 0 项当成另一件装备。
    if (weapon_id >= world.WeaponCount()) return false;
    out = world.WeaponAt(weapon_id);
    return true;
}

void SimClientRuntime::GetMapInfo(SimMapInfo& out) const {
    const auto flags = world.MapFlags();
    out = {};
    out.format_version = world.GetMapVersion();
    out.static_count = std::uint16_t(world.MapStaticCount());
    out.building_count = std::uint16_t(world.BuildingCount());
    out.crc64 = world.GetMapCRC64();
    out.flag_count = std::uint8_t(flags.size());
    out.spawn_zone_count = std::uint8_t(world.MapSpawnZones().size());
    out.local_spawn_count = std::uint8_t(world.MapLocalSpawns().size());
    // 核心各存 65 字节，最后一个是结束符。C 接口各留 64 字节，满长标识也要完整保留。
    std::memcpy(out.theme_id, world.MapThemeId(), sizeof(out.theme_id));
    std::memcpy(out.default_mode, world.MapDefaultMode(), sizeof(out.default_mode));
    for (std::size_t i = 0; i < flags.size(); ++i) {
        // 旗点与 SimMatchHudState 一样用模拟米制、Y 朝上。只有画面坐标才跟随 coords。
        ExportXYZ(out.flag_centers[i], flags[i].center, SIM_COORD_RH_YUP_METERS);
        out.flag_radii[i] = flags[i].radius_m;
    }
}

// 只允许尚未收过快照、未联网的 0 号客户端开单机对局。
bool SimClientRuntime::StartLocalMatch(std::span<const std::byte> map, std::span<const std::byte> animation) {
    if (local_slot != 0 || local_match.Running() || network.poll || data.received) return false;
    try {
        return AdoptLocalMatch(local_match.Prepare(map, animation, world));
    } catch (...) {
        return false;
    }
}

// 重开使用客户端保存的地图、动作和装备目录。新局从第 0 步开始，清掉上一局的插值、输入和特效记录，但保留玩家的画面平滑设置。
bool SimClientRuntime::ResetLocalMatch() {
    if (!local_match.Running()) return false;
    try {
        return AdoptLocalMatch(local_match.PrepareRestart());
    } catch (...) {
        return false;
    }
}

// 首次开局与重开都从第 0 步的快照接管角色。重开时先清历史，防止把第 0 步误判成迟到的旧包。
bool SimClientRuntime::AdoptLocalMatch(std::unique_ptr<sim::SimWorld> match) {
    if (!match) return false;
    SimTacticalSnapshot initial{};
    match->WriteTacticalSnapshot(initial, 0, 0);
    const bool restarting = local_match.Running();
    if (restarting) {
        data.ResetHistory();
        // 重开后第一下确认从头判断。
        deploy_confirm_down = false;
        data.rendered_masks = match->GetBuildingMasks();
    }
    if (!Ingest(initial.base, &initial)) return false;
    local_match.Adopt(std::move(match));
    if (restarting) {
        render.view.submitted_input_count = 0;
        Publish();
    }
    return true;
}

bool SimClientRuntime::GetMatchHud(SimMatchHudState& out) const {
    if (!data.tactical) return false;
    out = data.hud;
    const auto& t = predictor.GetState().tactical;
    // 旗点与票数来自最近一次战术快照；本机弹药、姿态等再用本机刚预测的值覆盖，因此一张 HUD 上的数据可以来自两个时刻。
    sim::WriteLocalHud(out, local_slot, t);
    return true;
}

// 把本机预测到的动作倒计时和当前快照中的小队信息整理给界面。倒计时以模拟步计数，UINT8_MAX 表示没有可切换的队友。
void SimClientRuntime::GetUiExtras(SimLocalUiExtras& out) const {
    const auto& local = predictor.GetState();
    out = {};
    out.respawn_ticks = local.respawn_timer_ticks;
    out.slide_ticks = local.tactical.slide_ticks;
    out.slide_cooldown = local.tactical.slide_cooldown;
    out.vault_ticks = local.tactical.vault_ticks;
    out.fire_cooldown = static_cast<uint8_t>(std::min<uint16_t>(local.tactical.fire_cooldown, UINT8_MAX));
    // 先确认在战术模式中，再用当前建筑状态预判，避免已经消失的墙继续显示提示。
    out.can_vault_hint = data.tactical &&
        vault_hint.CanVault(local, world.GetBuildingMasks());

    out.squad_next_slot = NearestSquadmate(data.latest, local_slot, local.position);
    // 往返时间（RTT）为负表示尚无测量结果。单机直接调用本机服务端，按零毫秒显示。
    out.rtt_ms = local_match.Running() ? 0.0f : -1.0f;
    if (owned_link) {
        const auto stats = owned_link->Stats();
        out.rtt_ms = owned_link->RttMs();
        out.rx_kbps = stats.rx_kbps_rolling;
        out.tx_kbps = stats.tx_kbps_rolling;
        out.dropped_packets = static_cast<uint32_t>(std::min<uint64_t>(stats.dropped_sim_packets, UINT32_MAX));
    }
}

// 这里只复制回调表。user 指向的数据仍由宿主维护，必须在核心可能调用 poll 或 send_input 期间保持有效。
bool SimClientRuntime::AttachNetwork(const SimClientNetHooks& hooks, SimClientTacticalFetch fetch) {
    if (!hooks.poll || !hooks.send_input || network.poll) return false;
    network = hooks;
    tactical_fetch = fetch;
    network_state = SIM_NET_CONNECTING;
    return true;
}

// 成功返回后仍需每帧轮询完成握手。运行时拥有这个连接，销毁时一起关闭。
bool SimClientRuntime::ConnectUdp(const char* host, std::uint16_t port, std::uint64_t token) {
    if (!host || !*host || !port || network.poll) return false;
    try {
        auto link = std::make_unique<bf::net::UdpClientLink>(host, port, token, world.GetMapCRC64());
        if (!link->IsOpen()) return false;
        const auto fetch = link->TacticalFetch();
        if (!fetch || !AttachNetwork(link->Hooks(), fetch)) return false;
        owned_link = std::move(link);
        return true;
    } catch (...) {
        return false;
    }
}

// 尚未完成首次握手时本机的最终分配槽号未知。调用者要先判别 UINT8_MAX，再用返回值访问角色数组。
std::uint8_t SimClientRuntime::LocalSlot() const {
    return network.poll && !network_initialized ? UINT8_MAX : local_slot;
}
