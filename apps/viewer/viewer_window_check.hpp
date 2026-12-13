#pragma once

#include "sim_ffi.h"
#include <raylib.h>

#include <chrono>
#include <cstdint>

// 仅在 --window-check 下使用。run_udp_duel.py 启动两个窗口，连到同一台独服。
// 每个窗口各有一个检查器，像两名玩家一样分别操作和观察。下面两个函数按每帧的调用顺序排列。
// Replay 在读取按键前模拟操作，Observe 在绘制后检查本机收到的结果，决定下一帧要按什么。
// 两边收到网络消息的时间可能不同，所以各自等到条件满足才进入下一阶段。
class ViewerWindowCheck {
public:
    void Replay(float& yaw, float& orbit_pitch, float neutral_pitch);
    int Observe(const SimRenderView& view, int slot, bool reload_ok, double ms);

private:
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    int stage_ = 0, next_button_ = -1, release_ = -1;
    bool reload_ = false, key_release_ = false, aim_at_gate_ = false;
    uint32_t old_ack_ = 0, old_prediction_ = 0;
};
