// 各张地图共用这里的读取和更新代码。碰撞、旗点归属、角色姿态和墙块存亡由模拟核心决定。
// 第一次读代码时先看 BuildBattlefield 如何搭建场景，再看 UpdateBattlefield 如何逐帧更新。
#include "BfBattlefield.h"
#include "BfRenderDirectorActor.h"
#include "BfShellCoreBridge.h"
#include "BfMapDaylight.h"
#include "BfMapThemeRotterdam.h"
#include "BfMapThemeTrainingRange.h"
#include "BfContentCatalog.h"
#include "BfHarborFX.h"
#include "Containers/StringConv.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Components/TextRenderComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "NiagaraFunctionLibrary.h"
#include "NiagaraSystem.h"
#include "UObject/UObjectGlobals.h"
#include "bf_format/smap_format.hpp"

using namespace BfBattlefield;

void BfBattlefield::NoPhysics(UPrimitiveComponent& C)
{
    // 显示层只画出形状。关掉碰撞和导航，让模拟核心统一决定哪里能走。
    C.SetCollisionEnabled(ECollisionEnabled::NoCollision);
    C.SetGenerateOverlapEvents(false);
    C.SetCanEverAffectNavigation(false);
}

namespace {
// 地图里的长度单位是米且 Y 轴向上。换成 UE 的厘米和 Z 轴向上后，同一地物才能与核心输出的角色位置对齐。
FVector ToUE(float SimX, float SimY, float SimZ)
{
    return FVector(SimZ, SimX, SimY) * 100.0;
}

FVector ToUE(const bf_format::Vec3& V)
{
    return ToUE(V.x, V.y, V.z);
}

// 烘焙器的楔形有四个底角，顶面只保留高端的两个角。按位置认出高边，顶点换序也不会把坡画反。
bool WedgeTransform(const bf_format::SmapGeometry& Shape, const FBox& Bounds, FTransform& Out)
{
    const FVector Size = Bounds.GetSize();
    if (Shape.vertex_count != 6 || Size.GetMin() <= 0.) return false;

    // 俯视时四个角按 X、Y 的正负编号为 0、1、2、3。分别记下底部和顶部有哪些角。
    uint8 Bottom = 0, Top = 0;
    for (int32 I = 0; I < 6; ++I) {
        const FVector V = ToUE(Shape.vertices[I]);
        for (int32 Axis = 0; Axis < 3; ++Axis)
            if (V[Axis] != Bounds.Min[Axis] && V[Axis] != Bounds.Max[Axis]) return false;
        const int32 Corner = (V.X == Bounds.Max.X ? 1 : 0) + (V.Y == Bounds.Max.Y ? 2 : 0);
        (V.Z == Bounds.Max.Z ? Top : Bottom) |= uint8(1u << Corner);
    }
    if (Bottom != 0b1111) return false;
    double Yaw;
    switch (Top) {
    case 0b1010: Yaw = 0.; break;   // 高边在 +X
    case 0b0101: Yaw = 180.; break; // 高边在 -X
    case 0b1100: Yaw = 90.; break;  // 高边在 +Y
    case 0b0011: Yaw = -90.; break; // 高边在 -Y
    default: return false;
    }
    // 先沿网格自己的 X 轴拉到实际坡长，再转向高边。沿 Y 上坡时要把长、宽对调。
    const FVector LocalSize = FMath::Abs(Yaw) == 90. ? FVector(Size.Y, Size.X, Size.Z) : Size;
    Out = Box(ToUE(Shape.box.center) + Bounds.GetCenter(), LocalSize, FRotator(0., Yaw, 0.));
    return true;
}

FMapLayout::FShape ToShape(const bf_format::SmapGeometry& Shape)
{
    const FVector Center = ToUE(Shape.box.center);
    if (!Shape.vertex_count) {
        // 模拟 +Z 映射到 UE +X。用轴角四元数保持正角把 +Y 转向 +Z，直接填同号 Roll 会反向。
        const FQuat Turn(FVector::ForwardVector, FMath::DegreesToRadians(double(Shape.box.rotation_z_degrees)));
        const FVector Size = ToUE(Shape.box.half_extent) * 2.;
        return {FTransform(Turn, Center, Size / 100.)};
    }

    // 凸包顶点是相对中心的偏移。先在局部坐标求范围，最后只加一次中心坐标。
    FBox Bounds(ForceInit);
    for (int32 I = 0; I < Shape.vertex_count; ++I) Bounds += ToUE(Shape.vertices[I]);
    FTransform Ramp;
    if (WedgeTransform(Shape, Bounds, Ramp)) return {Ramp, true};
    // 旧图的八角凸包本身就是方盒。其他不规则凸包保留原来的外框显示方式。
    return {Box(Center + Bounds.GetCenter(), Bounds.GetSize())};
}

bool ReadLayout(const TArray<uint8>& Bytes, FMapLayout& Layout)
{
    static_assert(SIM_MAX_BUILDINGS == bf_format::kMaxBuildings && SIM_MAX_FLAGS == bf_format::kMaxFlags);
    static_assert(bf_format::kMaxBuildingPieces == 64);
    // 解码表约半兆，切图时临时分配，避免占用游戏线程的栈。共享读取器负责校验 CRC、几何和支撑关系。
    TUniquePtr<bf_format::SmapData> Storage(new bf_format::SmapData);
    auto& Smap = *Storage;
    if (!bf_format::ParseSmap(Bytes.GetData(), Bytes.Num(), Smap)) return false;

    Layout.Solids.Reserve(int32(Smap.geometry_count));
    for (size_t I = 0; I < Smap.geometry_count; ++I)
        Layout.Solids.Add(ToShape(Smap.geometry[I]));
    Layout.Buildings.Reserve(int32(Smap.building_count));
    for (size_t B = 0; B < Smap.building_count; ++B) {
        const auto& Building = Smap.buildings[B];
        auto& Pieces = Layout.Buildings.AddDefaulted_GetRef();
        Pieces.Reserve(Building.piece_count);
        for (int32 P = 0; P < Building.piece_count; ++P)
            Pieces.Add(ToShape(Building.pieces[P]));
    }

    // v1 没有战术信息，沿用港区默认主题。v2 的字符串已经过校验并补好结束符。
    if (Smap.format_version == bf_format::kSmapVersionV1) return true;
    Layout.ThemeId = UTF8_TO_TCHAR(Smap.theme_id);
    Layout.DefaultMode = UTF8_TO_TCHAR(Smap.default_mode);
    Layout.Flags.Reserve(Smap.flag_count);
    for (int32 I = 0; I < Smap.flag_count; ++I) {
        const auto& Flag = Smap.flags[I];
        Layout.Flags.Add({UTF8_TO_TCHAR(Flag.name), ToUE(Flag.center), Flag.radius_m});
    }
    Layout.Zones.Reserve(Smap.spawn_zone_count);
    for (int32 I = 0; I < Smap.spawn_zone_count; ++I) {
        const auto& Zone = Smap.spawn_zones[I];
        Layout.Zones.Add({Zone.team, ToUE(Zone.center), ToUE(Zone.half_extent)});
    }
    Layout.Spawns.Reserve(Smap.local_spawn_count);
    for (int32 I = 0; I < Smap.local_spawn_count; ++I) {
        const auto& Spawn = Smap.local_spawns[I];
        Layout.Spawns.Add({Spawn.team, ToUE(Spawn.position)});
    }
    return true;
}

// 中立点保留暖黄色。已占领的点使用该队的信号色，旗杆灯比普通布料亮。
FLinearColor SignalColor(uint8 Owner)
{
    if (Owner > 1) return FLinearColor(2.6f, 1.95f, .80f);
    return FLinearColor::FromSRGBColor(BfContentCatalog::GetFaction(Owner).Signal) * 3.f;
}

// 旗布不发光，沿用计分板上的阵营强调色。
FLinearColor BannerColor(uint8 Owner)
{
    return Owner > 1 ? SignalColor(Owner) * .28f
                     : FLinearColor::FromSRGBColor(BfContentCatalog::GetFaction(Owner).Accent);
}
} // namespace

// 从已有基础材质生成运行时可改参数的实例。若要求发光且资源存在，选发光底材，否则取普通表面材质；后续可只改这个实例的颜色。
UMaterialInstanceDynamic* FBfBattlefieldController::MakePaint(const FLinearColor& Color, bool bEmissive)
{
    auto* Base = bEmissive && Director.BeamMaterial ? Director.BeamMaterial.Get() : Director.SurfaceMaterial.Get();
    auto* Paint = UMaterialInstanceDynamic::Create(Base, &Director);
    if (Paint) {
        Paint->SetVectorParameterValue(TEXT("Color"), Color);
    }
    return Paint;
}

UInstancedStaticMeshComponent* FBfBattlefieldController::MakeBatch(const FString& Label, UStaticMesh* Mesh,
                                                                UMaterialInterface* Mat)
{
    // 静态网格是模型资源，实例是这个模型在场景中的一次摆放。同组实例共用网格和材质，AddInstance 只需再提供变换。
    // 例如多扇窗的玻璃都归 Pane 组件管理，不必为每扇窗各建一个 Actor。
    auto* Batch = Component<UInstancedStaticMeshComponent>(Director, Director.BattlefieldRoot, *Label);
    Batch->SetStaticMesh(Mesh);
    Batch->SetMaterial(0, Mat);
    NoPhysics(*Batch);
    Batch->RegisterComponent();
    return Batch;
}

// 摄像机、曳光和士兵池会跨局复用。只沿地图根节点往下找，先销毁子组件，最后销毁根节点。
void FBfBattlefieldController::ClearBattlefield()
{
    // 先放掉借用的指针，销毁旧组件后就不会再访问它们。
    FlagRoots.Reset();
    FlagPaint.Reset();
    Banners.Reset();
    BuildingParts.Reset();
    if (Director.HarborFX) Director.HarborFX->ResetBattlefield();
    if (Director.BattlefieldRoot) {
        TArray<USceneComponent*> MapComponents;
        Director.BattlefieldRoot->GetChildrenComponents(true, MapComponents);
        for (int32 I = MapComponents.Num() - 1; I >= 0; --I)
            MapComponents[I]->DestroyComponent();
        Director.BattlefieldRoot->DestroyComponent();
        Director.BattlefieldRoot = nullptr;
    }
    FlagNames.Reset();
    FlagOwners.Reset();
    BannerFolds.Reset();
    Director.AuthoredWallTransforms.Reset();
    LastWallVisibility.Reset();
    MapFootprints.Reset();
    RangeMetalBounds.Reset();
    BankBounds.Reset();
    BridgeBounds.Reset();
    NumCoverFootprints = 0;
    LastDebrisTime = -1.;
}

// 两个版本先读成同一种布局。切图只在这里加载资源、建立索引，平时更新直接用索引。
bool FBfBattlefieldController::BuildBattlefield(const TArray<uint8>& Map)
{
    FMapLayout Layout;
    if (!ReadLayout(Map, Layout)) return false;

    Director.CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
    Director.SphereMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Sphere.Sphere"));
    Director.CylinderMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));
    Director.SurfaceMaterial = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/Harbor/M_Painted.M_Painted"));
    Director.BeamMaterial = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/Harbor/M_Glow.M_Glow"));
    if (!Director.CubeMesh || !Director.SphereMesh || !Director.CylinderMesh ||
        !Director.SurfaceMaterial || !Director.BeamMaterial) {
        return false;
    }

    ClearBattlefield();
    Director.BattlefieldRoot = Component<USceneComponent>(Director, Director.GetRootComponent(), TEXT("Battlefield"));
    Director.BattlefieldRoot->RegisterComponent();
    for (const auto& Flag : Layout.Flags) FlagNames.Add(Flag.Name);
    Director.Tracers->SetStaticMesh(Director.CubeMesh);
    Director.Tracers->SetMaterial(0, MakePaint({4.f, 1.7f, .31f}, true));

    // 主题只管外观。所有地图共用轮廓提取、墙块编号和换图清理流程。
    FBfBattlefieldBuilder Scene(*this, Layout, Director.BattlefieldRoot, Director.CubeMesh,
                                Director.CylinderMesh, Director.SphereMesh);
    if (Layout.ThemeId == TEXT("rotterdam_harbor")) {
        if (!BuildRotterdam(Scene)) return false;
    } else {
        const bool bTraining = Layout.ThemeId == TEXT("training_range");
        if (bTraining) {
            if (!BuildTrainingRange(Scene)) return false;
        } else {
            Layout.ThemeId = TEXT("generic_greybox");
            auto* Solid = MakeBatch(TEXT("GreySolids"), Director.CubeMesh, MakePaint({.42f, .46f, .48f}));
            auto* Wall = MakeBatch(TEXT("GreyWalls"), Director.CubeMesh, MakePaint({.28f, .33f, .36f}));
            if (!Scene.DrawLayout([&](int32, const FTransform& T, bool, bool) { Solid->AddInstance(T); },
                                  [&](int32, int32, const FTransform& T, FAddPart Piece) { Piece(Wall, T); },
                                  Solid->GetMaterial(0))) return false;
            if (BankBounds.IsEmpty()) {
                // 未来的测试图可能没有大地板。补一块低于原点的背景地面，避免看到空白。
                BankBounds.Emplace(FVector2D(-5000.), FVector2D(5000.));
                Solid->AddInstance(Box({0., 0., -55.}, {10000., 10000., 100.}));
            }
        }
        BuildDaylight(Scene, bTraining);
    }
    CurrentThemeId = Layout.ThemeId;
    UE_LOG(LogTemp, Display, TEXT("SMAP %s: %d solids, %d buildings, %d wall instances, mode %s, %d zones, %d spawns"),
        *CurrentThemeId, Layout.Solids.Num(), Layout.Buildings.Num(), BuildingParts.Num(), *Layout.DefaultMode,
        Layout.Zones.Num(), Layout.Spawns.Num());
    return true;
}

FBfBattlefieldBuilder::FBfBattlefieldBuilder(FBfBattlefieldController& InState, const FMapLayout& InLayout,
    USceneComponent* InRoot, UStaticMesh* InCube, UStaticMesh* InCylinder, UStaticMesh* InSphere)
    : Owner(InState.Director), Root(InRoot), CubeMesh(InCube), CylinderMesh(InCylinder), SphereMesh(InSphere),
      Layout(InLayout), MapFootprints(InState.MapFootprints), BridgeBounds(InState.BridgeBounds), State(InState)
{
}

UMaterialInstanceDynamic* FBfBattlefieldBuilder::MakePaint(const FLinearColor& Color, bool bEmissive)
{
    return State.MakePaint(Color, bEmissive);
}

UInstancedStaticMeshComponent* FBfBattlefieldBuilder::MakeBatch(
    const TCHAR* Label, UStaticMesh* Mesh, UMaterialInterface* Material)
{
    return State.MakeBatch(Label, Mesh, Material);
}

// 同一颜色和表面属性的方块共用一份材质和一个实例组。
UInstancedStaticMeshComponent* FBfBattlefieldBuilder::PaintBatch(
    const TCHAR* Label, FLinearColor Color, float Roughness, float Metallic)
{
    auto* Paint = MakePaint(Color);
    Paint->SetScalarParameterValue(TEXT("Roughness"), Roughness);
    Paint->SetScalarParameterValue(TEXT("Metallic"), Metallic);
    return MakeBatch(Label, CubeMesh, Paint);
}

void FBfBattlefieldBuilder::AddMetalBounds(const FVector& Center, const FVector& Size)
{
    // 登记的是已贴合地图实体的金属板。外圈不参与模拟的道具不用登记。
    State.RangeMetalBounds.Add(FBox::BuildAABB(Center, Size * .5));
}

bool FBfBattlefieldController::IsRangeMetalImpact(const FVector& WorldPosition) const
{
    if (RangeMetalBounds.IsEmpty() || !Director.BattlefieldRoot) return false;
    const FVector Local = Director.BattlefieldRoot->GetComponentTransform().InverseTransformPosition(WorldPosition);
    // 容许命中点与外壳之间有 8 厘米误差，比较平方距离可省去开方。
    for (const FBox& Bounds : RangeMetalBounds)
        if (Bounds.ComputeSquaredDistanceToPoint(Local) <= 8. * 8.) return true;
    return false;
}

bool FBfBattlefieldBuilder::DrawLayout(FDrawSolid DrawSolid, FDrawWall DrawWall, UMaterialInterface* WedgeMaterial)
{
    // 一张地图只创建一份斜坡网格和一个实例组。没有坡道的地图不花这笔开销。
    UInstancedStaticMeshComponent* Wedges = nullptr;
    const auto EnsureWedges = [&]() {
        if (!Wedges) {
            UStaticMesh* Mesh = BuildWedgeMesh();
            if (!Mesh) return false;
            Wedges = MakeBatch(TEXT("SmapWedges"), Mesh, WedgeMaterial);
        }
        return true;
    };

    const bool bHarbor = Layout.ThemeId == TEXT("rotterdam_harbor");
    const bool bTraining = Layout.ThemeId == TEXT("training_range");
    // 靶场主题会把地坪向外延伸。只选面积最大的水平地板，否则战壕拐角的高台也会铺满整片天空。
    int32 FloorIndex = INDEX_NONE;
    if (bTraining) {
        double LargestArea = 0.;
        for (int32 I = 0; I < Layout.Solids.Num(); ++I) {
            const auto& Solid = Layout.Solids[I];
            const FVector S = Solid.Transform.GetScale3D();
            if (!Solid.bWedge && Solid.Transform.GetRotation().IsIdentity() && S.X > 5. && S.Y > 5. &&
                S.X * S.Y > LargestArea) {
                LargestArea = S.X * S.Y;
                FloorIndex = I;
            }
        }
    }
    const FBox UnitBounds(FVector(-50.), FVector(50.));
    for (int32 I = 0; I < Layout.Solids.Num(); ++I) {
        const auto& Solid = Layout.Solids[I];
        const FTransform& T = Solid.Transform;
        const FVector S = T.GetScale3D() * 100.;
        const bool bGround = bTraining ? I == FloorIndex : !Solid.bWedge && S.X > 500. && S.Y > 500.;
        const bool bBridge = bHarbor && bGround && S.Y <= 900.;
        auto& Footprints = !bGround ? State.MapFootprints : (bBridge ? State.BridgeBounds : State.BankBounds);
        // 小地图用旋转后的投影范围。倾斜的挡板在水平面上的宽度也受板高影响。
        const FBox Bounds = UnitBounds.TransformBy(T);
        Footprints.Emplace(FVector2D(Bounds.Min), FVector2D(Bounds.Max));
        if (Solid.bWedge) {
            if (!EnsureWedges()) return false;
            Wedges->AddInstance(T);
        } else {
            DrawSolid(I, T, bGround, bBridge);
        }
    }

    // 普通掩体排在前面，后面每栋建筑只占一个轮廓。HUD 用这个分界还原建筑号。
    State.NumCoverFootprints = State.MapFootprints.Num();
    State.Director.AuthoredWallTransforms.Init(FTransform::Identity, Layout.Buildings.Num() * 64);
    State.LastWallVisibility.Init(1, Layout.Buildings.Num() * 64);
    for (int32 B = 0; B < Layout.Buildings.Num(); ++B) {
        const auto& Pieces = Layout.Buildings[B];
        FBox Bounds(ForceInit);
        for (int32 P = 0; P < Pieces.Num(); ++P) {
            const FTransform& T = Pieces[P].Transform;
            const int32 Key = B * 64 + P;
            State.Director.AuthoredWallTransforms[Key] = T;
            Bounds += UnitBounds.TransformBy(T);
            // 同一面墙的窗框和砖块共用 Key。墙倒下时，所有附属装饰也一起消失。
            const auto Piece = [&](UInstancedStaticMeshComponent* Group, const FTransform& Part) {
                State.BuildingParts.Add({Group, Group->AddInstance(Part), Part, Key});
            };
            if (Pieces[P].bWedge) {
                if (!EnsureWedges()) return false;
                Piece(Wedges, T);
            } else {
                DrawWall(B, P, T, Piece);
            }
        }
        State.MapFootprints.Emplace(FVector2D(Bounds.Min), FVector2D(Bounds.Max));
    }
    return true;
}

// 旗点归属来自 HUD 数据。首次见到旗点才建立组件，后续只更新位置、朝向和发生变化的颜色。
void FBfBattlefieldController::UpdateObjectives(const SimMatchHudState& Hud)
{
    const int Count = FMath::Min<int32>(Hud.flag_count, SIM_MAX_FLAGS);
    constexpr int FoldCount = 16;
    const float WindTime = Director.GetWorld()->GetTimeSeconds();
    if (BannerFolds.IsEmpty()) BannerFolds.Init(FTransform::Identity, FoldCount);
    // HUD 的旗点坐标依然以米为单位，需要单独转换。不要把已经以厘米输出的角色位置再转换一次。
    for (int I = 0; I < Count; ++I) {
        const auto& Flag = Hud.flags[I];
        FVector Position = ToUE(Flag.center[0], Flag.center[1], Flag.center[2]);
        if (I >= FlagRoots.Num()) {
            auto* Root = Component<USceneComponent>(Director, Director.BattlefieldRoot);
            Root->SetRelativeLocation(Position);
            Root->RegisterComponent();
            auto* Paint = MakePaint(SignalColor(Flag.owner), true);
            auto* FlagMetal = MakePaint({.11f, .145f, .16f});

            // 旗杆、灯球和字母都挂在同一个根组件上。各自只填写相对位置，以后移动根组件就能一起移动。
            auto Mount = [&](UStaticMesh* Mesh, UMaterialInterface* M, FVector Offset, FVector Size) {
                auto* C = Component<UStaticMeshComponent>(Director, Root);
                C->SetStaticMesh(Mesh);
                C->SetMaterial(0, M);
                C->SetRelativeTransform(Box(Offset, Size));
                NoPhysics(*C);
                C->RegisterComponent();
            };
            Mount(Director.CylinderMesh, FlagMetal, {0, 0, 10}, {78, 78, 16});
            Mount(Director.CylinderMesh, FlagMetal, {0, 0, 200}, {13, 13, 395});
            Mount(Director.CylinderMesh, Paint, {0, 0, 580}, {8, 8, 365});
            Mount(Director.SphereMesh, Paint, {0, 0, 760}, {19, 19, 19});

            // 文字朝向相机，布旗则保持与港口烟柱相同的世界风向。
            auto* Banner = Component<UInstancedStaticMeshComponent>(Director, Root);
            Banner->SetStaticMesh(Director.CubeMesh);
            Banner->SetAbsolute(false, true, false);
            Banner->SetRelativeRotation(FRotator(0, -8, 0));
            Banner->SetMaterial(0, MakePaint(BannerColor(Flag.owner)));
            NoPhysics(*Banner);
            Banner->RegisterComponent();
            Banner->AddInstances(BannerFolds, false, false, false);
            Banners.Add(Banner);

            auto* Label = Component<UTextRenderComponent>(Director, Root);
            // 新地图使用文件里的名字，旧地图从字母 A 开始依次命名。
            Label->SetText(FText::FromString(FlagNames.IsValidIndex(I) ? FlagNames[I] : FString::Chr(TCHAR('A' + I))));
            Label->SetHorizontalAlignment(EHTA_Center);
            Label->SetVerticalAlignment(EVRTA_TextCenter);
            Label->SetWorldSize(66);
            Label->SetRelativeLocation({0, 0, 428});
            Label->RegisterComponent();
            FlagRoots.Add(Root);
            FlagPaint.Emplace(Paint);
            FlagOwners.Add(Flag.owner);
        }

        auto* Root = FlagRoots[I];
        Root->SetRelativeLocation(Position);
        if (!Root->IsVisible()) {
            Root->SetVisibility(true, true);
        }
        if (const auto* PC = Director.GetWorld()->GetFirstPlayerController()) {
            const FRotator R = (PC->GetFocalLocation() - Position).Rotation();
            Root->SetWorldRotation(FRotator(0, R.Yaw, 0));
        }
        if (Flag.owner != FlagOwners[I]) {
            FlagOwners[I] = Flag.owner;
            // 灯柱与顶部圆球引用同一个 Paint 动态材质实例，因此改一次 Color 两处都会变色；每个旗点在首次出现时都创建了自己的 Paint。
            if (auto* Paint = FlagPaint[I].Get())
                Paint->SetVectorParameterValue(TEXT("Color"), SignalColor(Flag.owner));
            Banners[I]->SetVectorParameterValueOnMaterials(TEXT("Color"), FVector(BannerColor(Flag.owner)));
        }
        // 旗布高度跟随核心给出的占领进度。
        const float Hoist = 160.f + 174.f * FMath::Clamp(FMath::Abs(int32(Flag.progress)) * .01f, 0.f, 1.f);
        const float Phase = WindTime * 4.2f + I * 2.04f;
        FVector Prev(3, 0, Hoist);
        for (int K = 0; K < FoldCount; ++K) {
            const float T = float(K + 1) / FoldCount;
            const float Wave = FMath::Sin(8.3f*T - Phase) + .22f * FMath::Sin(19.f*T - 1.6f*Phase);
            const FVector Next(3 + 160*T, 17*T*Wave, Hoist - T*(10.f + 5.f*FMath::Sin(5.f*T - Phase)));
            const FVector Span = Next - Prev;
            BannerFolds[K] = Box((Prev+Next)*.5, {Span.Size()+.45, 1.2, 84}, Span.Rotation());
            Prev = Next;
        }
        Banners[I]->BatchUpdateInstancesTransforms(0, BannerFolds, false, true, true);
    }
}

void FBfBattlefieldController::UpdateBattlefield(const bf::shell::BfFrame& Frame)
{
    // 一个墙块可能有十几件装饰。先比较紧凑的可见性表，绝大部分帧根本不用遍历装饰。
    const int32 WallCount = LastWallVisibility.Num();
    if (WallCount && FMemory::Memcmp(LastWallVisibility.GetData(), Frame.wall_visible.data(), WallCount) != 0) {
        // 只收集有变化的材质组，每组最后通知渲染器一次。常用的十几组直接存放在栈上。
        TArray<UInstancedStaticMeshComponent*, TInlineAllocator<16>> Changed;
        for (const FPart& Part : BuildingParts) {
            const uint8 Visible = Frame.wall_visible[Part.Key];
            if (Visible == LastWallVisibility[Part.Key]) continue;
            FTransform T = Part.Transform;
            // 零缩放会收起模型，但保留实例编号。再次出现时仍可使用原始变换。
            if (!Visible) T.SetScale3D(FVector::ZeroVector);
            Part.Batch->UpdateInstanceTransform(Part.Index, T, false, false, true);
            Changed.AddUnique(Part.Batch);
        }
        for (auto* Batch : Changed) Batch->MarkRenderStateDirty();
        FMemory::Memcpy(LastWallVisibility.GetData(), Frame.wall_visible.data(), WallCount);
    }

    // 即使墙块没有变化，旗帜也要随风摆动。
    if (Frame.has_hud) {
        UpdateObjectives(Frame.hud);
    }

    if (!bLoggedFirstMatchFrame && Frame.has_hud && Frame.player_count > 1) {
        UE_LOG(
            LogTemp, Display,
            TEXT(
                "%s live frame: %u soldiers, %d objectives, tickets %u/%u, %u buildings, camera %.0f %.0f %.0f"),
            *Director.GetCurrentMapId(), Frame.player_count, FlagRoots.Num(), static_cast<uint32>(Frame.hud.tickets[0]),
            static_cast<uint32>(Frame.hud.tickets[1]), Frame.building_count, Frame.camera_position[0],
            Frame.camera_position[1], Frame.camera_position[2]);
        bLoggedFirstMatchFrame = true;
    }
}

namespace {
// 把核心的数组转成 UE 的变换。旋转四元数的顺序为 X、Y、Z、W。
FTransform TracerTransform(const bf::shell::BfTransform& T)
{
    return FTransform(FQuat(T.rotation[0], T.rotation[1], T.rotation[2], T.rotation[3]),
                      FVector(T.position[0], T.position[1], T.position[2]),
                      FVector(T.scale[0], T.scale[1], T.scale[2]));
}

// 零缩放收起尚未使用的实例，保持它的下标有效。下一帧写回非零变换时即可在同一位置槽位画出弹迹。
FTransform HiddenTracer()
{
    return FTransform(FQuat::Identity, FVector::ZeroVector, FVector::ZeroVector);
}
}

void FBfBattlefieldController::InitializeTracers()
{
    // 只在开局时建满所有槽位。缩放为零的实例在画面中看不到。
    TracerBuffer.Init(HiddenTracer(), SIM_MAX_PROJECTILES);
    Director.Tracers->ClearInstances();
    Director.Tracers->PreAllocateInstancesMemory(SIM_MAX_PROJECTILES);
    Director.Tracers->AddInstances(TracerBuffer, false, true, false);
}

void FBfBattlefieldController::UpdateTracers(const bf::shell::BfFrame& Frame, const FBfHarborView& View)
{
    // 网格池始终保留 256 个槽。变换数组只使用本帧需要的前缀，缩短时也不归还容量。
    // 这样连续空帧没有提交，少量弹迹也无需每帧复制整池的变换。
    const int32 Active = int32(Frame.projectile_count);
    const int32 Previous = TracerBuffer.Num();
    if (Active > Previous) TracerBuffer.SetNum(Active, EAllowShrinking::No);
    const float MeshLength = FMath::Max(0.001f, Director.TracerMeshLengthCm);
    for (int32 Index = 0; Index < Active; ++Index) {
        TracerBuffer[Index] = TracerTransform(Frame.tracers[Index].transform);
        FVector Scale = TracerBuffer[Index].GetScale3D();
        // 此处把核心给出的线段长度换为 UE 模型的缩放倍数。例如两端相距 150 厘米、模型原长 100 厘米时，X 缩放应为 1.5。
        Scale.X /= MeshLength;
        // 尾迹粗细取决于这条线段自己的长度，远端弹迹不会跟着本机切枪变化。
        const float Width = View.IsExplosiveTrail(Frame.tracers[Index].transform.scale[0]) ? .095f : .023f;
        Scale.Y *= Width; Scale.Z *= Width;
        TracerBuffer[Index].SetScale3D(Scale);
    }
    // 数量减少时，先把刚消失的尾部实例隐藏一次，再缩短下一帧的工作范围。
    for (int32 Index = Active; Index < Previous; ++Index) TracerBuffer[Index] = HiddenTracer();
    if (!TracerBuffer.IsEmpty())
        Director.Tracers->BatchUpdateInstancesTransforms(0, TracerBuffer, true, true, true);
    if (Active < Previous) TracerBuffer.SetNum(Active, EAllowShrinking::No);
}

void FBfBattlefieldController::ResetPresentation()
{
    // 同图重开会沿用原有组件。保留墙块当前的显隐记录，让下一帧能找出需要恢复的墙。
    for (USceneComponent* Flag : FlagRoots) Flag->SetVisibility(false, true);
    if (!TracerBuffer.IsEmpty()) {
        for (FTransform& Transform : TracerBuffer) Transform = HiddenTracer();
        Director.Tracers->BatchUpdateInstancesTransforms(0, TracerBuffer, true, true, true);
    }
    bLoggedFirstMatchFrame = false;
}

void FBfBattlefieldController::PresentDebrisAndFlags(const bf::shell::BfFrame& Frame)
{
    // 新一局可能减少旗点数量。只隐藏多余的组件，后面可以直接复用。
    const int32 ActiveFlags = Frame.has_hud ? Frame.hud.flag_count : 0;
    for (int32 Index = 0; Index < FlagRoots.Num(); ++Index) {
        const bool bVisible = Index < ActiveFlags;
        if (FlagRoots[Index]->IsVisible() != bVisible)
            FlagRoots[Index]->SetVisibility(bVisible, true);
    }

    // 多块墙同时倒塌时只播一次粒子效果。粒子挂在地图下面，切图时连同旧地图一起清理。
    for (uint32 I = 0; I < Frame.debris_count; ++I) {
        const auto& Event = Frame.debris[I];
        const int32 Index = Event.building_id * 64 + Event.piece_id;
        const double Now = Director.GetWorld()->GetTimeSeconds();
        if (Director.Debris && Director.AuthoredWallTransforms.IsValidIndex(Index) && Now - LastDebrisTime >= .20) {
            LastDebrisTime = Now;
            UNiagaraFunctionLibrary::SpawnSystemAttached(Director.Debris, Director.BattlefieldRoot, NAME_None,
                Director.AuthoredWallTransforms[Index].GetLocation(), FRotator::ZeroRotator, FVector(.65),
                EAttachLocation::KeepWorldPosition, true, ENCPoolMethod::None);
            break;
        }
    }
}
