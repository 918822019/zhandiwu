#pragma once

// ============================================================================
// 文件导读：UE 客户端 G 键战术道具输入锁存与本地冷却估算器（FBfGadgetInput）
// ----------------------------------------------------------------------------
// 小白理解：画面可能以 120+ FPS 渲染，而物理模拟固定 60 Hz。如果玩家飞快轻按一次 G，
//   两帧之间模拟还没走一步，按键可能被漏掉。本结构体负责把一次轻按锁存到下一个
//   60 Hz 模拟步，并按槽位独立估算 HUD 倒计时与音效触发（真正生效仍由核心裁决）。
// ============================================================================

#include "sim_ffi_c_abi.h"

// 战术道具输入采样器：上升沿触发本地反馈，长按不重复触发提示。
struct FBfGadgetInput
{
    // 按道具编号返回冷却步数（60 步/秒）：2 号破片手雷 12 秒（720 步），其余 15 秒（900 步）。
    static constexpr uint32_t DurationTicks(int Id) { return Id == 2 ? 720u : 900u; }

    // 本次采样结果：bSend 表示写入 SimInputCmd 发送给核心；bPlay 表示触发一次本地音效/动画。
    struct FSample
    {
        bool bSend;
        bool bPlay;
    };

    // 每渲染帧采集 G 键状态：在同一个模拟步内保留轻按状态，并检查该槽位冷却是否归零。
    FSample Sample(uint32_t Tick, int Slot, int Id, bool bAllowed, bool bDown, bool bPressed)
    {
        if (Slot != LastSlot || Tick != PressTick || !bAllowed) bPending = false;
        LastSlot = Slot;
        const bool bEdge = bAllowed && !bHeld && (bDown || bPressed);
        bHeld = bDown;
        if (bEdge)
        {
            bPending = true;
            PressTick = Tick;
        }
        const bool bPlay = bEdge && RemainingTicks(Tick, Slot) == 0;
        if (bPlay && Slot >= 0 && Slot < SIM_MAX_PLAYERS)
        {
            Uses[Slot] = {Tick, DurationTicks(Id)};
        }
        return {bAllowed && (bDown || bPending), bPlay};
    }

    // 查询指定槽位还剩多少模拟步冷却结束；各槽位独立计时，按 Q 接管队友不会重置原角色冷却。
    uint32_t RemainingTicks(uint32_t Tick, int Slot) const
    {
        if (Slot < 0 || Slot >= SIM_MAX_PLAYERS) return 0;
        const auto& Use = Uses[Slot];
        const uint32_t Elapsed = Tick - Use.Start;
        return Elapsed < Use.Length ? Use.Length - Elapsed : 0;
    }

private:
    struct FUse { uint32_t Start{}, Length{}; };
    FUse Uses[SIM_MAX_PLAYERS]{}; // 每个玩家槽位各自记录上次使用道具的起始步号与冷却长度
    int LastSlot = -1;
    uint32_t PressTick = 0;
    bool bHeld = false, bPending = false;
};
