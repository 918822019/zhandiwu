#pragma once

#include "sim/sim_world.hpp"
#include <algorithm>
#include <array>
#include <stdexcept>

// 独服和没有动作包时的离线沙盘都用这份规则。每队只读自己一侧的坐标，不依赖地图名。
// 开局时算好位置，不在每个模拟步里重复分格。
class TeamSpawnPoints {
public:
    TeamSpawnPoints(const sim::SimWorld& world, std::size_t team) {
        for (const auto& point : world.MapLocalSpawns()) {
            if (point.team == team) points[count++] = point.position;
        }
        // 精确点排在最前面。其余人使用出生区的格子，每个区分成 8 行 8 列，多区轮流取点。
        constexpr int side = 8;
        for (int cell = 0; cell < side * side && count < points.size(); ++cell) {
            for (const auto& zone : world.MapSpawnZones()) {
                if (zone.team != team || count == points.size()) continue;
                const auto& half = zone.half_extent;
                // half 是从中心到边缘的距离。算出每格宽度后，从左下角出发，多走半格就是格子中心。
                const float dx = 2 * half.x / side, dz = 2 * half.z / side;
                const sim::Vec3 pos{
                    zone.center.x - half.x + (float(cell % side) + 0.5f) * dx,
                    zone.center.y + std::min(0.1f, half.y),
                    zone.center.z - half.z + (float(cell / side) + 0.5f) * dz
                };
                // 跳过离精确点太近的格子，避免两人出生时叠在一起。
                const float gap = std::min({0.75f, dx, dz});
                const bool taken = std::any_of(points.begin(), points.begin() + count, [&](sim::Vec3 p) {
                    const float x = p.x - pos.x, z = p.z - pos.z;
                    return x * x + z * z < gap * gap;
                });
                if (!taken) points[count++] = pos;
            }
        }
    }

    // 只有少量精确点且没有出生区时，人数超过点数就从本队第一个点重新开始。
    sim::Vec3 At(std::size_t index) const {
        if (!count) throw std::runtime_error("Missing team spawn");
        return points[index % count];
    }

private:
    std::array<sim::Vec3, sim::kMaxPlayers> points{};
    std::size_t count = 0;
};
