#include "sim/deterministic_math.hpp"

#include <cmath>

namespace sim {

// Wave 11A 的渲染导出只依赖标准 C++。在 sim_core 中保留 Wave 9 的 SinCos 入口，
// 使用 Jolt 5.2 相同的 Cephes 单精度多项式与求值顺序，旧回放的每一位都要对齐。
void SinCos(float radians, float& out_sin, float& out_cos) noexcept {
    // 先找最近的直角，再分三次减去它，避免一次减法丢掉接近 90° 时的微小偏差。
    const float quadrant = std::floor(radians * 0.6366197723675814f + 0.5f);
    const float x = ((radians - quadrant * 1.5703125f) - quadrant * 0.0004837512969970703125f)
                    - quadrant * 7.549789948768648e-8f;
    const float z = x * x;
    const float s = ((-1.9515295891e-4f * z + 8.3321608736e-3f) * z - 1.6666654611e-1f) * z * x + x;
    const float c = ((2.443315711809948e-5f * z - 1.388731625493765e-3f) * z +
                     4.166664568298827e-2f) * z * z - 0.5f * z + 1.0f;
    // 还原到原来的象限。多转 90° 要交换正余弦，多转 180° 则两个数都取反。
    out_sin = quadrant == 0 ? s : quadrant == 1 ? c : -s;
    out_cos = quadrant == 0 ? c : quadrant == 1 ? -s : -c;
}

} // namespace sim
