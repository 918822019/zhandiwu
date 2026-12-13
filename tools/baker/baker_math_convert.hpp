#pragma once
#include <array>
#include <cstdint>
#include <vector>

namespace bf::baker {
// 同一种三维数可以表示位置、长度或方向。Vec3 不记录单位，调用者要区分名字中的 cm（厘米）和 m（米）。
struct Vec3 { float x{}, y{}, z{}; };
// 同坐标系下，点加位移得到新点，两点相减得到位移。乘标量可同时缩放三个分量。
Vec3 operator+(Vec3 a, Vec3 b);
Vec3 operator-(Vec3 a, Vec3 b);
Vec3 operator*(Vec3 a, float s);
// 点积可量出两个向量是否同向，叉积可用两条边求三角形面的法向；凸包校验会用这两者判断内外。
float Dot(Vec3 a, Vec3 b);
Vec3 Cross(Vec3 a, Vec3 b);
// 排除 NaN 和无穷大，避免后面的大小比较失效。
bool Finite(Vec3 v);

// 在 UE 里 X 向前、Y 向右、Z 向上，模拟里这三个方向依次是 Z、X、Y。
// 位置和半尺寸都按 (Y, Z, X) × 0.01 换算。例如 (100, 200, 300) 厘米变成 (2, 3, 1) 米。
Vec3 UeToSim(Vec3 cm);
// 逆变换按 (Z, X, Y) × 100 还原。可对照核心导出画面位置时的 ExportXYZ。
Vec3 SimToUe(Vec3 m);
// 单位方向只换轴，长度应保持为 1。若再乘 0.01，单位向量就缩短成原来的百分之一了。
Vec3 UeDirectionToSim(Vec3 v);

// 例如 {0, 1, 3} 表示依次连接 vertices 数组中的第 0、1、3 号点。
using Triangle = std::array<std::uint32_t, 3>;
// 网格由顶点坐标和三角形组成。每个三角形存三个顶点下标；同样三个点若交换顺序，算出的面法线就会反向。
struct Mesh {
    std::vector<Vec3> vertices;
    std::vector<Triangle> triangles;
};
// 与坐标轴对齐的包围盒（AABB）只需记录三个方向的最小和最大值，后续用它估算建筑部件之间的支撑关系。
struct Aabb { Vec3 min, max; };
// 逐轴取极值，不改变输入单位。传给支撑求解器前应已换成米。
Aabb Bounds(const std::vector<Vec3>& vertices);
// 输入的是中心到各个面的距离。若盒子总高 200 厘米，half_extent_cm.z 应填 100。
Mesh MakeUeBox(Vec3 center_cm, Vec3 half_extent_cm);
// UE 源面按外侧看顺时针排列。复制网格后依次换轴换单位、翻转绕序、检查闭合凸体。
Mesh BakeUeMesh(const Mesh& source);
// 只把每个三角形的 (a,b,c) 改成 (a,c,b)，顶点坐标保持原样。
void FlipWinding(Mesh& mesh);
// 要求输入是模拟坐标中的封闭凸网格。检查不改动网格，顶点无效、缺面、法线朝内等情况会抛出异常。
void ValidateOutwardConvex(const Mesh& mesh);
} // namespace bf::baker
