// ============================================================================
// 文件导读：鹿特丹港区主题地图（rotterdam_harbor）的 UE 视觉布景组装器
// ----------------------------------------------------------------------------
// 小白理解：模拟核心只关心地图包里的碰撞方块；本文件负责给这些方块“穿衣服”——
//   给道路铺石砖、给掩体加压顶与水泥袋、给可破坏墙面装屋檐与双面窗户，最后再
//   拼上运河背景街区与黄金时刻夕阳光照。
// ============================================================================
#include "BfMapThemeRotterdam.h"

#include "BfBattlefield.h"
#include "BfHarborDistrict.h"
#include "BfHarborLight.h"
#include "BfHarborPalette.h"
#include "Components/InstancedStaticMeshComponent.h"

bool BfBattlefield::BuildRotterdam(FBfBattlefieldBuilder& Scene)
{
    // 1. 初始化港区材质与实例化网格槽位，后续所有方块都往这些批量组件里添实例。
    FBfHarborPalette Palette(Scene);
    if (!Palette.Initialize()) return false;

    // 2. 静态碰撞体装扮回调：地面/桥面铺石路，直立掩体加浅色压顶、护角铁条与沙袋道具。
    const auto DrawSolid = [&](int32 I, const FTransform& T, bool bGround, bool bBridge) {
        (bGround ? (bBridge ? Palette.BridgeStone : Palette.Road) : Palette.Concrete)->AddInstance(T);
        // 水平压顶和竖直护角只适合直立的掩体。
        if (bGround || !T.GetRotation().IsIdentity()) return;
        const FVector C = T.GetLocation();
        const FVector S = T.GetScale3D() * 100;
        // 在掩体顶部铺一层压顶。长边沿 Y 轴时将装饰旋转 90 度，四角的金属条也随之转向。
        Palette.Pale->AddInstance(Box(C + FVector(0, 0, S.Z * .5 - 2), FVector(S.X + 1, S.Y + 1, 4)));
        const FRotator Turn(0, S.Y > S.X ? 90. : 0., 0);
        const double L = FMath::Max(S.X, S.Y);
        const double Depth = FMath::Min(S.X, S.Y);
        for (double End : {-1., 1.}) {
            for (double Side : {-1., 1.}) {
                const FVector Edge =
                    C + Turn.RotateVector(FVector(End * (L * .5 - 12.), Side * (Depth * .5 + 1.), 0));
                Palette.Iron->AddInstance(Box(Edge, {5., 3., S.Z - 4.}, Turn));
                Palette.Stripe->AddInstance(Box(Edge + FVector(0, 0, S.Z * .23), {17., 3.7, 10.}, Turn));
            }
        }
        if (I % 3 == 0) {
            for (int32 Sack = 0; Sack < 3; ++Sack) {
                Palette.Prop(TEXT("cement_bag"), C + Turn.RotateVector(FVector((Sack - 1) * 56., 0, S.Z * .5 - 3)),
                     Turn.Yaw + 91 + Palette.Rnd.FRandRange(-5, 5), .84);
            }
        }
    };

    // 3. 可破坏建筑构件装扮回调：按高度与楼号选砖墙/石板，并把屋檐、窗框与玻璃挂到该构件下。
    const auto DrawWall = [&](int32 B, int32 P, const FTransform& T, FAddPart Piece) {
        const FVector C = T.GetLocation();
        const FVector S = T.GetScale3D() * 100;
        const bool Panel = S.Z > 150 && S.X > 80;
        Piece(Panel ? (B % 2 ? Palette.Pale : Palette.Brick) : (S.Z < 55 ? Palette.Slate : Palette.Concrete), T);
        if (!T.GetRotation().IsIdentity()) return;
        if (Panel && C.Z > 310.) {
            Piece(Palette.Roof, Box(C + FVector(0, 0, S.Z * .5 + 10), {S.X + 1., S.Y + 38., 20.}));
            if (P % 4 != 0) {
                Piece(Palette.Brick, Box(C + FVector(0, 0, S.Z * .5 + 29), {S.X - 2., S.Y, 22.}));
            }
        }
        if (Panel) {
            // Sign 取 -1、1，分别在墙的两面加窗。所有窗框与玻璃都通过 Piece 绑定，墙炸毁时一起消失不会悬空。
            Piece(Palette.Pale, Box(C + FVector(0, 0, S.Z * .5 - 5), FVector(S.X, S.Y + 7, 10)));
            for (const int Sign : {-1, 1}) {
                FVector W = C + FVector(0, Sign * (S.Y * .5 + 1), 4);
                Piece(Palette.Pane, Box(W, {S.X * .62, 2, 95}));
                Piece(Palette.Iron, Box(W + FVector(0, Sign * 1.5, 0), {3, 2, 95}));
                Piece(Palette.Iron, Box(W + FVector(0, Sign * 1.5, 9), {S.X * .62, 2, 3}));
                Piece(Palette.Pale, Box(W - FVector(0, 0, 50), {S.X * .73, 10, 7}));
                Piece(Palette.Pale, Box(W + FVector(0, 0, 51), {S.X * .79, 9, 8}));
                for (double Rim : {-1., 1.}) {
                    Piece(Palette.Iron, Box(W + FVector(Rim * S.X * .32, Sign * 1.5, 0), {4, 3, 98}));
                }
                Piece(Palette.Timber, Box(W + FVector(S.X * .425, Sign * 1.6, 0), {S.X * .145, 3.3, 101}));
                if ((B + P) % 5 == 0) {
                    Piece(Palette.Timber, Box(W + FVector(0, Sign * 4., -8), {S.X * .75, 4., 9.}, FRotator(17, 0, 0)));
                }
            }
        }
    };

    // 4. 按 SMAP 碰撞布局逐块生成视觉实例，再补上运河周边背景街区与港口夕阳光照。
    if (!Scene.DrawLayout(DrawSolid, DrawWall, Palette.Concrete->GetMaterial(0))) return false;
    BuildHarborDistrict(Scene, Palette);
    return BuildHarborLight(Scene, Palette.WaterMI);
}
