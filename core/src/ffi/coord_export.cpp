#include "coord_export.hpp"
#include "sim/deterministic_math.hpp"

#include <cmath>
#include <numbers>

namespace sim::ffi {

Vec3 ReadXYZ(const float (&values)[3], SimCoordSystem coords, bool point) {
    if (coords == SIM_COORD_LH_ZUP_CENTIMETERS) {
        // 反过来读宿主坐标时，依次取 Y、Z、X，还原为模拟里的 X、Y、Z。
        const Vec3 v{values[1], values[2], values[0]};
        return point ? Vec3{v.x / 100.0f, v.y / 100.0f, v.z / 100.0f} : v;
    }
    return {values[0], values[1], values[2]};
}

// 任一分量是无穷或非数值就返回假，避免把无效位置送进渲染数组。
bool IsFinite(sim::Vec3 pos) {
    return std::isfinite(pos.x) && std::isfinite(pos.y) && std::isfinite(pos.z);
}

void ExportXYZ(float* out, sim::Vec3 v, SimCoordSystem coords, bool point) {
    if (coords == SIM_COORD_LH_ZUP_CENTIMETERS) {
        // Xue=Zsim, Yue=Xsim, Zue=Ysim。长度只在位置导出时缩放。
        v = {v.z, v.x, v.y};
        if (point) {
            v = {v.x * 100.0f, v.y * 100.0f, v.z * 100.0f};
        }
    }
    out[0] = v.x;
    out[1] = v.y;
    out[2] = v.z;
}

void ExportQuaternion(float* out, std::uint16_t yaw, std::uint16_t pitch, SimCoordSystem coords) {
    // 一整圈用 65536 份表示。四元数使用半角，所以这里乘以 π 除以 65536。
    constexpr float half_turn_unit = std::numbers::pi_v<float> / 65536.0f;
    float sy, cy, sp, cp;
    // 只在导出画面时求半角，不把渲染计算传回模拟。
    sim::SinCos(float(yaw) * half_turn_unit, sy, cy);
    sim::SinCos(float(pitch) * half_turn_unit, sp, cp);
    // 每两个平方先相加，再把两组相加。保留原来向量归一化的舍入顺序。
    const float x = -cy * sp, y = sy * cp, z = sy * sp, w = cy * cp;
    const float length = std::sqrt((x*x + y*y) + (z*z + w*w));
    // 前三个数跟方向一起换轴，第四个数只表示旋转大小。
    ExportXYZ(out, {x / length, y / length, z / length}, coords, false);
    out[3] = w / length;
}

// 首次接管角色和日常对账都用这份转换。同一条服务端记录只需换算一次字段含义，步号由调用方按对应时间轴展开。
sim::CharacterState ReadLocalState(const SimPlayerSnapshot& player, const SimTacticalSnapshot* tactical,
                                   std::uint64_t tick) {
    return {
        .tick = tick, .position = ReadXYZ(player.pos), .linear_velocity = ReadXYZ(player.vel),
        .ground_status = static_cast<sim::GroundStatus>(player.ground_status),
        .active = player.active != 0, .health = player.health, .crouched = player.stance != 0,
        .yaw_q16 = player.yaw_q16,
        .respawn_timer_ticks = tactical ? tactical->respawn_ticks : std::uint16_t(0),
        .pitch_q16 = player.pitch_q16, .tactical = tactical ? tactical->local : SimTacticalState{}
    };
}

} // namespace sim::ffi
