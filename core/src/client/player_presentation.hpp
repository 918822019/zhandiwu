// 这里把角色的模拟状态转换成动画编号和本机界面要显示的个人信息。
#pragma once

#include "sim/sim_anim_library.hpp"

// 角色在画面上做什么动作、HUD 显示什么，由同一份转换规则决定。
// 服务端用它写快照，客户端用它显示预测结果，避免两端对同一姿势作出不同解释。
namespace sim {

// 根据游戏姿态决定用哪组骨骼胶囊记录历史。滑铲和翻越优先，其余动作结合蹲伏、水平速度与接地状态选择。
inline AnimId PlayerAnimation(const CharacterState& state) {
    if (state.tactical.stance == SIM_STANCE_SLIDE) return AnimId::Slide;
    if (state.tactical.stance == SIM_STANCE_VAULT) return AnimId::Vault;
    const auto& velocity = state.linear_velocity;
    // 用水平速度的平方判断角色是否在移动，既能忽略细微晃动，也省去了开平方的计算。
    const bool moving = velocity.x * velocity.x + velocity.z * velocity.z > 0.01f;
    if (state.crouched) {
        return moving ? AnimId::CrouchWalk : AnimId::Crouch;
    }
    if (state.ground_status == GroundStatus::InAir) {
        return AnimId::Air;
    }
    return moving ? AnimId::Run : AnimId::Stand;
}

// 快照只存角色的公共字段。动画帧由调用方按当前动作的长度计算，坐标始终用米。
inline void WritePlayerSnapshot(SimPlayerSnapshot& player, std::uint8_t slot_id, const CharacterState& state,
                                AnimId animation, std::uint16_t anim_frame) {
    player = {.slot_id = slot_id, .active = std::uint8_t(state.active), .stance = std::uint8_t(state.crouched),
              .ground_status = std::uint8_t(state.ground_status), .health = state.health,
              .anim_id = std::uint8_t(animation), .anim_frame = anim_frame,
              .yaw_q16 = state.yaw_q16, .pitch_q16 = state.pitch_q16,
              .pos = {state.position.x, state.position.y, state.position.z},
              .vel = {state.linear_velocity.x, state.linear_velocity.y, state.linear_velocity.z}};
}

// 调用方先复制整局的界面数据，再传入当前操控的角色编号和对应的战术状态。
// 只覆盖本机字段。票数、旗点和计分板沿用服务端结果，预测过程不会提前改分。
inline void WriteLocalHud(SimMatchHudState& hud, std::uint8_t slot, const SimTacticalState& state) {
    hud.local_slot_id = slot;
    hud.weapon = state.weapon;
    hud.ammo = state.ammo;
    hud.stance = state.stance;
    hud.reload_ticks = state.reload_ticks;
    hud.recoil_q16 = state.recoil_q16;
}

} // namespace sim
