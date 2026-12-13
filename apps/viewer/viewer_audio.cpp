// PCM 是按固定时间间隔排列的振幅样本。把正弦音与滤过的噪声混合，再用包络控制响度。
#include "viewer_audio.hpp"
#include "../viewer_content.hpp"

#include <raymath.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <vector>

namespace viewer {

// 五种开火音按目录标识选择。旧目录没有音色字段时，退回该类别的默认声音。
Cue FireCue(const viewer_ui::ViewerWeapon& item) {
    const std::string_view profile = item.audio_profile.empty() ? item.category : item.audio_profile;
    if (profile == "sniper_bolt" || profile == "sniper") return Cue::Bolt;
    if (profile == "smg_standard" || profile == "smg") return Cue::Smg;
    if (profile == "launcher_rocket" || profile == "launcher") return Cue::Rocket;
    if (profile == "lmg_support" || profile == "lmg") return Cue::Lmg;
    return Cue::Rifle;
}

// 每种声音只合成一次。第一列是长度（秒），后面依次是音高、噪声比例、低通系数和响度。
// 低通系数越小，噪声里保留的尖锐高音越少，适合模拟沉闷的远响和坍塌声。
struct Tone {
    float seconds, hz, noise, filter, level;
};
constexpr std::array<Tone, std::size_t(Cue::Count)> kTones{{
    {.19f, 155, .74f, .56f, .52f}, {.46f, 105, .68f, .75f, .66f},  // 步枪、栓狙
    {.11f, 255, .80f, .87f, .42f}, {.65f,  72, .84f, .19f, .65f},  // 冲锋枪、火箭筒
    {.23f, 124, .64f, .40f, .55f}, {.24f, 100, .78f, .23f, .17f},  // 轻机枪、远处开火
    {.10f, 880, .14f, .80f, .31f}, {.15f,1480, .09f, .80f, .34f},  // 命中、爆头
    {.37f, 988, .00f, .00f, .33f}, {.34f, 570, .86f, .86f, .40f},  // 击杀、换弹
    {.96f,  56, .87f, .10f, .73f}, {.13f, 364, .89f, .92f, .30f},  // 坍塌、撞墙
    {.14f,  92, .85f, .21f, .23f},                                  // 脚步
    {.38f, 660, .03f, .48f, .32f}, {.29f, 270, .76f, .56f, .43f},  // 医疗双音、弹药箱卡扣
    {.20f,1120, .60f, .85f, .36f}, {.34f, 420, .88f, .37f, .38f},  // 破片拉环、烟雾投掷
    {1.45f, 80, .99f, .42f, .40f},                                  // 落地后持续的气流
    {.65f, 523, .02f, .40f, .33f}, {.28f, 960, .24f, .72f, .28f}   // 连杀三音、无线电回执
}};

static Sound Synthesize(Cue cue) {
    constexpr unsigned rate = 24000;
    const auto tone = kTones[std::size_t(cue)];
    const auto frames = unsigned(rate * tone.seconds);
    std::vector<std::int16_t> pcm(frames);
    // 随机数只用在这里，不改变模拟或机器人使用的随机序列。
    std::uint32_t seed = 137;
    float filtered = 0;
    for (unsigned i = 0; i < frames; ++i) {
        const float t = float(i) / rate;
        seed = seed * 1664525u + 1013904223u;
        const float white = float(seed >> 8) / 8388608.f - 1.f;
        filtered += (white - filtered) * tone.filter;
        // 同一段样本可以有几个音符。每次开始新音符时重置计时，让音量重新从零升起。
        float age = t;
        float pitch = cue <= Cue::Distant ? 1.35f - .45f*t/tone.seconds : 1.f;
        const auto note = [&](float start, float ratio) {
            if (t >= start) { age = t - start; pitch = ratio; }
        };
        switch (cue) {
        case Cue::Kill:      note(.12f, 1.5f); break;
        case Cue::Reload:    note(.18f, 1.5f); break;
        case Cue::Medkit:    note(.14f, 1.25f); break;
        case Cue::AmmoCrate: note(.09f, .65f); break;
        case Cue::Streak:    note(.13f, 1.25f); note(.26f, 1.5f); break;
        case Cue::Radio:     note(.09f, .75f); break;
        default: break;
        }
        const float wave = std::sin(2.f * std::numbers::pi_v<float> * tone.hz * pitch * age);
        const float decay = (cue == Cue::Reload || cue == Cue::AmmoCrate) ? 74.f : 6.f / tone.seconds;
        const float envelope = std::min(1.f, age * 900.f) * std::exp(-decay * age);
        const float mix = Lerp(wave, filtered / std::sqrt(std::max(.1f, tone.filter)), tone.noise);
        pcm[i] = std::int16_t(32767.f * std::clamp(tone.level * envelope * mix, -1.f, 1.f));
    }
    // 转换函数会复制样本。原数组归 vector 管理，不能再交给 UnloadWave 释放。
    return LoadSoundFromWave(Wave{frames, rate, 16, 1, pcm.data()});
}

void ViewerAudio::Open() {
    InitAudioDevice();
    ready = IsAudioDeviceReady();
    if (!ready) return;
    for (std::size_t i = 0; i < sounds.size(); ++i) sounds[i] = Synthesize(Cue(i));
}

void ViewerAudio::Volume(float main_volume, float sfx) {
    if (!ready) return;
    if (master != main_volume) {
        master = main_volume;
        SetMasterVolume(master);
    }
    if (effects == sfx) return;
    effects = sfx;
    for (const auto sound : sounds)
        if (IsSoundValid(sound)) SetSoundVolume(sound, effects);
}

void ViewerAudio::Play(Cue cue, double gap) {
    const auto i = std::size_t(cue);
    if (!ready || !IsSoundValid(sounds[i]) || master <= 0 || effects <= 0) return;
    // 同一瞬间可能有多块墙倒下。限制重播频率，让已开始的声音有时间响完。
    const double now = GetTime();
    if (now < next_play[i]) return;
    next_play[i] = now + gap;
    PlaySound(sounds[i]);
}

ViewerAudio::~ViewerAudio() {
    if (!ready) return;
    for (const auto sound : sounds)
        if (sound.stream.buffer) UnloadSound(sound);
    CloseAudioDevice();
}

} // namespace viewer
