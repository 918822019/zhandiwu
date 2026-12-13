#pragma once

// 这份头文件定义服务端每步要保存的游戏数据。具体处理在 world/combat_ballistics.cpp。
// 从上往下看有三类数据，寿命各不相同。
//   角色姿态 → HistoryRing 留下最近 32 步，供收到延迟输入时查询
//   游戏投射物 → ProjectileState 在固定池里跨步更新，停下后槽位可复用
//   本步反馈 → BallisticEvent 进入快照，客户端据此显示特效
// 容量在编译时确定。对局开始后，循环使用已有存储即可。

#include "sim/types.hpp"
#include "sim_ffi.h"

#include <array>

namespace sim {

// 60 Hz 表示一秒推进 60 步。保留多少步与允许回看多少步是两个限制。
inline constexpr std::size_t kHistoryTicks = 32;
inline constexpr std::uint8_t kMaxRewindTicks = 9;  // 9 / 60 秒，最多回看 150 毫秒
inline constexpr std::size_t kMaxProjectiles = 256;
inline constexpr std::size_t kMaxFxEventsPerTick = 128;
inline constexpr std::uint16_t kRespawnTicks = 180; // 3 秒后复活
// 以下高度相对角色脚底，单位为米，随站立或蹲伏姿态选择。
inline constexpr float kStandingMuzzleHeight = 1.62f;
inline constexpr float kCrouchedMuzzleHeight = 1.02f;

// 服务端保留每个角色最近的姿态。输入带有玩家当时看到的时间，据此可从环中取回过去的碰撞位置。
// 只存脚底、朝向、动作编号等，骨骼形状由动画表重建；32 帧 × 64 人 × 32 字节正好 64 KiB。
struct alignas(16) HistoryPose {
    // 世界坐标和视角。q16 表示把一整圈分为 65536 个刻度。
    float pos_x = 0.0f;
    float pos_y = 0.0f;
    float pos_z = 0.0f;
    std::uint16_t yaw_q16 = 0;
    std::uint16_t pitch_q16 = 0;
    // 先用动作编号找到动画，再用帧号选其中一个姿势。
    std::uint16_t anim_id = 0;
    std::uint16_t anim_frame = 0;
    std::uint8_t stance = 0; // 这里只记录是否蹲伏，完整的动作状态见 SimTacticalState
    std::uint8_t alive = 0;  // 这一步是否已入场且存活
    std::uint16_t flags = 0; // 预留
    // 用包住全身的圆柱先排除远处角色，剩余候选才需要查询详细姿态。
    float cylinder_radius = 0.65f;
    float cylinder_height = 1.95f;
};
// 先按步号选行，再按角色槽号选列。例如第 33 步和第 1 步共用第 1 行。
using HistoryFrame = std::array<HistoryPose, kMaxPlayers>;
using HistoryRing = std::array<HistoryFrame, kHistoryTicks>;
static_assert(sizeof(HistoryPose) == 32 && alignof(HistoryPose) == 16);
static_assert(sizeof(HistoryRing) == 65536);

// active 表示这个池槽当前被占用；回收后可用于下一枚游戏投射物。前后位置用于检测一整步的路径，也供绘制轨迹。
enum class ProjectileKind : std::uint8_t { Weapon, Frag, Smoke };
struct ProjectileState {
    Vec3 position{};
    Vec3 previous_position{};
    Vec3 velocity{};
    std::uint64_t spawn_tick = 0;     // 最初创建的步号，用来计算已存活多久
    std::uint64_t last_step_tick = 0; // 最后更新的步号，画面要显示刚结束的最后一段
    std::uint8_t shooter_slot = 0;    // 发起动作的角色槽号
    // 回看时先退 rewind_ticks 整步。若在两步之间，再用 0 到 255 表示向后一个时间点靠近多少。
    std::uint8_t rewind_ticks = 0;
    std::uint8_t rewind_alpha_q8 = 0;
    bool explosive = false;
    bool active = false;
    // 保留生成当时的装备编号与玩法模式，后续换装备不会改写在途对象。
    std::uint8_t weapon = SIM_WEAPON_ASSAULT;
    bool tactical = false;
    // 三种轨迹共用同一个池。类型只在服务器使用，网络仍然只发送前后两个位置。
    ProjectileKind kind = ProjectileKind::Weapon;
    std::uint8_t bounces = 0;
    bool resting = false;
};

// 世界内一次瞬时反馈的记录。fx 提供给显示层，damage 与 rewind_ticks 则记录本次游戏结算的结果与使用的历史时间偏移。
struct BallisticEvent {
    SimFxEvent fx{};
    std::uint8_t damage = 0;
    std::uint8_t rewind_ticks = 0;
};

} // namespace sim
