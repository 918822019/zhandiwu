#include "map_spawns.hpp"

#include <algorithm>
#include <stdexcept>

// 根据地图预设的精确出生点与出生区，按队预先生成不重叠的网格出生位置。
// 开局一次性算好写入数组，避免 60 Hz 模拟步内做多余的遍历和堆分配。
TeamSpawnPoints::TeamSpawnPoints(const sim::SimWorld& world, std::size_t team) {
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

sim::Vec3 TeamSpawnPoints::At(std::size_t index) const {
    if (!count) throw std::runtime_error("Missing team spawn");
    return points[index % count];
}
