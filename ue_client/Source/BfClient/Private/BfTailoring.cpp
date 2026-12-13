// 这里用一圈圈截面生成三维模型，供第一人称手臂和场景中的人物共用。
#include "BfTailoring.h"

#include "Engine/StaticMesh.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshDescription.h"
#include "MeshUVChannelInfo.h"
#include "StaticMeshAttributes.h"
#include "UObject/Package.h"

#include <initializer_list>

namespace BfTailoring
{
namespace
{
// 想象把衣袖横着切开，每个截面都能单独调宽、压扁或偏向一侧。
struct FRing
{
    // 沿中心线排一圈圈横截面，每圈记录位置、两个方向的半径和偏移量。
    double Along, RadiusA, RadiusB;
    double OffsetA = 0, OffsetB = 0;
};

// 把相邻两圈的点连接成三角形，再封住两端，就得到能被 UE 绘制的静态网格。
// Roundness 控制轮廓圆滑程度，Segments 控制每圈分成几段，Gather 给衣料表面增加起伏。
UStaticMesh* Loft(std::initializer_list<FRing> Cut, double Roundness, bool bAlongX,
                  int32 Segments = 16, double Gather = 0.)
{
    FMeshDescription MeshData;
    FStaticMeshAttributes Attr(MeshData);
    Attr.Register();
    const auto Positions = Attr.GetVertexPositions();
    const auto Normals = Attr.GetVertexInstanceNormals();
    const auto Tangents = Attr.GetVertexInstanceTangents();
    const auto Signs = Attr.GetVertexInstanceBinormalSigns();
    const auto Colors = Attr.GetVertexInstanceColors();
    auto UVs = Attr.GetVertexInstanceUVs();
    UVs.SetNumChannels(1);
    const FPolygonGroupID Group = MeshData.CreatePolygonGroup();
    const FName MaterialSlot(TEXT("Surface"));
    Attr.GetPolygonGroupMaterialSlotNames()[Group] = MaterialSlot;
    const int32 Count = static_cast<int32>(Cut.size());
    const auto Axis = [bAlongX](double A, double B, double Z) {
        return bAlongX ? FVector(Z, A, B) : FVector(A, B, Z);
    };
    const auto Power = [Roundness](double N) {
        return FMath::Abs(N) < 1.e-7 ? 0. : FMath::Sign(N) * FMath::Pow(FMath::Abs(N), Roundness);
    };
    // 先选第几圈，再按角度找出圈上的一个点。让相邻几圈的起伏错开，表面就有了褶皱。
    const auto Point = [&](int32 Row, int32 Segment) {
        const FRing& R = Cut.begin()[Row];
        const double T = 2. * UE_DOUBLE_PI * Segment / Segments;
        const double Wrinkle = 1. + Gather * (FMath::Cos(4.*T + Row*.8) + .5*FMath::Sin(7.*T - Row*.5));
        return Axis(R.OffsetA + R.RadiusA * Power(FMath::Cos(T)) * Wrinkle,
                    R.OffsetB + R.RadiusB * Power(FMath::Sin(T)) * Wrinkle, R.Along);
    };
    const auto Vertex = [&](const FVector& P, const FVector& Normal, const FVector& Tangent, float U, float V) {
        const FVertexID Id = MeshData.CreateVertex();
        Positions[Id] = FVector3f(P);
        const auto Corner = MeshData.CreateVertexInstance(Id);
        Normals[Corner] = FVector3f(Normal);
        Tangents[Corner] = FVector3f(Tangent);
        Signs[Corner] = 1.f;
        Colors[Corner] = FVector4f(1, 1, 1, 1);
        UVs.Set(Corner, 0, FVector2f(U, V));
        return Corner;
    };
    const auto Triangle = [&](FVertexInstanceID A, FVertexInstanceID B, FVertexInstanceID C) {
        const FVertexInstanceID V[] = {A, B, C};
        MeshData.CreateTriangle(Group, MakeArrayView(V));
    };
    TArray<FVertexInstanceID> Surface;
    Surface.Reserve(Count * (Segments + 1));
    for (int32 R = 0; R < Count; ++R)
    {
        // 每圈首尾两点在空间中重合，却分别对应贴图的左右边缘，让图案能绕满一圈。
        for (int32 I = 0; I <= Segments; ++I)
        {
            const FVector P = Point(R, I);
            const FVector T = (Point(R, I+1) - Point(R, I-1)).GetSafeNormal();
            // Normalize each incident edge first so a long panel cannot erase
            // a short bevel when their face normals are averaged.
            // 先把两条边的方向向量都缩放到单位长度，再相加。这样短小的斜面也能影响表面的明暗过渡。
            const FVector V = (P - Point(FMath::Max(0, R-1), I)).GetSafeNormal()
                            + (Point(FMath::Min(Count-1, R+1), I) - P).GetSafeNormal();
            const FVector N = (T ^ V).GetSafeNormal();
            const int32 K = Surface.Add(Vertex(P, N, T, float(I) / Segments, float(Cut.begin()[R].Along + 50.) * .01f));
            if (R && I)
            {
                const int32 Last = K - Segments - 1;
                Triangle(Surface[Last-1], Surface[K-1], Surface[K]);
                Triangle(Surface[Last-1], Surface[K], Surface[Last]);
            }
        }
    }
    // 把首尾两圈的中心分别连到各自的边缘，用扇形排布的三角形封住两个端面。
    for (int32 R : {0, Count - 1})
    {
        const auto& Ring = Cut.begin()[R];
        const FVector N = Axis(0, 0, R ? 1. : -1.);
        const FVector T = Axis(1, 0, 0);
        const auto Center = Vertex(Axis(Ring.OffsetA, Ring.OffsetB, Ring.Along), N, T, .5f, .5f);
        FVertexInstanceID Prev;
        for (int32 I = 0; I <= Segments; ++I)
        {
            const double Angle = 2. * UE_DOUBLE_PI * I / Segments;
            const auto V = Vertex(Point(R,I), N, T, float(.5 + .5*FMath::Cos(Angle)), float(.5 + .5*FMath::Sin(Angle)));
            if (I) Triangle(Center, R ? V : Prev, R ? Prev : V);
            Prev = V;
        }
    }
    // 网格只在运行期间使用。快速构建会跳过编辑器的贴图密度计算，这里用首尾截面的间距补上。
    auto* MeshObject = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
    auto& Slot = MeshObject->GetStaticMaterials().Emplace_GetRef(UMaterial::GetDefaultMaterial(MD_Surface), MaterialSlot);
    // Runtime fast builds skip the editor's UV-density bake. Channel 0 maps
    // one V repeat over the full length of the loft, before component scale.
    Slot.UVChannelData = FMeshUVChannelInfo(0.f);
    Slot.UVChannelData.LocalUVDensities[0] = float((Cut.end()-1)->Along - Cut.begin()->Along);
    UStaticMesh::FBuildMeshDescriptionsParams Params;
    Params.bMarkPackageDirty = false;
    Params.bCommitMeshDescription = false;
    Params.bFastBuild = true;
    if (!MeshObject->BuildFromMeshDescriptions({&MeshData}, Params)) return nullptr;
    const auto& UVInfo = MeshObject->GetStaticMaterials()[0].UVChannelData;
    if (!ensure(UVInfo.IsInitialized() && UVInfo.LocalUVDensities[0] > 0.f)) return nullptr;
    return MeshObject;
}

// 按模板选出一组截面。比如衣袖从一端到另一端逐渐收窄，中间几圈的宽窄变化形成衣褶。
UStaticMesh* CutMesh(EPattern Pattern)
{
    using P = EPattern;
    switch (Pattern)
    {
    case P::Sandbag:
        // 沿高度从下往上排截面。宽底收向窄顶，上缘稍微外翻，像受压后隆起的布缝。
        return Loft({{-50,42,43},{-40,50,50},{-23,49,49},{25,40,43},{36,42,45},{43,39,42},{50,32,35}},
                    .30, false, 16, .025);
    case P::Chamfer:
        return Loft({{-50,40,40},{-45,48,48},{-40,50,50},{40,50,50},{45,48,48},{50,40,40}}, .25, false, 20);
    case P::Casing:
        return Loft({{-50,40,39},{-48,48,46},{-44,50,50},{32,50,50},{45,47,46},{49,42,43},{50,36,40}}, .36, true, 24);
    case P::Stock:
        return Loft({{-50,41,45,0,-9},{-47,49,48,0,-8},{-33,50,46,0,-5},{-15,45,37,0,5},
                     {1,37,26,0,12},{17,35,25,0,14},{35,41,34,0,10},{50,43,38,0,12}}, .66, true, 24);
    case P::ForeEnd:
        return Loft({{-50,45,40},{-48,50,50},{-36,50,50},{-11,48,48},{16,46,42,0,5},
                     {38,43,38,0,8},{47,40,36,0,9},{50,31,27,0,12}}, .65, true, 24);
    case P::Ribbed:
        return Loft({{-50,39,39},{-45,47,47},{-41,50,50},{-38,50,50},{-34,45,45},
                     {34,45,45},{38,50,50},{41,50,50},{45,47,47},{50,39,39}}, 1., true, 24);
    case P::Glove:
        return Loft({{-50,31,33},{-46,36,40},{-18,45,46,0,2},{8,50,49,0,1},
                     {27,49,47},{40,42,43,0,-4},{48,32,29,0,-9},{50,26,16,0,-11}}, .68, true, 20, .017);
    case P::Digit:
        return Loft({{-50,19,18},{-44,38,38},{-29,50,50},{-7,48,47},{-1,46,43},
                     {8,48,46},{27,46,42,0,-4},{42,35,33,0,-8},{50,12,12,0,-10}}, .86, true, 16);
    case P::Sleeve:
        return Loft({{-50,37,39},{-45,48,46},{-39,50,50},{-30,45,48},{-25,47,48},{-21,41,43},
                     {-17,46,47},{-7,44,46},{-3,46,48},{3,42,43},{13,43,44},{20,38,40},
                     {23,41,41},{28,39,42},{32,35,36},{36,38,39},{44,37,38},{50,29,30}}, .96, true, 16, .044);
    case P::Cuff:
        return Loft({{-50,39,40},{-44,48,50},{-34,48,50},{-27,46,47},{26,43,45},
                     {32,45,46},{43,44,46},{50,39,40}}, .9, true, 20, .012);
    case P::Jacket:
        return Loft({{-50,42,44},{-42,47,45},{-31,42,41,1},{-21,40,39,1},{-16,44,41,1},
                     {-8,45,42,2},{14,50,45,2},{30,49,50},{38,46,49},{43,36,42},{50,25,22}}, .77, false, 16, .018);
    case P::Thigh:
        return Loft({{-50,35,33,7},{-44,41,38,7},{-39,38,36,7},{-30,45,41,4},
                     {-18,41,38,2},{-2,44,44},{29,50,50,-2},{43,48,47,-2},{50,39,40}}, .85, false, 12, .034);
    case P::Shin:
        return Loft({{-50,31,33},{-37,37,35},{-20,41,39,-5},{3,45,46,-5},{21,42,42,-3},
                     {26,49,48},{32,45,42},{40,49,48,4},{50,38,38,6}}, .87, false, 12, .032);
    case P::Boot:
        return Loft({{-50,49,49},{-39,50,50},{-35,48,48},{-13,47,49},{1,40,46,-5},
                     {10,31,42,-15},{24,26,41,-19},{43,24,40,-20},{50,23,38,-20}}, .66, false, 16);
    case P::Helmet:
        return Loft({{-50,48,49},{-45,50,50},{-39,49,49},{-23,43,44,-1},{9,40,41,-1},
                     {25,35,36,-1},{41,25,26,-1},{48,14,15,-1},{50,6,6,-1}}, .97, false, 20);
    case P::Head:
        return Loft({{-50,20,24,14},{-35,33,36,8},{-12,43,43,4},{4,48,48,2},
                     {21,49,49},{35,44,43},{47,29,27},{50,18,19}}, .83, false);
    default: return nullptr;
    }
}
}

// 调用方只需指定形状。这里在游戏线程上查找已有网格，需要时才生成一份。
UStaticMesh* Mesh(EPattern Pattern)
{
    check(IsInGameThread());
    // 弱引用保留查找入口，多个角色可共用同一个网格。若 UE 已回收它，下一次取用时重新生成。
    static TWeakObjectPtr<UStaticMesh> Shapes[static_cast<uint8>(EPattern::Count)];
    TWeakObjectPtr<UStaticMesh>& Entry = Shapes[static_cast<uint8>(Pattern)];
    if (!Entry.IsValid()) Entry = CutMesh(Pattern);
    return Entry.Get();
}
}
