#include "BfMapThemeTrainingRange.h"

#include "BfBattlefield.h"
#include "BfTailoring.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Engine/Texture2D.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"

namespace BfBattlefield
{
namespace
{
using FBatch = UInstancedStaticMeshComponent;

// 布景都先在自己的坐标系中搭好，再一起平移、旋转。例如四个方向的外墙，局部 X 都指向场外。
struct FPlacement
{
    FVector Origin;
    FRotator Turn;

    FVector World(FVector At) const { return Origin + Turn.RotateVector(At); }

    void Place(FBatch* Group, FVector At, FVector Size, double Pitch = 0.) const
    {
        Group->AddInstance(Box(World(At), Size, FRotator(Pitch, Turn.Yaw, 0.)));
    }

    // 斜梁的中点、长度和朝向都由两个端点决定，避免支架错位。
    void Beam(FBatch* Group, FVector A, FVector B, double Width) const
    {
        const FVector Delta = Turn.RotateVector(B - A);
        Group->AddInstance(Box(World((A + B) * .5), {Delta.Size(), Width, Width}, Delta.Rotation()));
    }
};

FBatch* MakeSlab(FBfBattlefieldBuilder& Scene)
{
    auto* Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/Harbor/M_Surface.M_Surface"));
    auto* Cement = Base ? UMaterialInstanceDynamic::Create(Base, &Scene.Owner) : Scene.MakePaint({.43f, .46f, .48f});
    if (Base) {
        // 用世界坐标投影水泥纹理，大平台和窄台阶上的颗粒看起来一样大。
        Cement->SetTextureParameterValue(TEXT("Albedo"), LoadObject<UTexture2D>(nullptr,
            TEXT("/Game/Harbor/Maps/T_concrete_wall_004_Base.T_concrete_wall_004_Base")));
        Cement->SetTextureParameterValue(TEXT("Bumps"), LoadObject<UTexture2D>(nullptr,
            TEXT("/Game/Harbor/Maps/T_concrete_wall_004_Normal.T_concrete_wall_004_Normal")));
        Cement->SetTextureParameterValue(TEXT("Surface"), LoadObject<UTexture2D>(nullptr,
            TEXT("/Game/Harbor/Maps/T_concrete_wall_004_ORM.T_concrete_wall_004_ORM")));
        Cement->SetVectorParameterValue(TEXT("Color"), FLinearColor(.95f, .99f, 1.f));
        Cement->SetScalarParameterValue(TEXT("Span"), 310.f);
        Cement->SetScalarParameterValue(TEXT("Vertical"), 0.f);
        Cement->SetScalarParameterValue(TEXT("Wet"), 0.f);
    }
    return Scene.MakeBatch(TEXT("RangeSlab"), Scene.CubeMesh, Cement);
}

// 同色物体共用实例组。整排瓦楞、起重机桁架和灯罩都无需逐个创建 Actor 或逐帧更新。
struct FRange
{
    FBfBattlefieldBuilder& Scene;
    FBatch* Slab = MakeSlab(Scene);
    FBatch* White = Scene.PaintBatch(TEXT("SafetyWhite"), {.87f, .88f, .82f});
    FBatch* Red = Scene.PaintBatch(TEXT("SafetyRed"), {.83f, .058f, .021f});
    FBatch* Yellow = Scene.PaintBatch(TEXT("LanePaint"), {.95f, .53f, .035f});
    FBatch* Steel = Scene.PaintBatch(TEXT("TowerFrame"), {.048f, .083f, .11f}, .44f, .56f);
    FBatch* Zinc = Scene.PaintBatch(TEXT("RangeZinc"), {.38f, .43f, .45f}, .39f, .62f);
    FBatch* Glass = Scene.PaintBatch(TEXT("TowerGlass"), {.05f, .23f, .31f}, .19f, .48f);
    FBatch* Cargo[3] = {
        Scene.PaintBatch(TEXT("CargoBlue"), {.032f, .185f, .40f}, .51f, .42f),
        Scene.PaintBatch(TEXT("CargoRed"), {.48f, .055f, .027f}, .57f, .39f),
        Scene.PaintBatch(TEXT("CargoOchre"), {.76f, .33f, .048f}, .58f, .38f)
    };
    FBatch* Sand = Scene.MakeBatch(TEXT("Sandbags"), BfTailoring::Mesh(BfTailoring::EPattern::Sandbag),
                                  Scene.MakePaint({.435f, .341f, .195f}));
    FBatch* Rings = Scene.MakeBatch(TEXT("TargetRings"), Scene.CylinderMesh, Scene.MakePaint({.82f, .035f, .012f}));
    FBatch* Discs = Scene.MakeBatch(TEXT("TargetDiscs"), Scene.CylinderMesh, Scene.MakePaint({.98f, .98f, .93f}));
    FBatch* Lamps = Scene.MakeBatch(TEXT("FloodlightLenses"), Scene.CubeMesh, Scene.MakePaint({8.f, 6.8f, 4.9f}, true));

    explicit FRange(FBfBattlefieldBuilder& InScene) : Scene(InScene) {}

    // 外框恰好等于地图给的盒体。把箱体略微缩进，再在两侧排瓦楞，箱门的锁杆也在外框以内。
    void Container(const FPlacement& P, double Width, double Length, double Height, int32 Color) const
    {
        FBatch* Paint = Cargo[Color % 3];
        P.Place(Paint, FVector::ZeroVector, {Width - 12., Length - 12., Height - 8.});
        const int32 Ribs = FMath::Max(1, FMath::RoundToInt32((Length - 50.) / 29.));
        for (double Side : {-1., 1.}) {
            const double X = Side * (Width * .5 - 3.);
            const double Y = Side * (Length * .5 - 3.);
            for (int32 I = 0; I < Ribs; ++I) {
                const double Along = ((I + .5) / Ribs - .5) * (Length - 50.);
                P.Place(Paint, {X, Along, 0}, {6., 13., Height - 20.});
            }
            for (double End : {-1., 1.}) {
                P.Place(Steel, {X, 0, End * (Height * .5 - 5.)}, {6., Length, 10.});
                P.Place(Paint, {X, End * (Length * .5 - 11.), 0}, {6., 19., Height - 21.});
                P.Place(Zinc, {End * Width * .32, Y, 0}, {4., 6., Height - 12.});
                P.Place(Steel, {End * Width * .25, Y, -Height * .22}, {Width * .19, 6., 6.});
            }
            P.Place(Steel, {0, Y, 0}, {3., 6., Height - 12.});
            P.Place(White, {X, Side * (Length * .5 - 60.), Height * .29}, {6.5, 59., 24.});
            P.Place(Yellow, {X, Side * (Length * .5 - 60.), Height * .2}, {6.5, 59., 7.});
        }
    }

    void FloodTower(const FPlacement& P) const
    {
        // 四根塔柱逐渐向顶端收拢，中间的交叉撑和上方的检修平台共同托住灯阵。
        for (double Side : {-1., 1.}) {
            for (double End : {-1., 1.}) {
                P.Beam(Steel, {Side * 137., End * 137., 0}, {Side * 81., End * 81., 1260}, 19.);
                for (int32 Tier = 0; Tier < 3; ++Tier) {
                    const double R = 137. - Tier * 56. / 3.;
                    const double Next = R - 56. / 3.;
                    P.Beam(Zinc, {Side * R, End * R, Tier * 420.},
                           {Side * Next, -End * Next, (Tier + 1) * 420.}, 9.);
                }
            }
        }
        P.Place(Steel, {0, 0, 1260}, {340, 430, 29});
        P.Place(White, {0, 0, 1335}, {285, 350, 125});
        P.Place(Glass, {0, 0, 1450}, {280, 338, 105});
        for (int32 I = -1; I <= 1; ++I) P.Place(Steel, {-140, I * 165., 1450}, {12, 11, 105});
        P.Place(Red, {0, 0, 1520}, {341, 427, 38});
        P.Place(Steel, {0, 0, 1650}, {28, 28, 240});
        P.Place(Steel, {0, 0, 1770}, {33, 452, 31});
        // 暖白发光面朝场地略向下倾斜。灯罩和透镜共用两组实例，不必额外开几十盏动态灯。
        for (int32 I = -2; I <= 2; ++I) {
            P.Place(Steel, {-28, I * 91., 1770}, {48, 86, 86}, 21.);
            P.Place(Lamps, {-52, I * 91., 1761}, {5, 71, 69}, 21.);
            P.Place(Zinc, {-56, I * 91., 1804}, {75, 89, 6}, 21.);
        }
    }

    void Gantry(const FPlacement& P) const
    {
        // 双轨龙门吊的两组支腿都在外墙外。上弦、下弦和交替斜撑组合成长跨钢桁架。
        for (double Side : {-1., 1.}) {
            P.Place(Steel, {Side * 352., 0, 9}, {38, 5200, 18});
            for (double End : {-1., 1.}) {
                P.Place(Steel, {Side * 352., End * 1800., 72}, {156, 351, 118});
                P.Beam(Cargo[2], {Side * 352., End * 1800., 96}, {Side * 181., End * 1420., 2090}, 96.);
                P.Beam(Steel, {Side * 352., End * 1800., 96}, {-Side * 226., End * 1515., 1530}, 32.);
            }
            for (double Z : {2070., 2380.})
                P.Place(Cargo[2], {Side * 180., 0, Z}, {72, 4900, 72});
            for (int32 I = 0; I < 16; ++I) {
                const double Start = -2440. + I * 305.;
                P.Beam(Cargo[1], {Side * 180., Start, I % 2 ? 2380. : 2070.},
                       {Side * 180., Start + 305., I % 2 ? 2070. : 2380.}, 35.);
            }
            P.Place(White, {0, Side * 2400., 2220}, {360, 88, 336});
        }
        // 驾驶室、起重小车、吊索和一只悬吊的集装箱。
        P.Place(Cargo[1], {-217, -1520, 1915}, {289, 358, 269});
        P.Place(Glass, {-364, -1520, 1955}, {10, 330, 141});
        P.Place(Steel, {0, 340, 2020}, {420, 394, 68});
        for (double Side : {-1., 1.})
            for (double End : {-1., 1.})
                P.Beam(Steel, {Side * 97., 340. + End * 120., 2010.},
                       {Side * 97., 340. + End * 263., 1330.}, 7.);
        P.Place(Yellow, {0, 340, 1320}, {220, 595, 33});
        Container({P.World({0, 340, 1175}), P.Turn}, 244., 606., 259., 1);
    }

    void Target(const FPlacement& Wall, double Y, double Z) const
    {
        // 靶板贴在核心已有的外墙内侧，让真正的墙面命中事件能触发靶板反馈。只登记这一小块面积。
        const FVector At(0, Y, Z);
        Wall.Place(White, At - FVector(1., 0, 0), {2., 155., 155.});
        for (int32 I = 0; I < 5; ++I) {
            const double Diameter = 135. - 27. * I;
            Wall.Place(I % 2 ? Discs : Rings, At - FVector(2.4 + .7 * I, 0, 0),
                       {Diameter, Diameter, .7}, 90.);
        }
        Scene.AddMetalBounds(Wall.World(At), Wall.Turn.RotateVector({8, 155, 155}).GetAbs());
    }

    void Perimeter(int32 Index, const FVector& Center, const FVector& Size) const
    {
        const bool bEndWall = Size.X < Size.Y;
        const double Sign = (bEndWall ? Center.X : Center.Y) > 0. ? 1. : -1.;
        const FRotator Turn(0., bEndWall ? (Sign > 0. ? 0. : 180.) : Sign * 90., 0.);
        const double Thickness = FMath::Min(Size.X, Size.Y);
        const double Length = FMath::Max(Size.X, Size.Y);
        const FVector Foot = Center - FVector(0., 0., Size.Z * .5);
        const FPlacement Wall{Foot - Turn.Vector() * (Thickness * .5), Turn};
        const int32 Rails = FMath::RoundToInt32(Length / 300.);
        const double Step = Length / Rails;
        for (int32 I = 0; I < Rails; ++I) {
            const double Y = (I - Rails * .5) * Step;
            Wall.Place(Steel, {Thickness * .5, Y, Size.Z + 51.}, {12, 12, 102});
            for (double Rise : {25., 86.})
                Wall.Place(I % 2 ? Red : White, {Thickness * .5, Y + Step * .5, Size.Z + Rise}, {18, Step, 24});
        }
        for (int32 I = -2; I <= 2; ++I)
            Target(Wall, I * Length * .17, 148.);

        // 装卸区在墙外。与其固定使用某张图的绝对坐标，不如从本段外墙向外退让相同距离。
        const FPlacement Yard{Wall.World({Thickness + 12., 0., -8.}), Turn};
        FloodTower({Yard.World({368., Length * .39, 0.}), Turn});
        if (!bEndWall) Gantry({Yard.World({1170., 0., 0.}), Turn});
        for (int32 I = -4; I <= 3; ++I) {
            const int32 Color = Index + I + 4;
            const int32 Levels = 1 + (Color % 3);
            for (int32 Level = 0; Level < Levels; ++Level) {
                const FVector At(213. + (I % 2 ? 22. : 0.), I * 631., 129.5 + Level * 259.);
                Container({Yard.World(At), Turn}, 244., 606., 259., Color + Level);
            }
        }
    }

    void Cover(int32 Index, const FVector& Center, const FVector& Size) const
    {
        const bool bLongX = Size.X > Size.Y;
        const double Length = FMath::Max(Size.X, Size.Y);
        const double Width = FMath::Min(Size.X, Size.Y);
        const FPlacement P{Center, FRotator(0., bLongX ? 90. : 0., 0.)};
        if (Index % 3 == 0) {
            // 用四排梯形袋替换部分矮墙的外观。隔排多放一只、稍微收窄，使袋缝交错，堆顶仍与原掩体齐平。
            const double RowHeight = Size.Z * .25;
            const int32 BaseCount = FMath::Max(2, FMath::RoundToInt32(Length / 62.));
            for (int32 Row = 0; Row < 4; ++Row) {
                const int32 Count = BaseCount + Row % 2;
                const double Pitch = Length / Count;
                for (int32 I = 0; I < Count; ++I) {
                    const double Y = (I + .5 - Count * .5) * Pitch;
                    P.Place(Sand, {0, Y, (Row - 1.5) * RowHeight},
                            {Width * (1. - Row * .035), Pitch, RowHeight});
                }
            }
        } else {
            // 钢板和护角不超过原有的盒体，视觉轮廓与命中区域保持一致。
            P.Place(Steel, FVector::ZeroVector, {Width - 2., Length, Size.Z - 2.});
            P.Place(Yellow, {0, 0, Size.Z * .5 - 4.}, {Width, Length, 8.});
            for (double Side : {-1., 1.})
                P.Place(Zinc, {0, Side * (Length * .5 - 18.), -4.}, {Width, 14., Size.Z - 8.});
            Scene.AddMetalBounds(Center, Size);
        }
    }

    void Ground(const FVector& Center, const FVector& Size) const
    {
        const FVector Surface = Center + FVector(0, 0, Size.Z * .5);
        // 延长外圈地坪承接吊车和货箱，略低于可走地板，避免重叠的表面在远处闪烁。
        Slab->AddInstance(Box(Surface - FVector(0, 0, 68), {Size.X + 4200., Size.Y + 4200., 120}));
        for (int32 Axis = 0; Axis < 2; ++Axis) {
            const int32 Limit = FMath::FloorToInt32((Size[Axis] - 90.) / 1200.);
            for (int32 I = -Limit; I <= Limit; ++I) {
                FVector At = Surface + FVector(0, 0, .13);
                At[Axis] += I * 600.;
                FVector Span(1.6, 1.6, .24);
                Span[1 - Axis] = Size[1 - Axis] - 90.;
                Steel->AddInstance(Box(At, Span));
            }
        }
        const int32 Marks = FMath::FloorToInt32((Size.X - 240.) / 600.);
        for (double Side : {-1., 1.})
            for (int32 I = -Marks; I <= Marks; ++I)
                White->AddInstance(Box(Surface + FVector(I * 300., Side * 600., .44), {152, 9, .55}));
        // 从出生区读出起跑线的位置，玩家一落地就能看到前进方向。
        for (const auto& Zone : Scene.Layout.Zones) {
            const double X = Zone.Center.X + (Zone.Team ? -1. : 1.) * Zone.HalfSize.X;
            Yellow->AddInstance(Box({X, Zone.Center.Y, Surface.Z + .5}, {12., Zone.HalfSize.Y * 2., .7}));
        }
    }

    void Solid(int32 Index, const FTransform& Transform, bool bGround) const
    {
        const FVector C = Transform.GetLocation();
        const FVector S = Transform.GetScale3D() * 100.;
        const double Length = FMath::Max(S.X, S.Y);
        const double Width = FMath::Min(S.X, S.Y);

        // 只替换尺寸相符的实体。斜坡、台阶和可破坏墙块保留原始变换和编号。
        const bool bLevel = Transform.GetRotation().IsIdentity();
        if (!bGround && bLevel && Width >= 210. && Width <= 265. && Length >= 440. &&
            Length <= 1320. && S.Z >= 235. && S.Z <= 270.) {
            Container({C, FRotator(0., S.X > S.Y ? 90. : 0., 0.)}, Width, Length, S.Z, Index);
            Scene.AddMetalBounds(C, S);
        } else if (!bGround && bLevel && Width <= 45. && Length >= 150. && S.Z >= 80. && S.Z <= 105.) {
            Cover(Index, C, S);
        } else {
            Slab->AddInstance(Transform);
            if (bGround) Ground(C, S);
            else if (bLevel && Length >= 6600. && Width <= 60. && S.Z >= 240.) Perimeter(Index, C, S);
        }
    }
};
} // namespace

bool BuildTrainingRange(FBfBattlefieldBuilder& Scene)
{
    const FRange Range(Scene);
    // 斜坡和平台共用混凝土材质。斜坡单独成组，不经过集装箱、沙袋或外墙的尺寸判断。
    return Scene.DrawLayout(
        [&](int32 I, const FTransform& T, bool bGround, bool) { Range.Solid(I, T, bGround); },
        [&](int32 B, int32, const FTransform& T, FAddPart Piece) {
            Piece(Range.Slab, T);
            const FVector S = T.GetScale3D() * 100.;
            if (S.Z > 60.) {
                // 在墙块自己的坐标系里贴色带，倾斜时跟着墙面转，倒塌时跟着墙块消失。
                const FVector Offset = T.GetRotation().RotateVector(FVector(0, 0, S.Z * .5 - 20.));
                Piece(B == 0 ? Range.Red : Range.Steel, FTransform(T.GetRotation(),
                    T.GetLocation() + Offset, FVector(S.X + 2., S.Y + 2., 17.) / 100.));
            }
        }, Range.Slab->GetMaterial(0));
}
} // namespace BfBattlefield
