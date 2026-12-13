#include "SBfDeployMapWidget.h"

#include "BfContentCatalog.h"
#include "BfFirstPersonPawn.h"
#include "BfLanguage.h"
#include "BfRenderDirectorActor.h"
#include "BfSlateStyle.h"
#include "Fonts/FontMeasure.h"
#include "Framework/Application/SlateApplication.h"
#include "InputCoreTypes.h"
#include "Layout/Geometry.h"
#include "Rendering/DrawElements.h"
#include "Rendering/SlateRenderer.h"

namespace
{
using namespace BfSlateStyle;

const FLinearColor Ink(.005f, .015f, .025f);
const FLinearColor Crimson = FLinearColor::FromSRGBColor(FColor(0xE8, 0x45, 0x3C));

// 世界坐标用厘米，控件坐标用 Slate 的逻辑像素。向北走会增加世界 X，却要减少屏幕 Y。
// 所有地物、人物和可点击的图标都用同一把尺子，窗口缩放时它们仍然对齐。
struct FChart
{
    const FGeometry& Geometry;
    FSlateWindowElementList& Elements;
    int32 Layer;
    FVector2f Size;
    FVector2D Center;
    float Scale;

    FVector2f Project(double X, double Y) const
    {
        return Size * .5f + FVector2f(float(Y - Center.Y), float(Center.X - X)) * Scale;
    }

    FVector2f Project(FVector P) const { return Project(P.X, P.Y); }

    void Box(FVector2f TopLeft, FVector2f Extent, FLinearColor Color) const
    {
        FSlateDrawElement::MakeBox(Elements, Layer, Geometry.ToPaintGeometry(Extent, FSlateLayoutTransform(TopLeft)),
                                   Solid(), ESlateDrawEffect::None, Color);
    }

    void Stroke(TArray<FVector2f> Points, FLinearColor Color, float Thickness = 1.f) const
    {
        FSlateDrawElement::MakeLines(Elements, Layer, Geometry.ToPaintGeometry(), MoveTemp(Points),
                                    ESlateDrawEffect::None, Color, true, Thickness);
    }

    void Ring(FVector2f P, float Radius, FLinearColor Color, float Thickness = 1.f) const
    {
        TArray<FVector2f> Points;
        Points.Reserve(41);
        for (int32 I = 0; I <= 40; ++I)
            Points.Add(P + FVector2f(Radius, 0).GetRotated(I * 9.f));
        Stroke(MoveTemp(Points), Color, Thickness);
    }

    // 文字先量宽高再居中，中文、英文和单个字母都能放在图标正中。
    void Label(FVector2f P, const FString& Text, int32 FontSize, FLinearColor Color, bool bBackdrop = false) const
    {
        const FSlateFontInfo Font = BfLanguage::Font(TEXT("Bold"), FontSize);
        const FVector2f Extent = FSlateApplication::Get().GetRenderer()->GetFontMeasureService()->Measure(Text, Font);
        if (bBackdrop)
        {
            const FVector2f Padding(10, 5);
            const float Margin = Extent.X * .5f + Padding.X + 3;
            P.X = FMath::Clamp(P.X, Margin, Size.X - Margin);
            Box(P - Extent * .5f - Padding, Extent + Padding * 2.f, Ink);
        }
        const FPaintGeometry Area = Geometry.ToPaintGeometry(Extent, FSlateLayoutTransform(P - Extent * .5f));
        FSlateDrawElement::MakeText(Elements, Layer + 1, Area, Text, Font, ESlateDrawEffect::None, Color);
    }

    // 菱形旗点由两个旋转 45 度的正方形叠成。大本营与小队保持方形，方便快速辨认。
    void Badge(FVector2f P, float Side, bool bDiamond, FLinearColor Color) const
    {
        const FVector2f Extent(Side, Side);
        const FPaintGeometry Area = Geometry.ToPaintGeometry(Extent, FSlateLayoutTransform(P - Extent * .5f));
        FSlateDrawElement::MakeRotatedBox(Elements, Layer, Area, Solid(), ESlateDrawEffect::None,
            bDiamond ? UE_PI * .25f : 0.f, TOptional<FVector2f>(), FSlateDrawElement::RelativeToElement, Color);
    }
};

// 只有港区先铺运河，再盖上两岸和桥。其他场地只画地面。每一格代表实际的十米。
void DrawTerrain(FChart& Map, const ABfRenderDirectorActor& Director, const FBox2D& Bounds)
{
    const FVector2f A = Map.Project(Bounds.Max.X, Bounds.Min.Y);
    const FVector2f B = Map.Project(Bounds.Min.X, Bounds.Max.Y);
    const float Grid = Map.Scale * 1000.f;
    const FLinearColor Rim = Muted.CopyWithNewOpacity(.63f);
    // 避免多层颜色叠成不透明的底板，保留相机下方的实时水面和街道。
    Map.Box({0, 0}, Map.Size, Ink.CopyWithNewOpacity(.26f));
    const bool bHarbor = Director.GetCurrentThemeId() == TEXT("rotterdam_harbor");
    if (bHarbor) Map.Box(A, B - A, FLinearColor(.005f, .13f, .24f, .46f));
    for (const FBox2D& Bank : Director.GetBankBounds())
    {
        const FVector2f Min = Map.Project(Bank.Max.X, Bank.Min.Y);
        const FVector2f Max = Map.Project(Bank.Min.X, Bank.Max.Y);
        Map.Box(Min, Max - Min, FLinearColor(.035f, .062f, .086f, .54f));
        if (!bHarbor) continue;
        const float Shore = Bank.GetCenter().Y < Map.Center.Y ? Max.X : Min.X;
        Map.Box({Shore - 1, Min.Y}, {2, Max.Y - Min.Y}, Rim);
    }
    const FLinearColor GridColor = White.CopyWithNewOpacity(.13f);
    for (float X = A.X; X < B.X; X += Grid) Map.Box({X, A.Y}, {1, B.Y - A.Y}, GridColor);
    for (float Y = A.Y; Y < B.Y; Y += Grid) Map.Box({A.X, Y}, {B.X - A.X, 1}, GridColor);
    for (const FBox2D& Bridge : Director.GetBridgeBounds())
    {
        const FVector2f Min = Map.Project(Bridge.Max.X, Bridge.Min.Y);
        const FVector2f Max = Map.Project(Bridge.Min.X, Bridge.Max.Y);
        Map.Box(Min, Max - Min, FLinearColor(.13f, .20f, .24f, .92f));
        Map.Box(Min, {Max.X - Min.X, 2}, Rim);
        Map.Box({Min.X, Max.Y - 2}, {Max.X - Min.X, 2}, Rim);
    }

    // 普通掩体在数组前面。后面才是可破坏的建筑，整栋倒塌时不再画出原来的轮廓。
    const auto& Frame = Director.GetFrame();
    const auto& Footprints = Director.GetMapFootprints();
    for (int32 I = 0; I < Footprints.Num(); ++I)
    {
        const int32 Building = I - Director.GetCoverFootprintCount();
        if (Building >= 0 && Building < int32(Frame.building_count) && !Frame.alive_masks[Building]) continue;
        const FBox2D& Bounds2D = Footprints[I];
        const FVector2f Min = Map.Project(Bounds2D.Max.X, Bounds2D.Min.Y);
        const FVector2f Max = Map.Project(Bounds2D.Min.X, Bounds2D.Max.Y);
        Map.Box(Min - FVector2f(1, 1), Max - Min + FVector2f(2, 2), Building < 0 ? Ink : Rim);
        Map.Box(Min, Max - Min, Building < 0 ? Rim : FLinearColor(.16f, .22f, .24f, .95f));
    }

    // 四角的短线标出地图范围。右下角的比例尺与网格使用相同长度。
    ++Map.Layer;
    for (float X : {A.X, B.X})
        for (float Y : {A.Y, B.Y})
            Map.Stroke({{X + (X == A.X ? 14 : -14), Y}, {X, Y}, {X, Y + (Y == A.Y ? 14 : -14)}}, Rim, 2.f);
    Map.Stroke({{13, 27}, {20, 12}, {27, 27}, {20, 23}, {13, 27}}, White, 2.f);
    Map.Label({20, 40}, BfLanguage::Text(TEXT("北"), TEXT("N")), 11, White);
    const FVector2f End = Map.Size - FVector2f(14, 14);
    Map.Stroke({End - FVector2f(Grid, 5), End - FVector2f(Grid, 0), End, End - FVector2f(0, 5)}, White, 1.5f);
    Map.Label(End - FVector2f(Grid * .5f, 16), BfLanguage::Text(TEXT("10 米"), TEXT("10 m")), 10, White);
}

void DrawSoldiers(FChart& Map, const ABfFirstPersonPawn& Owner, const bf::shell::BfFrame& Frame)
{
    const int32 Local = Frame.hud.local_slot_id;
    for (int32 Slot = 0; Slot < SIM_MAX_PLAYERS; ++Slot)
    {
        const auto& Soldier = Frame.soldiers[Slot];
        if (Slot == Local || !Soldier.scale[0] || !Frame.health[Slot]) continue;
        const FVector2f P = Map.Project(Soldier.position[0], Soldier.position[1]);
        if (Slot % 2 != Local % 2)
        {
            // 不直接显示所有敌军。沿用战斗 HUD 的侦察期限，过期的标记自动消失。
            if (!Owner.IsEnemyRevealed(Slot)) continue;
            Map.Box(P - FVector2f(5, 5), {10, 10}, Ink);
            Map.Box(P - FVector2f(4, 4), {8, 8}, Crimson);
            continue;
        }
        // 同队按槽号每八格分一组。箭头指向队员朝向，绿色代表本小队。
        const bool bSquad = Slot / 8 == Local / 8;
        const auto& Q = Soldier.rotation;
        const FVector Facing = FQuat(Q[0], Q[1], Q[2], Q[3]).GetForwardVector();
        const FVector2f Front = FVector2f(float(Facing.Y), float(-Facing.X)).GetSafeNormal() * (bSquad ? 6.f : 4.5f);
        const FVector2f Side(-Front.Y, Front.X);
        const FVector2f Base = P - Front * .55f;
        Map.Stroke({Base - Side, P + Front, Base + Side}, Ink, 5.f);
        Map.Stroke({Base - Side, P + Front, Base + Side}, bSquad ? Green : Blue, 2.5f);
    }
}

FLinearColor NodeColor(uint8 Id, EBfSpawnStatus Status)
{
    if (Status == EBfSpawnStatus::Available) return Id == SBfDeployMapWidget::SquadId ? Green : Blue;
    if (Status == EBfSpawnStatus::Contested) return Amber;
    if (Status == EBfSpawnStatus::Enemy) return Crimson;
    return Muted;
}

const TCHAR* HoverHint(uint8 Id, EBfSpawnStatus Status, bool bReady)
{
    using BfLanguage::Text;
    if (Status == EBfSpawnStatus::Contested) return Text(TEXT("激烈争夺"), TEXT("CONTESTED"));
    if (Status == EBfSpawnStatus::Enemy) return Text(TEXT("敌方控制"), TEXT("ENEMY CONTROL"));
    if (Status == EBfSpawnStatus::Neutral) return Text(TEXT("中立据点"), TEXT("NEUTRAL"));
    if (Status != EBfSpawnStatus::Available) return Text(TEXT("不可部署"), TEXT("UNAVAILABLE"));
    if (Id == SBfDeployMapWidget::SquadId) return Text(TEXT("最近的存活队友"), TEXT("NEAREST SQUADMATE"));
    return bReady ? Text(TEXT("双击立即部署"), TEXT("DOUBLE-CLICK TO DEPLOY"))
                  : Text(TEXT("单击选择部署点"), TEXT("CLICK TO SELECT"));
}
} // namespace

void SBfDeployMapWidget::Construct(const FArguments& Args)
{
    Pawn = Args._Pawn;
    SetClipping(EWidgetClipping::ClipToBounds);
    ForceVolatile(true); // 战况和脉冲每帧都在变，不能复用上一帧的绘制结果。
}

int32 SBfDeployMapWidget::OnPaint(const FPaintArgs&, const FGeometry& Geometry, const FSlateRect&,
                                 FSlateWindowElementList& Elements, int32 Layer, const FWidgetStyle&, bool) const
{
    Nodes.Reset();
    const ABfFirstPersonPawn* Owner = Pawn.Get();
    const ABfRenderDirectorActor* Director = Owner ? Owner->GetDirector() : nullptr;
    if (!Director || Owner->GetDeployPhase() != EBfDeployPhase::Overview) return Layer;

    FBox2D Bounds(ForceInit);
    for (const FBox2D& Bank : Director->GetBankBounds()) Bounds += Bank;
    const FVector2f Size = Geometry.GetLocalSize();
    if (!Bounds.bIsValid || Bounds.GetSize().GetMin() <= 0 || Size.GetMin() < 100.f) return Layer;
    const float Scale = FMath::Min((Size.X - 52.f) / float(Bounds.GetSize().Y), (Size.Y - 52.f) / float(Bounds.GetSize().X));
    FChart Map{Geometry, Elements, Layer, Size, Bounds.GetCenter(), Scale};
    DrawTerrain(Map, *Director, Bounds);
    Map.Layer += 2;
    const auto& Frame = Director->GetFrame();
    DrawSoldiers(Map, *Owner, Frame);

    // 最多八个据点都可查看，只有前六个能编码为部署按钮，后两个只画标记。
    const int32 Count = FMath::Min<int32>(Frame.hud.flag_count, SIM_MAX_FLAGS);
    for (int32 I = MaxDeployFlags; I < Count; ++I)
    {
        const auto& Flag = Frame.hud.flags[I];
        const FVector2f P = Map.Project(100. * Flag.center[2], 100. * Flag.center[0]);
        const FLinearColor Tint = Flag.occupants[0] && Flag.occupants[1] ? Amber : Flag.owner > 1 ? Muted
            : FLinearColor::FromSRGBColor(BfContentCatalog::GetFaction(Flag.owner).Accent);
        Map.Badge(P, 23, true, Tint);
        Map.Badge(P, 19, true, Ink);
        Map.Label(P, FString::Chr(TCHAR('A' + I)), 11, White);
    }
    // 固定点先放。若队友正好站在旗点上，把小队按钮稍移到旁边，用引线标出真实位置。
    for (uint8 Id = 0; Id <= MaxDeployFlags && Id <= Count; ++Id)
        Nodes.Add(FNode{Id, Map.Project(Owner->GetSpawnPosition(Id))});
    const auto FreePosition = [&](FVector2f Anchor, float Clearance)
    {
        for (int32 I = 0; I <= 8; ++I)
        {
            const FVector2f P = I == 0 ? Anchor : Anchor + FVector2f(Clearance + 8, 0).GetRotated((I - 1) * 45.f);
            if (P.X < 28 || P.Y < 28 || P.X > Size.X - 28 || P.Y > Size.Y - 28) continue;
            if (!Nodes.ContainsByPredicate([&](const FNode& N) { return FVector2f::DistSquared(P, N.Center) < Clearance * Clearance; }))
                return P;
        }
        return Anchor;
    };
    ++Map.Layer;
    if (Owner->GetSpawnStatus(SquadId) == EBfSpawnStatus::Available)
    {
        const FVector2f Mate = Map.Project(Owner->GetSpawnPosition(SquadId));
        const FVector2f Button = FreePosition(Mate, 54.f);
        if (Button != Mate) Map.Stroke({Mate, Button}, Green, 1.5f);
        Nodes.Add(FNode{SquadId, Button});
    }

    // 猩红线记录倒地时的来袭方向，不会跟踪已离开的击杀者。蓝色虚线预览新的落点。
    const FBfKillerRecap& Recap = Owner->GetKillerRecap();
    const FVector2f Death = Map.Project(Recap.DeathPosition);
    const FVector2f Cross = FreePosition(Death, 39.f);
    if (Death != Cross) Map.Stroke({Death, Cross}, Crimson, 1.5f);
    if (Recap.KillerSlot != INDEX_NONE && !Recap.bVoluntary)
    {
        const FVector2f Killer = Map.Project(Recap.KillerPosition);
        Map.Stroke({Death, Killer}, Crimson, 2.f);
        Map.Ring(Killer, 9, Crimson, 2.f);
    }
    const FSlateApplication& App = FSlateApplication::Get();
    const int32 Hover = IsHovered() && !Owner->IsMenuOpen() ? HitNode(Geometry.AbsoluteToLocal(App.GetCursorPos())) : INDEX_NONE;
    const float Pulse = .5f + .5f * float(FMath::Sin(App.GetCurrentTime() * 5.));
    for (const FNode& Node : Nodes)
    {
        if (Node.Id != Owner->GetSelectedSpawnPoint()) continue;
        FSlateDrawElement::MakeDashedLines(Elements, Map.Layer, Geometry.ToPaintGeometry(), {Cross, Node.Center},
                                            ESlateDrawEffect::None, Blue, 2.f, 6.f);
        Map.Ring(Node.Center, 29 + Pulse * 6, Blue.CopyWithNewOpacity(.9f - Pulse * .65f), 2.5f);
        Map.Ring(Node.Center, 26, Blue, 1.5f);
    }
    ++Map.Layer;
    for (float Sign : {-1.f, 1.f})
    {
        const FVector2f Arm(7, Sign * 7);
        Map.Stroke({Cross - Arm, Cross + Arm}, Ink, 6.f);
        Map.Stroke({Cross - Arm, Cross + Arm}, Crimson, 3.5f);
    }
    ++Map.Layer;
    for (const FNode& Node : Nodes)
    {
        const bool bHover = Node.Id == Hover;
        const bool bFlag = Node.Id > 0 && Node.Id != SquadId;
        const bool bSelected = Node.Id == Owner->GetSelectedSpawnPoint();
        const bool bChineseHQ = Node.Id == 0 && BfLanguage::IsChinese();
        const float Side = (bFlag ? 27.f : bChineseHQ ? 42.f : 34.f) + (bHover ? 6.f : 0.f);
        const FLinearColor Tint = NodeColor(Node.Id, Owner->GetSpawnStatus(Node.Id));
        Map.Badge(Node.Center, Side + 3, bFlag, Ink);
        Map.Badge(Node.Center, Side, bFlag, bHover ? White : Tint);
        Map.Badge(Node.Center, Side - 4, bFlag, bSelected ? Tint : Ink);
        const FString Text = bFlag ? FString::Chr(TCHAR('A' + Node.Id - 1)) :
            FString(Node.Id == 0 ? BfLanguage::Text(TEXT("大本营"), TEXT("HQ")) : BfLanguage::Text(TEXT("小队"), TEXT("SQ")));
        Map.Label(Node.Center, Text, (bFlag ? 14 : bChineseHQ ? 9 : 10) + (bHover ? 1 : 0), bSelected ? Ink : White);
    }
    if (Hover != INDEX_NONE)
    {
        // 提示放在最高层，贴近上边缘时改放到按钮下方。
        Map.Layer += 2;
        const uint8 Id = uint8(Hover);
        const FVector2f P = GetNodeCenter(Id).GetValue();
        Map.Label(P + FVector2f(0, P.Y < 68 ? 50 : -50),
                  HoverHint(Id, Owner->GetSpawnStatus(Id), Owner->CanDeploy()), 11, White, true);
    }
    return Map.Layer + 1;
}

TOptional<FVector2f> SBfDeployMapWidget::GetNodeCenter(uint8 Id) const
{
    for (const FNode& Node : Nodes)
        if (Node.Id == Id) return Node.Center;
    return {};
}

int32 SBfDeployMapWidget::HitNode(FVector2f Local) const
{
    for (const FNode& Node : Nodes)
        if (FVector2f::DistSquared(Local, Node.Center) <= 24.f * 24.f) return Node.Id;
    return INDEX_NONE;
}

FCursorReply SBfDeployMapWidget::OnCursorQuery(const FGeometry& Geometry, const FPointerEvent& Event) const
{
    const int32 Id = HitNode(Geometry.AbsoluteToLocal(Event.GetScreenSpacePosition()));
    if (!Pawn.IsValid() || Pawn->IsMenuOpen() || Id == INDEX_NONE) return FCursorReply::Unhandled();
    const bool bAvailable = Pawn->GetSpawnStatus(uint8(Id)) == EBfSpawnStatus::Available;
    return FCursorReply::Cursor(bAvailable ? EMouseCursor::Hand : EMouseCursor::SlashedCircle);
}

FReply SBfDeployMapWidget::ChooseNode(const FGeometry& Geometry, const FPointerEvent& Event, bool bConfirm)
{
    ABfFirstPersonPawn* Owner = Pawn.Get();
    if (!Owner || Owner->IsMenuOpen() || Owner->GetDeployPhase() != EBfDeployPhase::Overview ||
        Event.GetEffectingButton() != EKeys::LeftMouseButton) return FReply::Unhandled();

    // 点击时重新查一次归属。即便鼠标停在同一处，据点也可能已经失守。
    const int32 Id = HitNode(Geometry.AbsoluteToLocal(Event.GetScreenSpacePosition()));
    if (Id != INDEX_NONE && Owner->GetSpawnStatus(uint8(Id)) == EBfSpawnStatus::Available)
    {
        Owner->SelectDeploySpawnPoint(uint8(Id));
        if (bConfirm && Owner->CanDeploy()) Owner->RequestDeploy(uint8(Id), Owner->GetSelectedDeployWeapon());
    }
    return FReply::Handled();
}

FReply SBfDeployMapWidget::OnMouseButtonDown(const FGeometry& Geometry, const FPointerEvent& Event)
{
    return ChooseNode(Geometry, Event, false);
}

FReply SBfDeployMapWidget::OnMouseButtonDoubleClick(const FGeometry& Geometry, const FPointerEvent& Event)
{
    return ChooseNode(Geometry, Event, true);
}
