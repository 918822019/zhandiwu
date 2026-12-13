#pragma once

#include "CoreMinimal.h"
#include "Input/CursorReply.h"
#include "Input/Events.h"
#include "Input/Reply.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/SLeafWidget.h"

class ABfFirstPersonPawn;

// 这张地图是一个没有子控件的 Slate 控件。它把场景画成平面图，再把点中的编号交给 Pawn。
class SBfDeployMapWidget final : public SLeafWidget
{
public:
    SLATE_BEGIN_ARGS(SBfDeployMapWidget) {}
        SLATE_ARGUMENT(TWeakObjectPtr<ABfFirstPersonPawn>, Pawn)
    SLATE_END_ARGS()

    void Construct(const FArguments& Args);
    // 核心用三位数值传递部署选择。0 是大本营，1～6 是据点，7 留给队友。
    static constexpr uint8 MaxDeployFlags = 6;
    static constexpr uint8 SquadId = MaxDeployFlags + 1;
    // 返回上一次实际画出的按钮中心。悬停提示和模拟鼠标点击都能复用它，找不到时返回空值。
    TOptional<FVector2f> GetNodeCenter(uint8 Id) const;
    // 这里向父控件申请一块正方形区域，绘制时还要按实际分到的空间缩放地图。
    FVector2D ComputeDesiredSize(float) const override { return FVector2D(400, 400); }
    int32 OnPaint(const FPaintArgs& Args, const FGeometry& Geometry, const FSlateRect& Clip,
                  FSlateWindowElementList& Elements, int32 Layer, const FWidgetStyle& Style,
                  bool bParentEnabled) const override;
    FCursorReply OnCursorQuery(const FGeometry& Geometry, const FPointerEvent& Event) const override;
    FReply OnMouseButtonDown(const FGeometry& Geometry, const FPointerEvent& Event) override;
    FReply OnMouseButtonDoubleClick(const FGeometry& Geometry, const FPointerEvent& Event) override;

private:
    struct FNode
    {
        uint8 Id;
        FVector2f Center;
    };
    // 先把鼠标位置换算成相对地图左上角的坐标，再看它离哪个图标的中心足够近。
    int32 HitNode(FVector2f Local) const;
    // 单击只选中可用的出生点。双击还会检查能否部署，通过后才发出请求。
    FReply ChooseNode(const FGeometry& Geometry, const FPointerEvent& Event, bool bConfirm);

    TWeakObjectPtr<ABfFirstPersonPawn> Pawn;
    // 记住上一帧真正画出来的按钮位置，点击时复用，避免队友移动时点偏。
    mutable TArray<FNode, TInlineAllocator<MaxDeployFlags + 2>> Nodes;
};
