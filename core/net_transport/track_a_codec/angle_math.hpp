#pragma once

// ============================================================================
// 文件导读：网络层专用的轻量级确定性三角函数（弧度 -> sin / cos）
// ----------------------------------------------------------------------------
// 为什么不直接调用标准库 std::sin / std::cos？
//   1. 网络层可独立于物理引擎编译，减少跨模块依赖。
//   2. 不同平台或编译器的标准库三角函数末位精度可能有微小差异；手写固定阶数
//      多项式逼近可以保证纯数学逻辑透明、无平台库差异，供 AOI 视野方向计算使用。
// ============================================================================

#include <numbers>

namespace bf::net::detail {

// 计算角度（单位：弧度）的正弦值。输入来自量化视角或测试中的有限圈数。
// 做法：先减去最近的半圈（π 的整数倍），把角度折算到 [-π/2, π/2]，每多转半圈符号取反。
inline double AngleSin(double radians) {
    constexpr double pi = std::numbers::pi_v<double>;
    const int half_turns = int(radians / pi + (radians < 0 ? -0.5 : 0.5));
    const double x = radians - half_turns * pi;
    // 用霍纳法则固定计算到泰勒展开第 17 次幂（x - x³/3! + x⁵/5! …），从高次往低次累乘 x²。
    const double square = x * x;
    double factor = 1.0;
    for (int i = 17; i >= 3; i -= 2)
        factor = 1.0 - square * factor / (i * (i - 1));
    return (half_turns % 2 ? -x : x) * factor;
}

// 计算角度（单位：弧度）的余弦值，直接利用恒等式 cos(x) = sin(x + π/2)。
inline double AngleCos(double radians) {
    return AngleSin(radians + std::numbers::pi_v<double> / 2);
}

} // namespace bf::net::detail
