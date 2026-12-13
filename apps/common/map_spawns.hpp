#pragma once

#include "sim/sim_world.hpp"
#include <array>
#include <cstddef>

// 独服和没有动作包时的离线沙盘都用这份规则。每队只读自己一侧的坐标，不依赖地图名。
// 开局时算好位置，不在每个模拟步里重复分格。
class TeamSpawnPoints {
public:
    TeamSpawnPoints(const sim::SimWorld& world, std::size_t team);

    // 只有少量精确点且没有出生区时，人数超过点数就从本队第一个点重新开始。
    sim::Vec3 At(std::size_t index) const;

private:
    std::array<sim::Vec3, sim::kMaxPlayers> points{};
    std::size_t count = 0;
};
