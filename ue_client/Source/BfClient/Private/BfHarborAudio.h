#pragma once

// ============================================================================
// 文件导读：UE 客户端的程序化实时混音器（FBfHarborMix）
// ----------------------------------------------------------------------------
// 小白理解：本工程不依赖外部音频资产，而是在启动时用纯数学波形合成枪声、脚步、
//   占点、低血量心跳与港区风声/水声，再通过无锁环形队列把游戏线程的事件送到
//   音频线程进行 32 kHz 立体声混音与简单混响。
// ============================================================================

#include "BfWeaponRegistry.h"
#include "Containers/CircularQueue.h"
#include <atomic>

struct FBfUserSettings;

// 游戏线程只提交小型事件，音频线程从队列中取出事件，独立推进每个声部。
constexpr int32 HarborRate = 32000;
// 全部内置程序化音效种类（枪声、石块坍塌、脚步、命中、换弹、占点、胜负、道具、呼啸弹等）。
enum class EHarborCue : uint8
{
    Report, Stone, Collapse, LeftStep, RightStep, Tag, Crunch,
    KillConfirm, HeadshotKill, ReloadClick, ReloadLatch, DryFire, Equip,
    Slide, Vault, JumpLand, FlagCapture, VictoryStinger, DefeatStinger, RocketBoom, Heartbeat,
    Heal, Resupply, PinPull, SmokeHiss, Whiz, Breath, Streak, RadioKey, RadioAlert, Metal,
    Count
};

// 单次声音播放请求：包含音效类型、左右声道增益、音调、滤波、延迟与距离衰减。
struct FHarborCue
{
    EHarborCue Sound{};
    float Left = 0, Right = 0, Pitch = 1, Filter = 1, Delay = 0;
    float Falloff = 1, Reverb = 1;
    double Submitted = 0;
};
// 轻量级伪随机多频段噪声发生器，用于持续合成港区海风与运河水声。
struct FHarborNoise
{
    uint32 Bits = 783849u;
    float Slow = 0, Low = 0, Mid = 0, Air = 0;
    float Update()
    {
        Bits = Bits * 1664525u + 1013904223u;
        const float N = float(Bits >> 8) * (2.f / 16777216.f) - 1.f;
        Slow += .008f * (N - Slow);
        Low += .042f * (N - Low);
        Mid += .19f * (N - Mid);
        Air += .61f * (N - Air);
        return N;
    }
};

struct FBfHarborMix
{
    // 一条 Voice 记录一段正在播放的声音。多个声音可以引用同一段采样，各自维护进度。
    struct FVoice
    {
        const TArray<float>* Clip = nullptr;
        FHarborCue Cue;
        float Cursor = 0, Last = 0;
        float Envelope = 1.f;
    };
    TArray<float> Clips[int32(EHarborCue::Count)];
    TCircularQueue<FHarborCue> Events{256};
    std::atomic<float> WaterTarget{0.f};
    std::atomic<float> WaterPan{0.f};
    // 游戏线程传入三条独立滑块的值。音频线程只读原子量，不接触玩家和关卡对象。
    std::atomic<float> MasterVolume{1.f}, SfxVolume{1.f}, AmbienceVolume{.85f};
    // 第 1 秒结束时只汇报一次峰值，混音过程中不写日志、不申请内存。
    std::atomic<int32> FirstSecondPeak{-1};
    int32 InitialPeak = 0;
    FVoice Voices[22]{};
    FHarborNoise WindA, WindB;
    float Water = 0, Pan = 0, Gust = 0, Wash = 0;
    uint32 Frame = 0;
    float EchoL[4049]{}, EchoR[5851]{};
    int32 TapL = 0, TapR = 0;


    FBfHarborMix();
    void SetVolumes(const FBfUserSettings& Settings); // 从用户设置同步总音量、音效与环境音量
    void Trigger(EHarborCue Sound, float Gain, float Balance, float Pitch, float Distance,
                 BfWeaponRegistry::FAudio Profile = {}); // 游戏线程投递一次音效事件（线程安全无锁入队）
    void Render(int16* Out, int32 Frames);               // 音频线程回调：合成指定帧数的 16 位立体声 PCM

private:
    void Accept(const FHarborCue& Cue);                  // 在 22 条声道中分配空闲槽或抢占最弱声部
};
