#pragma once

namespace sim {

// 专门计算渲染四元数的半角。16 位角度换算后的弧度范围是 [0, π]。
void SinCos(float radians, float& out_sin, float& out_cos) noexcept;

} // namespace sim
