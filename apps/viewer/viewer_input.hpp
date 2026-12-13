#pragma once

// 输入只负责把本帧键鼠转换为命令，核心接收后才清除短按。
#include "../viewer_content.hpp"
#include <numbers>
#include <optional>

namespace viewer {

inline constexpr float kTurn = 2.0f * std::numbers::pi_v<float>;
inline constexpr float kInitialOrbitPitch = 0.46f;

// 鼠标控制的绕行角与角色仰角有一个初始偏移，刚进入对局时角色平视。
struct Orbit {
    float yaw = 0.36f;
    float pitch = kInitialOrbitPitch;
    float distance = 12.0f;

    float AimPitch() const { return kInitialOrbitPitch - pitch; }
};

// 暂存短按。如果本次刷新还没轮到物理更新，下一帧仍能把按键交给核心。
struct PendingButtons {
    bool jump = false, primary = false, explosive = false;
    std::uint16_t tactical = 0;
    std::optional<unsigned> selection;

    void SelectWeapon(unsigned index) {
        // 一次模拟步前可能按了两次数字键。先清掉完整的五位编号，再写最后一次选择。
        tactical = (tactical & ~(SIM_BTN_WEAPON_MASK | SIM_BTN_WEAPON_HIGH_MASK)) | viewer_ui::WeaponButtons(index);
        selection = index;
    }
};

struct FrameInput {
    SimInputCmd command{};
    bool interactive = false; // 结算页等界面可以响应真人点击
    bool ads = false;         // 开镜时相机改用第一人称视角
};

} // namespace viewer
