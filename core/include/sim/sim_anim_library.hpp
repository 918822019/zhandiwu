#pragma once

#include "sim/types.hpp"

#include <array>
#include <span>

namespace sim {

inline constexpr std::size_t kBonesPerPose = 10;

// 保留旧文件的五个动作编号。Slide 复用旧枚举的 Count 值作为新动作起点，TacticalCount 才是包含翻越的新总数。
enum class AnimId : std::uint16_t {
    Stand,
    Run,
    Crouch,
    CrouchWalk,
    Air,
    Count, // legacy SANM action count and legacy wire IDs 0..4
    Slide = Count,
    Vault,
    TacticalCount
};

// 两端点和半径描述围绕一段骨骼的胶囊体，坐标相对角色脚底。服务器可以据此做游戏碰撞，无需加载 UE 骨骼网格。
struct BoneCapsule {
    Vec3 a{};
    Vec3 b{};
    float radius = 0.0f;
};
using AnimPose = std::array<BoneCapsule, kBonesPerPose>;

// 先按动作取一组姿态，再按帧号循环采样。旧版文件只含五种动作，新版按文件内顺序映射到这里的动作编号。
class SimAnimLibrary {
public:
    static constexpr std::size_t kMaxFramesPerAction = 60;

    SimAnimLibrary();

    // SANM v1 小端格式。16 字节头部依次是 "SANM"、u16 版本、u16 采样率、
    // u64 CRC-64/ECMA-182（覆盖负载）。五动作文件按 AnimId 顺序，七动作文件的末三项依次为 Slide、Vault、Air。
    // 每个动作先写 u16 帧数，
    // 然后逐帧写 10 根骨骼，每根为 ax, ay, az, bx, by, bz, radius 七个 IEEE-754 f32。
    // 骨骼顺序为头、躯干、左/右上臂、左/右前臂、左/右大腿、左/右小腿。
    // 加载时同步解析调用方借出的字节。整份通过验证才覆盖相应动作；失败时保留原姿态表，不需要调用方延长输入缓冲区寿命。
    [[nodiscard]] bool Load(std::span<const std::byte> bytes);
    [[nodiscard]] const AnimPose& Sample(AnimId action, std::uint16_t frame) const;
    [[nodiscard]] std::uint16_t FrameCount(AnimId action) const;

private:
    static constexpr auto kActions = static_cast<std::size_t>(AnimId::TacticalCount);
    std::array<std::array<AnimPose, kMaxFramesPerAction>, kActions> poses_{};
    std::array<std::uint16_t, kActions> counts_{};
};

} // namespace sim
