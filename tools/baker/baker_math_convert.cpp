#include "baker_math_convert.hpp"
#include "bf_format/smap_format.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>

namespace bf::baker {
// 中心加局部偏移得到顶点位置，两个输入须使用相同的单位和坐标轴。
Vec3 operator+(Vec3 a, Vec3 b) { return {a.x+b.x,a.y+b.y,a.z+b.z}; }
// 两点逐轴相减得到位移，用于构造边向量或度量位置误差。
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x-b.x,a.y-b.y,a.z-b.z}; }
// 三个分量乘同一倍率。换算长度单位或取半尺寸时共用这条运算。
Vec3 operator*(Vec3 a, float s) { return {a.x*s,a.y*s,a.z*s}; }
// 点积可以比较向量方向；位移与自身点乘即距离平方，可省去开平方。
float Dot(Vec3 a, Vec3 b) { return a.x*b.x+a.y*b.y+a.z*b.z; }
// 两条边的叉积垂直于三角形面。交换输入顺序会使结果反向，可用它检查顶点绕序。
Vec3 Cross(Vec3 a, Vec3 b) {
    return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};
}
// 任一分量不是有限实数就返回 false，防止无穷大或非数进入包围盒计算。
bool Finite(Vec3 v) { return std::isfinite(v.x)&&std::isfinite(v.y)&&std::isfinite(v.z); }
// (X,Y,Z) 循环换位为 (Y,Z,X) 的行列式为 +1，本身不会镜像空间。翻面是为了适配源网格的绕序约定。
// UE 中 X 向前、Z 向上，核心中 Z 向前、Y 向上。UE 中向上 100 厘米的位置 (0,0,100) 会变成核心的 (0,1,0) 米。
// 方向只交换轴；带长度的位置还要乘 0.01。三角形面的约定由下面的 FlipWinding 单独处理。
Vec3 UeDirectionToSim(Vec3 v) { return {v.y,v.z,v.x}; }
// 带长度的量先换轴再乘 0.01，将输入的 UE 厘米换成模拟米。
Vec3 UeToSim(Vec3 cm) { return UeDirectionToSim(cm)*0.01f; }
// 做回程换算：模拟 Z 放入 UE X，模拟 X 放入 UE Y，模拟 Y 放入 UE Z，再将米换回厘米。
Vec3 SimToUe(Vec3 m) { return Vec3{m.z,m.x,m.y}*100.0f; }
// 取三个轴各自的最小和最大坐标。轴对齐包围盒可包住一个倾斜或不规则物体，尺寸一般大于物体本身。
Aabb Bounds(const std::vector<Vec3>& vertices) {
    if (vertices.empty()) throw std::invalid_argument("empty vertex list");
    Aabb b{vertices.front(),vertices.front()};
    for (Vec3 p:vertices) {
        if (!Finite(p)) throw std::invalid_argument("non-finite vertex");
        b.min={std::min(b.min.x,p.x),std::min(b.min.y,p.y),std::min(b.min.z,p.z)};
        b.max={std::max(b.max.x,p.x),std::max(b.max.y,p.y),std::max(b.max.z,p.z)};
    }
    return b;
}
// 中心到每个轴的两端各差一个半尺寸。三位二进制编号分别选择 X、Y、Z 方向的正负，可稳定地生成八个角和六个面。
Mesh MakeUeBox(Vec3 c, Vec3 h) {
    if (!Finite(c)||!Finite(h)||h.x<=0||h.y<=0||h.z<=0)
        throw std::invalid_argument("invalid UE box");
    Mesh m;
    for (int i=0;i<8;++i)
        m.vertices.push_back(c+Vec3{(i&1)?h.x:-h.x,(i&2)?h.y:-h.y,(i&4)?h.z:-h.z});
    // 这里故意生成 UE 源绕序。以底面 {0,1,3} 为例，直接做叉积指向盒内，烘焙后才朝外。
    m.triangles={{0,1,3},{0,3,2},{4,6,7},{4,7,5},{0,4,5},{0,5,1},
                 {2,3,7},{2,7,6},{0,2,6},{0,6,4},{1,5,7},{1,7,3}};
    return m;
}
// 交换每个面的第二、第三个顶点索引，使面反向，同时保留顶点位置与三角形数量。
void FlipWinding(Mesh& mesh) {
    for (Triangle& t:mesh.triangles) std::swap(t[1],t[2]);
}
// 运行前先检查尺寸、顶点和面，再判断几何是否封闭、朝外且为凸体。任何一项不满足就拒绝烘焙。
void ValidateOutwardConvex(const Mesh& mesh) {
    const auto b=Bounds(mesh.vertices);
    // 顶点数量必须能放进地图读取器预留的数组。
    if (mesh.vertices.size() < 4 || mesh.vertices.size() > bf_format::kMaxHullVertices || mesh.triangles.size() < 4)
        throw std::invalid_argument("convex mesh needs 4..32 vertices and closed faces");
    const Vec3 size=b.max-b.min;
    if (std::min({size.x,size.y,size.z}) < 2 * bf_format::kSmapMinHalfExtent)
        throw std::invalid_argument("degenerate bounds");
    for (std::size_t i=0;i<mesh.vertices.size();++i)
        for (std::size_t j=0;j<i;++j) {
            const Vec3 delta=mesh.vertices[i]-mesh.vertices[j];
            if (Dot(delta,delta)<1e-12f) throw std::invalid_argument("duplicate mesh vertex");
        }
    Vec3 center{};
    for (auto p:mesh.vertices) center=center+p;
    center=center*(1.0f/static_cast<float>(mesh.vertices.size()));
    // 封闭凸体的每条边应由两个面以相反方向共用。先按无向边归组，再分别统计两种方向，可以找出缺面和接反的面。
    std::map<std::pair<std::uint32_t,std::uint32_t>,std::array<int,2>> edges;
    std::vector<bool> used(mesh.vertices.size());
    for (const auto& t:mesh.triangles) {
        for (auto i:t) {
            if (i>=mesh.vertices.size()) throw std::invalid_argument("face index out of bounds");
            used[i]=true;
        }
        const auto a=mesh.vertices[t[0]], q=mesh.vertices[t[1]], r=mesh.vertices[t[2]];
        auto n=Cross(q-a,r-a);
        const float len=std::sqrt(Dot(n,n));
        if (!(len>1e-9f)) throw std::invalid_argument("degenerate triangle");
        n=n*(1.0f/len);
        // 从面上一点指向中心的向量应与外法线反向。再对每个顶点检查一次，凸体的其余顶点都应在这个面的内侧或面上。
        if (!(Dot(n,center-a)<-1e-6f)) throw std::invalid_argument("inward or flat triangle");
        for (auto p:mesh.vertices)
            if (Dot(n,p-a)>1e-4f) throw std::invalid_argument("non-convex face");
        for (int i=0;i<3;++i) {
            const auto u=t[i], v=t[(i+1)%3];
            auto& edge=edges[{std::min(u,v),std::max(u,v)}];
            ++edge[u<v?0:1];
        }
    }
    for (const auto& [key,count]:edges)
        if (count[0]!=1||count[1]!=1) throw std::invalid_argument("non-manifold mesh edge");
    if (std::find(used.begin(),used.end(),false)!=used.end())
        throw std::invalid_argument("unused vertex");
}
// 返回转换后的副本，源网格仍保持 UE 坐标和原索引顺序，可用于编辑或与烘焙结果对照。
Mesh BakeUeMesh(const Mesh& source) {
    Mesh m=source;
    for (auto& v:m.vertices) v=UeToSim(v);
    FlipWinding(m);
    ValidateOutwardConvex(m);
    return m;
}
} // namespace bf::baker
