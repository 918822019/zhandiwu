#pragma once

// ============================================================================
// 文件导读：Raylib 调试查看器的程序化音效管理器（ViewerAudio）
// ----------------------------------------------------------------------------
// 小白理解：本文件只管理本机音频设备和内存合成音效样本。所有音效在窗口打开时
//   生成一次并在整局反复复用；即使电脑没有音频设备也不会报错，只保持静音。
// ============================================================================
#include <raylib.h>
#include <array>
#include <cstddef>

namespace viewer_ui { struct ViewerWeapon; }

namespace viewer {

// 查看器内置的全部音效类型（枪声、命中/爆头/击杀提示、换弹、建筑坍塌、脚步与道具等）。
enum class Cue {
    Rifle, Bolt, Smg, Rocket, Lmg, Distant, Hit, Head, Kill, Reload, Collapse, Wall, Step,
    Medkit, AmmoCrate, Frag, Smoke, SmokeLand, Streak, Radio, Count
};

// 根据当前主武器的种类，映射出对应的开火音效枚举。
Cue FireCue(const viewer_ui::ViewerWeapon& item);

// 音频设备与窗口同生命周期，切地图或热重载 DLL 都无需重建。初始化失败时自动静默。
class ViewerAudio {
    std::array<Sound, std::size_t(Cue::Count)> sounds{};    // 预生成的各音效样本
    std::array<double, std::size_t(Cue::Count)> next_play{}; // 防刷屏的下次允许播放时间戳
    bool ready = false;                                      // 音频设备是否成功初始化
    float master = -1, effects = -1;                         // 上一次应用的主音量与音效音量

public:
    ViewerAudio() = default;
    ViewerAudio(const ViewerAudio&) = delete;
    ViewerAudio& operator=(const ViewerAudio&) = delete;

    // 初始化音频设备并合成所有内置音效样本。
    void Open();
    // 应用主音量与音效音量（数值有变化时才下发给音频设备）。
    void Volume(float main_volume, float sfx);
    // 播放指定音效；gap > 0 时在同一音效的最小间隔内跳过，避免爆音。
    void Play(Cue cue, double gap = 0);
    ~ViewerAudio();
};

} // namespace viewer
