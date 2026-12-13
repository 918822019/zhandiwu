// 客户端预测、权威快照对账与输入重演。渲染辅助函数从预测快照计算显示位置。
#include "sim/client_predictor.hpp"

#include <cmath>

namespace sim {
namespace {

// 用位置差的长度平方与平方阈值比较，避免为判断是否超过阈值而开方。
float LengthSquared(Vec3 value) {
    return value.x * value.x + value.y * value.y + value.z * value.z;
}

// 按数值比较时正零与负零相等，非数值不会误判为相同。其余位级确定的结果无需额外容差。
bool SameTacticalState(const SimTacticalState& a, const SimTacticalState& b) {
    for (int axis = 0; axis < 3; ++axis) {
        if (a.slide_dir[axis] != b.slide_dir[axis] || a.vault_start[axis] != b.vault_start[axis] ||
            a.vault_end[axis] != b.vault_end[axis]) return false;
    }
    return a.previous_buttons == b.previous_buttons && a.reload_ticks == b.reload_ticks &&
        a.fire_cooldown == b.fire_cooldown && a.recoil_q16 == b.recoil_q16 &&
        a.stance == b.stance && a.slide_ticks == b.slide_ticks && a.slide_cooldown == b.slide_cooldown &&
        a.vault_ticks == b.vault_ticks && a.weapon == b.weapon && a.ammo == b.ammo &&
        a.raise_ticks == b.raise_ticks && a.crouch_tap_ticks == b.crouch_tap_ticks;
}

} // namespace

// 核心区 · 固定帧预测与历史重演

// 预测器借用已建好的世界，从指定槽位读取初始状态，建立第一条对账记录。
ClientPredictor::ClientPredictor(SimWorld& world, std::size_t local_slot_id)
    : world_(world), local_slot_id_(local_slot_id) {
    StartSession(local_slot_id);
}

// 在开始新连接或换人时，一次性清掉旧确认号、误差和环形历史，让上一局的输入无法误命中下一局相同的帧号。
void ClientPredictor::StartSession(std::size_t local_slot_id) {
    local_slot_id_ = local_slot_id;
    state_ = {};
    state_.current = state_.previous = world_.GetCharacterState(local_slot_id_);
    state_.last_ack_tick = state_.current.tick;
    state_.frames[Slot(state_.current.tick)] = {state_.current, world_.GetBuildingMasks()};
}

// 换到另一个小队成员时，旧角色的只读快照以后由远端插值显示。新角色从服务器给出的状态起算，旧角色尚未确认的输入不会重演到新角色身上。
void ClientPredictor::SwitchSlot(std::size_t local_slot_id, const CharacterState& authoritative) {
    if (local_slot_id != local_slot_id_) {
        world_.SetCharacterState(local_slot_id_, {.active = false});
    }
    world_.SetCharacterState(local_slot_id, authoritative);
    // 新会话会把显示偏移一起清零，镜头直接跟到新队员身上。
    StartSession(local_slot_id);
}

bool ClientPredictor::Predict(const SimInputCmd& input) {
    // 帧号必须连续，重演时才能通过 tick 直接定位每条输入。
    if (input.client_tick != state_.current.tick + 1) {
        return false;
    }
    state_.inputs[Slot(input.client_tick)] = input;
    AdvanceAndStore(input);
    return true;
}

// 正常预测和回档后的补算都走这里。保存输入对应的步末结果，也把同一刻的建筑位图留给将来的确认比较。
void ClientPredictor::AdvanceAndStore(const SimInputCmd& input) {
    world_.StepClientLocal(local_slot_id_, input);
    state_.previous = state_.current;
    state_.current = world_.GetCharacterState(local_slot_id_);
    state_.frames[Slot(state_.current.tick)] = {state_.current, world_.GetBuildingMasks()};
}

// 只提供角色状态时沿用当前世界的建筑掩码。若快照也带建筑状态，可使用下面的双参数版本。
ClientPredictor::Reconciliation ClientPredictor::Reconcile(const CharacterState& authoritative) {
    return Reconcile(authoritative, world_.GetBuildingMasks());
}

ClientPredictor::Reconciliation ClientPredictor::Reconcile(const CharacterState& authoritative,
                                                             const BuildingMasks& masks) {
    // 例如本机已预测到第 105 步，服务器刚确认第 102 步。先与历史中的第 102 步比较；需纠正时再从权威结果重跑输入 103、104、105。
    const auto ack_tick = authoritative.tick;
    const auto latest_tick = state_.current.tick;
    // 先排除重复、乱序、未来和已被环形缓冲覆盖的帧，再按确认帧读取预测快照。
    // 例如当前 tick=200，环里下标 72 既可能表示第 72 步，也可能表示第 200 步。两者相隔 128，旧快照已经被覆盖。
    // 拒绝时直接返回默认结果，保留当前预测和上一次确认号，等待后续可用的确认。
    if (ack_tick <= state_.last_ack_tick || ack_tick > latest_tick || latest_tick - ack_tick >= kHistorySize ||
        (masks != world_.GetBuildingMasks() && !world_.CanApplyBuildingMasks(masks))) {
        return {};
    }
    // 接受确认只表示找到了可比较的历史。以下条件都满足就结束本次对账，因此 accepted 为真时，rolled_back 可以为假。
    state_.last_ack_tick = ack_tick;
    const auto& frame = state_.frames[Slot(ack_tick)];
    const auto& predicted_state = frame.character;
    const Vec3 predicted = predicted_state.position;
    const Vec3 actual = authoritative.position;
    Reconciliation result{
        .accepted = true,
        .position_error_squared = LengthSquared({predicted.x - actual.x, predicted.y - actual.y,
                                                 predicted.z - actual.z}),
        .building_mask_changed = frame.building_masks != masks
    };
    // 阵亡后位置可能一直不动，倒计时、预选武器和弹药也要与服务端核对。
    if (!result.building_mask_changed && result.position_error_squared < 1.0e-4f && // (1 cm)²，单位 m²
        predicted_state.crouched == authoritative.crouched &&
        predicted_state.active == authoritative.active &&
        bool(predicted_state.health) == bool(authoritative.health) &&
        predicted_state.respawn_timer_ticks == authoritative.respawn_timer_ticks &&
        SameTacticalState(predicted_state.tactical, authoritative.tactical)) {
        // 本地不会预测扣血或回血。仍存活时把血量同步到确认步及之后的历史，避免每回一点血就重走一遍。
        // 阵亡和复活会改变碰撞与动作，仍走下方的完整重演。
        if (predicted_state.health != authoritative.health) {
            world_.SetPredictedHealth(local_slot_id_, authoritative.health);
            state_.current.health = authoritative.health;
            if (state_.previous.tick >= ack_tick) state_.previous.health = authoritative.health;
            for (auto tick = latest_tick; ; --tick) {
                state_.frames[Slot(tick)].character.health = authoritative.health;
                if (tick == ack_tick) break;
            }
        }
        return result;
    }

    // 写回权威状态会覆盖这格历史，先记住这一步是否刚从阵亡变为存活。
    const bool respawned = predicted_state.health == 0 && authoritative.health > 0;
    // 记下回档前的最新位置，与重演到同一帧后的位置求差，作为显示补偿。
    const Vec3 old_pos = state_.current.position;
    if (world_.GetBuildingMasks() != masks) {
        world_.ApplyBuildingMasks(masks);
    }
    world_.SetCharacterState(local_slot_id_, authoritative);
    state_.current = world_.GetCharacterState(local_slot_id_);
    // 从权威帧重建插值起点。若确认的就是最新帧，两个端点都落在权威位置。
    state_.previous = state_.current;
    state_.frames[Slot(ack_tick)] = {state_.current, masks};
    while (state_.current.tick < latest_tick) {
        // 复用首次预测的量化输入和步进入口，更新后续确认会读到的历史快照。
        AdvanceAndStore(state_.inputs[Slot(state_.current.tick + 1)]);
        ++result.replayed_ticks;
    }

    // 复活时即使离原地很近，也要直接显示新位置，别让镜头从阵亡处慢慢滑过来。
    if (respawned) {
        state_.visual_error_offset = {};
    } else {
        AccumulateVisualCorrection(old_pos);
    }
    result.rolled_back = true;
    return result;
}

// 热重载时同时取回历史与当前角色。还原建筑后再放回角色，接触查询才会使用保存时的碰撞环境。
void ClientPredictor::RestoreCheckpoint(const Checkpoint& state) {
    const auto& masks = state.frames[Slot(state.current.tick)].building_masks;
    world_.ApplyBuildingMasks(masks);
    world_.SetCharacterState(local_slot_id_, state.current);
    state_ = state;
}

// 显示辅助区 · 渲染位置从物理快照派生，视觉偏移只叠加到显示坐标。

void ClientPredictor::AccumulateVisualCorrection(Vec3 old_position) {
    // 将重演前后的位移差留给渲染帧逐渐消化，保留上次回滚尚未衰减的偏移。
    state_.visual_error_offset.x += old_position.x - state_.current.position.x;
    state_.visual_error_offset.y += old_position.y - state_.current.position.y;
    state_.visual_error_offset.z += old_position.z - state_.current.position.z;
    if (LengthSquared(state_.visual_error_offset) > 4.0f) { // 超过 2 m 时按传送处理。
        state_.visual_error_offset = {};
    }
}

void ClientPredictor::DecayVisualError(float render_dt) {
    // 使用真实渲染间隔衰减，让不同刷新率下的收敛速度一致。
    const float decay = std::exp(-20.0f * render_dt);
    state_.visual_error_offset.x *= decay;
    state_.visual_error_offset.y *= decay;
    state_.visual_error_offset.z *= decay;
}

Vec3 ClientPredictor::GetRenderPosition(float alpha, bool smooth) const {
    const Vec3 from = state_.previous.position;
    const Vec3 to = state_.current.position;
    // 例：前后两步的 X 是 4.0 和 4.1 米，余量半步时基础显示位置为 4.05 米。smooth 开关只控制额外的回滚偏移，关掉它仍保留步间插值。
    const Vec3 offset = smooth ? state_.visual_error_offset : Vec3{};
    return {
        std::lerp(from.x, to.x, alpha) + offset.x,
        std::lerp(from.y, to.y, alpha) + offset.y,
        std::lerp(from.z, to.z, alpha) + offset.z
    };
}

} // namespace sim
