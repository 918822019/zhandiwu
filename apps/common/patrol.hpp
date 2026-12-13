#pragma once

#include "sim/sim_world.hpp"
#include <cstddef>
#include <cstdint>

// 读这份巡逻脚本时，先分清“把人放进场景”和“每步替他按键”。
// 沙盒开局时调用 SpawnPatrolBots 摆好队伍。随后每个模拟步调用 PatrolInput，
// 再把它返回的按键交给世界模拟，实际走了多远、能不能跳起来都由模拟决定。

void SpawnPatrolBots(sim::SimWorld& world, std::size_t count);
SimInputCmd PatrolInput(std::uint64_t tick, std::size_t slot_id);
