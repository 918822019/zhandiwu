#pragma once

#include "sim_ffi.h"
#include <raylib.h>
#include <rlgl.h>

#include <chrono>
#include <cstdio>

// 仅在 --window-check 下使用。run_udp_duel.py 启动两个窗口，连到同一台独服。
// 每个窗口各有一个检查器，像两名玩家一样分别操作和观察。下面两个函数按每帧的调用顺序排列。
// Replay 在读取按键前模拟操作，Observe 在绘制后检查本机收到的结果，决定下一帧要按什么。
// 两边收到网络消息的时间可能不同，所以各自等到条件满足才进入下一阶段。
class ViewerWindowCheck {
public:
    // PlayAutomationEvent 把事件交给 Raylib。主循环仍用平时读取鼠标和 F5 的函数处理这些事件。
    void Replay(float& yaw, float& orbit_pitch, float neutral_pitch) {
        // 这些数字来自 Raylib 5.5 的 rcore.c 内部枚举 AutomationEventType。它们表示事件种类，
        // 具体按了哪个键则由后面的参数指定。升级 Raylib 时要核对这组编号。
        constexpr unsigned key_up = 1, key_down = 2, mouse_up = 5, mouse_down = 6;
        // 先松开上一帧按下的键，让一次点击只持续一帧。鼠标左键的编号是 0，所以用 -1 表示没有待松开的键。
        if (release_ >= 0) {
            PlayAutomationEvent({0, mouse_up, {release_}});
            release_ = -1;
        }
        if (key_release_) {
            PlayAutomationEvent({0, key_up, {KEY_F5}});
            key_release_ = false;
        }
        // 相机角度直接写回主循环传入的变量，让两次测试能看到相同的场景，避免依赖真实鼠标的位置。
        orbit_pitch = neutral_pitch;
        if (aim_at_gate_) yaw = 0;
        // 消费 Observe 上一帧安排的动作。按下后立即清掉请求，只留下下一帧要松开的键。
        if (next_button_ >= 0) {
            PlayAutomationEvent({0, mouse_down, {next_button_}});
            release_ = next_button_;
            next_button_ = -1;
        }
        if (reload_) {
            PlayAutomationEvent({0, key_down, {KEY_F5}});
            key_release_ = true;
            reload_ = false;
        }
    }

    // view 是游戏交给画面绘制代码的同一份数据。返回 -1 表示还要继续等，只有 0（通过）或 1（失败）
    // 会让主循环结束并成为进程退出码。脚本要等两个窗口都返回 0 才算通过。
    int Observe(const SimRenderView& view, int slot, bool reload_ok, double ms) {
        // 19 秒是整个检查的时限。超时后打印卡住的阶段、窗口分到的槽号和服务器已处理的输入编号（ACK）。
        if (std::chrono::steady_clock::now() - start_ > std::chrono::seconds(19)) {
            std::fprintf(stderr, "Window check timeout at stage %d, slot %d, ACK %u\n", stage_, slot, view.last_ack_tick);
            return 1;
        }
        // 画面数组里第 i 个角色未必是槽位 i。按槽号找回两人的生命值，-1 表示还没看到，0 表示已看到但生命值为零。
        int hp[2] = {-1, -1};
        for (unsigned i = 0; i < view.active_player_count; ++i)
            if (view.player_slot_ids[i] < 2) hp[view.player_slot_ids[i]] = view.player_health[i];
        if (slot < 0 || slot > 1 || hp[0] < 0 || hp[1] < 0 || !view.building_count) return -1;
        // 第一栋建筑用一个整数记录哪些块还在，二进制的每一位代表一块。这里用十六进制简写。
        const auto mask = view.building_alive_masks[0];
        // 阶段 0 等两人都存活且 ACK 超过 45，两个窗口各安排一次左键点击。
        if (stage_ == 0 && view.last_ack_tick > 45 && hp[0] > 0 && hp[1] > 0) {
            next_button_ = MOUSE_BUTTON_LEFT;
            stage_ = 1;
        } else if (stage_ == 1 && hp[0] < 100 && hp[1] < 100) {
            // 两人的生命值都降低后才切换视角。先由槽位 0 点右键，槽位 1 等待同一次场景变化。
            aim_at_gate_ = true;
            if (slot == 0) next_button_ = MOUSE_BUTTON_RIGHT;
            stage_ = 2;
        } else if (stage_ == 2 && mask == 0xFFE) {
            // 0xFFE 比完整状态 0xFFF 少了最低位的那一块。各窗口记下此时的进度，再安排 F5 热重载客户端核心。
            old_ack_ = view.last_ack_tick;
            old_prediction_ = view.local_pred_tick;
            reload_ = true;
            stage_ = 3;
        } else if (stage_ == 3 && ms > 0 && reload_ok && view.last_ack_tick > old_ack_ + 8 &&
                   view.local_pred_tick > old_prediction_) {
            // 除了检查 F5 耗时和成功标志，还要看到服务器确认号前进超过 8 步，本地预测也继续推进。
            // 这样能发现“重载成功但对局停住了”的问题。轮到槽位 1 点右键。
            if (slot == 1) next_button_ = MOUSE_BUTTON_RIGHT;
            stage_ = 4;
        } else if (stage_ == 4 && mask == 0) {
            // 所有块都消失后，在 EndDrawing 交换前后画面之前，先把积攒的绘制命令提交，再读出本帧像素。
            // 图片按槽号分开保存，便于人工查看。这里只检查能否成功导出，未做逐像素比对。
            rlDrawRenderBatchActive();
            const int width = GetRenderWidth(), height = GetRenderHeight();
            Image capture{rlReadScreenPixels(width, height), width, height, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            const bool saved = capture.data && ExportImage(capture, TextFormat("m3-window-slot-%d.png", slot));
            UnloadImage(capture);
            std::printf("Window check: slot %d HP %d/%d masks FFF->FFE->000 | F5 %.2f ms, ACK %u -> %u | capture %s\n",
                        slot, hp[0], hp[1], ms, old_ack_, view.last_ack_tick, saved ? "saved" : "failed");
            return saved ? 0 : 1;
        }
        return -1;
    }
private:
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    int stage_ = 0, next_button_ = -1, release_ = -1;
    bool reload_ = false, key_release_ = false, aim_at_gate_ = false;
    uint32_t old_ack_ = 0, old_prediction_ = 0;
};
