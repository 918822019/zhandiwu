#pragma once

#include "sim_ffi.h"
#include <cstddef>
#include <cstdint>

namespace sim {

// slot（槽位）是角色在定长数组中的编号。本局最多 64 个槽，开局时不必有 64 名玩家。
inline constexpr std::size_t kMaxPlayers = 64;
// 环形缓冲只留最近的一段历史。下标循环使用，128 步的本地预测与 32 步的远端快照各自计时。
inline constexpr std::size_t kPredictionRingSize = 128;
inline constexpr std::size_t kRemoteSnapRingSize = 32;
inline constexpr float kCrouchedCapsuleHeight = 1.20f;

// 核心位置统一用米，Y 向上，水平方向在 XZ 平面。传给 UE 显示时由 ffi/coord_export.cpp 转轴和换算单位。
struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

// 这是 Jolt 接触查询的精简结果。角色可能贴在过陡斜面或障碍上，也可能完全悬空；仅看 Y 坐标无法判断能否起跳。
enum class GroundStatus : std::uint8_t {
    OnGround = 0,      // 稳稳站在可通行坡度内，具备有效脚底支撑，可正常移动与起跳
    OnSteepGround = 1, // 接触过陡斜面（坡角超限），站不稳会下滑且无法正常起跳
    NotSupported = 2,  // 发生碰撞接触但不属于脚底支撑面（如侧面擦墙），不算落地
    InAir = 3          // 完全悬空无支撑，处于下落或跳跃腾空状态
};

/// 单个物理帧结束时的角色快照。position 是胶囊脚底的世界坐标，单位为米。
/// linear_velocity 的单位为 m/s。回写快照时，接地与支撑状态由碰撞查询重建。
struct CharacterState {
    std::uint64_t tick = 0;                           // 当前已完成的 60Hz 物理帧号
    Vec3 position{};                                  // 角色胶囊体脚底最低点的世界坐标 (m)
    Vec3 linear_velocity{};                           // 角色当前三维线速度 (m/s)
    GroundStatus ground_status = GroundStatus::InAir; // 当前接地状态（平地/陡坡/无支撑/悬空）
    bool is_supported = false;                        // 当前是否受到有效的脚底支撑力
    bool active = true;                               // 该槽位是否激活（区分 64 人池中的有效角色与空槽）
    std::uint8_t health = 100;                        // 生命值（0..100，归零判定死亡）
    bool crouched = false;                            // 是否处于蹲伏姿态（决定站/蹲胶囊体高度与移速）
    std::uint16_t yaw_q16 = 0;                        // 量化后的水平偏航角（0..65535 映射 [0, 360) 度）
    std::uint16_t respawn_timer_ticks = 0;            // 死亡后的重生倒计时（单位：60Hz 物理帧数，如 180 帧 = 3 秒）
    std::uint16_t pitch_q16 = 0;                      // 量化后的上下俯仰角（16 位定点数编码）
    SimTacticalState tactical{};                      // 角色战术扩展状态（集中存放武器配装、滑铲、翻越等状态）
};

// 角色移动用胶囊体作碰撞外形。总高由中间圆柱的全高和两端半球组成；spawn_pos 对应脚底。
struct WorldConfig {
    float capsule_radius = 0.35f;      // m
    float capsule_half_height = 0.55f; // m (total standing height = 2*0.55 + 2*0.35 = 1.80m)
    float move_speed = 5.0f;           // m/s horizontal walk speed
    float jump_speed = 4.5f;           // m/s vertical jump impulse
    // 出生点以胶囊脚底为基准，默认先悬在地面上方 0.10 米，便于测试重力落地过程。
    Vec3 spawn_pos{0.0f, 0.10f, 0.0f}; // Start 10cm above Y=0 floor to verify landing & non-penetration
    bool test_scene = false;
    bool tactical_gameplay = false;
};

// center 是中心位置，half_extent 是沿三个局部轴从中心到边缘的距离，数值等于完整边长的一半。
struct SceneBox {
    Vec3 center;
    Vec3 half_extent;
    float rotation_z_degrees;
};

// 碰撞与绘制共用的场景数据。依次为三个台阶、30° 坡、50° 坡和墙。
// 斜坡绕各自中心的 Z 轴旋转。
inline constexpr SceneBox kTestScene[] = {
    {{-4.0f, 0.125f, 3.0f}, {1.0f, 0.125f, 0.5f}, 0.0f},
    {{-4.0f, 0.250f, 4.0f}, {1.0f, 0.250f, 0.5f}, 0.0f},
    {{-4.0f, 0.375f, 5.0f}, {1.0f, 0.375f, 0.5f}, 0.0f},
    {{3.0f, 0.9134f, 4.0f}, {2.0f, 0.10f, 1.0f}, 30.0f},
    {{9.0f, 1.4678f, 4.0f}, {2.0f, 0.10f, 1.0f}, 50.0f},
    {{-4.0f, 1.00f, 8.0f}, {2.0f, 1.00f, 0.2f}, 0.0f},
};

} // namespace sim
