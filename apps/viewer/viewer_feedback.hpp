#pragma once

// ============================================================================
// 文件导读：Raylib 查看器的本机道具冷却估算与战斗声画反馈（GadgetFeedback）
// ----------------------------------------------------------------------------
// 小白理解：本文件只记录查看器根据已提交按键估算出来的本地 UI 提示（例如 G 键
//   道具剩余冷却秒数、烟雾弹落地提示）；真正的道具效果、命中与伤害仍由权威世界裁决。
// ============================================================================
#include "sim_ffi.h"

#include <array>
#include <cstdint>

namespace viewer {

struct Viewer;
struct MatchFrame;

// 按模拟步数估算各槽位的战术道具冷却时间，并追踪自己投出的烟雾弹落地事件。
struct GadgetFeedback {
    // 以实际走过的模拟步计时（60 步 = 1 秒）。切换队员不会刷新上一人的冷却，离线暂停也不会偷走时间。
    std::array<std::uint64_t, SIM_MAX_PLAYERS> ready{};
    std::uint64_t tick = 0;       // 本机累计推进的模拟步数
    bool was_down = false;        // 上一步 G 键是否按下（用于检测上升沿，防止长按连发）

    // 追踪刚投出的烟雾弹：飞行最长 600 步（10 秒），短于再次投掷所需的 900 步（15 秒）。
    int smoke_slot = -1;
    std::uint64_t smoke_deadline = 0;

    // 提交本步按键：只在 G 键刚按下且冷却结束时返回 true，并按道具类型记录下一次就绪步号。
    bool Submit(const SimInputCmd& cmd, unsigned slot, unsigned gadget, bool usable) {
        ++tick;
        const bool down = (cmd.button_mask & SIM_BTN_FIRE_EXPLOSIVE) != 0;
        const bool pressed = down && !was_down;
        was_down = down;
        if (!pressed || !usable || slot >= ready.size() || tick < ready[slot]) return false;
        // 破片手雷（gadget == 2）冷却 720 步（12 秒），其他三件道具冷却 900 步（15 秒）。
        ready[slot] = tick + (gadget == 2 ? 720 : 900);
        if (gadget == 3) {
            smoke_slot = int(slot);
            smoke_deadline = tick + 600;
        }
        return true;
    }

    // 计算指定槽位道具还剩多少秒冷却（就绪时返回 0）。
    float SecondsLeft(unsigned slot) const {
        return slot < ready.size() && ready[slot] > tick ? float(ready[slot] - tick) / 60.f : 0.f;
    }

    // 检测当前世界命中事件是否对应自己刚投出的烟雾弹落地（命中地形且回溯步数为 0）。
    bool Landed(const SimFxEvent& event, unsigned rewind) {
        if (event.fx_type != SIM_FX_IMPACT_WORLD || event.shooter_slot != smoke_slot ||
            rewind != 0 || tick > smoke_deadline) return false;
        smoke_slot = -1;
        return true;
    }
};

// 每帧根据最新模拟结果更新击杀提示、命中反馈、烟雾落地效果并触发对应音效。
void UpdateFeedback(Viewer& v, const MatchFrame& frame, float dt);

} // namespace viewer
