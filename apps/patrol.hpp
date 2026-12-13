#pragma once

#include "sim/sim_world.hpp"

// 读这份巡逻脚本时，先分清“把人放进场景”和“每步替他按键”。
// 沙盒开局时调用 SpawnPatrolBots 摆好队伍。随后每个模拟步调用 PatrolInput，
// 再把它返回的按键交给世界模拟，实际走了多远、能不能跳起来都由模拟决定。

// 槽位就是角色在数组里的编号。沙盒把 0 留给本地玩家，机器人从 1 开始。
// 用从 0 开始的 index 排队。例如每排 4 个时，index 为 5 的机器人在第 2 排第 2 列。
inline void SpawnPatrolBots(sim::SimWorld& world, std::size_t count) {
    const std::size_t columns = count > 8 ? 8 : 4;
    for (std::size_t slot = 1; slot <= count; ++slot) {
        const auto index = slot - 1;
        // 取余数算列，整除算排。左右相隔 3 米，前后相隔 5 米，整排以 X = 0 为中心。
        world.SetCharacterState(slot, {.position = {
            (float(index % columns) - 0.5f * float(columns - 1)) * 3.0f,
            0.10f, 12.0f + float(index / columns) * 5.0f
        }});
    }
}

// 巡逻只有去程和回程两个状态，合起来就是一个简单的状态机。
// 模拟步号 tick 和槽号决定当前状态。只要这两个数相同，重跑测试就会得到相同的按键。
inline SimInputCmd PatrolInput(std::uint64_t tick, std::size_t slot_id) {
    // tick 从 1 开始，减 1 后再取余数，让 phase 在 0 到 95 之间循环。
    // 按槽号分成 4 组，各自提前 0、6、12、18 步，避免所有机器人同时转身。
    const auto phase = (tick - 1 + (slot_id % 4) * 6) % 96;
    // 0 到 47 是去程，48 到 95 是回程。下一步又回到去程，无需另存上一步的状态。
    const bool returning = phase >= 48;
    // 两段路用同一套按键。段内编号到 24 时只按一步跳跃键，36 到 47 则持续按住下蹲键。
    const bool crouch = phase % 48 >= 36;
    // 一整圈方向分成 65536 份，32768 就是转身半圈。两段都用 127 表示全力向前。
    // button_mask 把多个键装进一个整数，每个键占一位，竖线 | 把各键的状态合在一起。
    // 巡逻时不抬头低头、不横移，也不用记录玩家看到的历史画面，所以俯仰、横移和两个插值字段都填 0。
    return {
        .client_tick = tick,
        .view_interp_tick = 0,
        .yaw_q16 = std::uint16_t(returning ? 32768 : 0),
        .pitch_q16 = 0,
        .move_forward_q7 = 127,
        .move_right_q7 = 0,
        .button_mask = std::uint16_t((phase % 48 == 24 ? SIM_BTN_JUMP : 0) |
                                     (crouch ? SIM_BTN_CROUCH : 0)),
        .view_interp_alpha_q8 = 0
    };
}
