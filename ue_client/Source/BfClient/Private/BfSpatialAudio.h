#pragma once

// ============================================================================
// 文件导读：UE 客户端的 3D 空间听觉追踪器（FBfSpatialAudio）
// ----------------------------------------------------------------------------
// 小白理解：本文件只在游戏线程运行，负责每帧观察“周围其他士兵走了多远”以及
//   “有没有敌方高速子弹擦身飞过”，算出左右声道偏移（Pan）和距离衰减后，
//   把最终音频事件提交给程序化混音器 FBfHarborMix 播放脚步声与子弹呼啸声。
// ============================================================================

#include "CoreMinimal.h"
#include "sim_ffi_c_abi.h"

namespace bf::shell { struct BfFrame; }
struct FBfHarborMix;

// 仅在游戏线程更新；音频线程只会收到已经算好声道和距离的轻量化声音事件。
struct FBfSpatialAudio
{
    // 每帧扫描周围士兵位移与飞行弹迹，按听者耳朵位置（Ear）和右向轴（Right）触发立体声效。
    void Observe(FBfHarborMix& Mix, const bf::shell::BfFrame& Frame, int32 Local,
                 const FVector& Ear, const FVector& Right, float SlowStepCm);

private:
    // 士兵槽号稳定，弹迹数组下标却每帧变化，因此分别按槽号记录步距、按环形表记录枪口起点。
    struct FWalk
    {
        FVector Last = FVector::ZeroVector; // 上一帧记录的脚底世界坐标
        float Distance = 0.f;               // 累计已走过的水平距离（达到一步步幅即触发脚步声）
        bool bTracked = false, bLeft = false; // 是否已初始化追踪 / 下一脚是否为左脚
    };
    struct FReport
    {
        FVector Origin = FVector::ZeroVector, Direction = FVector::ZeroVector; // 枪口火光位置与射击方向
        uint32 Tick = 0;         // 开火时的预测帧号（用于超时淘汰旧记录）
        int32 Slot = INDEX_NONE; // 开火者槽号（用于区分敌我，避免友军子弹触发呼啸）
        bool bPlayed = false;    // 这发子弹是否已经播放过一次耳旁呼啸声
    };
    FWalk Walkers[SIM_MAX_PLAYERS]{};
    FReport Reports[SIM_MAX_FX_EVENTS]{};
    int32 NextReport = 0;
};
