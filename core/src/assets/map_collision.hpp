// 把地图里描述物体大小和轮廓的数据，转换成物理引擎用来判断碰撞的形状。
#pragma once

#include "map_data.hpp"

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>

#include <algorithm>
#include <array>
#include <stdexcept>

namespace sim {

// 物理世界和界面翻越提示都要读盒子或凸包。这里统一构造局部形状，
// 调用者再放到地图中的位置。只在加载时创建，逐步查询复用已经建好的形状。
inline JPH::ShapeRefC MakeMapShape(const MapGeometry& geometry) {
    // 没有顶点时按盒子处理，三个半尺寸就是长、宽、高各自的一半。
    if (geometry.vertex_count == 0) {
        const auto& extent = geometry.box.half_extent;
        // 盒子的圆角不能超过最薄一边所允许的范围。
        const float margin = std::min({0.05f, extent.x * 0.5f, extent.y * 0.5f, extent.z * 0.5f});
        return new JPH::BoxShape({extent.x, extent.y, extent.z}, margin);
    }

    // 顶点是相对中心的局部坐标，Jolt 根据这些点包出凸形边界。
    std::array<JPH::Vec3, kMaxHullVertices> points;
    for (std::size_t i = 0; i < geometry.vertex_count; ++i) {
        const auto p = geometry.vertices[i];
        points[i] = {p.x, p.y, p.z};
    }
    JPH::ConvexHullShapeSettings settings(points.data(), geometry.vertex_count);
    settings.SetEmbedded();
    const auto result = settings.Create();
    // 顶点无法围成有效的凸包时，通知加载方地图有误，避免场景中凭空少一块障碍。
    if (result.HasError()) {
        throw std::invalid_argument("Invalid SMAP convex hull");
    }
    return result.Get();
}

} // namespace sim
