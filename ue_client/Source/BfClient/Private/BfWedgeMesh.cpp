// 烘焙器用六个角描述坡道。这里生成一次封闭的三角柱，坡面、两侧和高端都能从外面看到。
#include "BfBattlefield.h"

#include "Engine/StaticMesh.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshDescription.h"
#include "MeshUVChannelInfo.h"
#include "StaticMeshAttributes.h"
#include "UObject/Package.h"

UStaticMesh* BfBattlefield::BuildWedgeMesh()
{
    // 与烘焙器 MakeUeWedge 的 +X 方向一致。0、2 是坡脚，4、5 是坡顶，1、3 在坡顶正下方。
    const FVector3f Points[] = {
        {-50, -50, -50}, {50, -50, -50}, {-50, 50, -50}, {50, 50, -50},
        {50, -50, 50}, {50, 50, 50}
    };
    const int32 Triangles[][3] = {
        {0, 1, 3}, {0, 3, 2}, // 底面
        {1, 4, 5}, {1, 5, 3}, // 高端
        {0, 4, 1}, {2, 3, 5}, // 两侧
        {0, 2, 5}, {0, 5, 4}  // 斜面
    };

    FMeshDescription Data;
    FStaticMeshAttributes Attributes(Data);
    Attributes.Register();
    const auto Positions = Attributes.GetVertexPositions();
    const auto Normals = Attributes.GetVertexInstanceNormals();
    const auto Tangents = Attributes.GetVertexInstanceTangents();
    const auto Signs = Attributes.GetVertexInstanceBinormalSigns();
    const auto Colors = Attributes.GetVertexInstanceColors();
    auto UVs = Attributes.GetVertexInstanceUVs();
    UVs.SetNumChannels(1);
    const FPolygonGroupID Group = Data.CreatePolygonGroup();
    const FName Surface(TEXT("Surface"));
    Attributes.GetPolygonGroupMaterialSlotNames()[Group] = Surface;
    FVertexID Vertices[UE_ARRAY_COUNT(Points)];
    for (int32 I = 0; I < int32(UE_ARRAY_COUNT(Points)); ++I) {
        Vertices[I] = Data.CreateVertex();
        Positions[Vertices[I]] = Points[I];
    }
    for (const auto& Tri : Triangles) {
        // 一个角可以属于多个面。每个面单独保存朝外的法线，坡顶才会有清楚的折边。
        const FVector3f A = Points[Tri[0]];
        const FVector3f Normal = ((Points[Tri[2]] - A) ^ (Points[Tri[1]] - A)).GetSafeNormal();
        const FVector3f U = FMath::Abs(Normal.Y) > .9f ? FVector3f::ForwardVector : FVector3f::RightVector;
        const FVector3f V = Normal ^ U;
        FVertexInstanceID Corners[3];
        for (int32 I = 0; I < 3; ++I) {
            const auto Corner = Data.CreateVertexInstance(Vertices[Tri[I]]);
            Corners[I] = Corner;
            Normals[Corner] = Normal;
            Tangents[Corner] = U;
            Signs[Corner] = 1.f;
            Colors[Corner] = FVector4f(1, 1, 1, 1);
            const FVector3f Point = Points[Tri[I]] * .01f;
            UVs.Set(Corner, 0, FVector2f(Point | U, Point | V));
        }
        Data.CreateTriangle(Group, MakeArrayView(Corners));
    }

    // 只在内存里建网格，不生成工程资产。快速构建跳过贴图密度烘焙，手动登记一米对应一格纹理。
    auto* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
    auto& Slot = Mesh->GetStaticMaterials().Emplace_GetRef(UMaterial::GetDefaultMaterial(MD_Surface), Surface);
    Slot.UVChannelData = FMeshUVChannelInfo(0.f);
    Slot.UVChannelData.LocalUVDensities[0] = 100.f;
    UStaticMesh::FBuildMeshDescriptionsParams Params;
    Params.bMarkPackageDirty = false;
    Params.bCommitMeshDescription = false;
    Params.bFastBuild = true;
    return Mesh->BuildFromMeshDescriptions({&Data}, Params) ? Mesh : nullptr;
}
