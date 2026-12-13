#pragma once

#include "client/player_presentation.hpp"
#include "sim/types.hpp"

namespace sim::ffi {

// 快照默认用模拟坐标。宿主选择厘米时要换轴，只有位置需要换算长度，方向不缩放。
Vec3 ReadXYZ(const float (&values)[3], SimCoordSystem coords = SIM_COORD_RH_YUP_METERS, bool point = true);
bool IsFinite(Vec3 pos);
void ExportXYZ(float* out, Vec3 v, SimCoordSystem coords, bool point = true);
void ExportQuaternion(float* out, std::uint16_t yaw, std::uint16_t pitch, SimCoordSystem coords);

// 读快照时把本机独有的战术信息补回去。反向写出公共字段时复用服务端的同一个函数。
CharacterState ReadLocalState(const SimPlayerSnapshot& player, const SimTacticalSnapshot* tactical,
                              std::uint64_t tick);
using sim::WritePlayerSnapshot;

} // namespace sim::ffi
