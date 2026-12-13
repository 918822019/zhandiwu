#pragma once

#include "Math/Color.h"
#include "Styling/SlateBrush.h"
#include "Styling/SlateTypes.h"

// Slate 是用 C++ 搭界面的工具。这里集中定义配色和样式，四个页面只要选好用途就能复用。
// Brush（画刷）描述单个矩形怎么画，Style（样式）则规定同一个控件在不同状态下用哪些画刷。
// 控件会一直借用下方返回的地址和引用，所以实现里用 static 保存它们，不能指向临时变量。
namespace BfSlateStyle
{
    // 蓝色标明主操作，琥珀色提示选中或警告。文字分为标题白和次要说明灰。
    extern const FLinearColor Blue;
    extern const FLinearColor Amber;
    extern const FLinearColor Red;
    extern const FLinearColor Green;
    extern const FLinearColor White;
    extern const FLinearColor Muted;

    // Scrim 压暗整个场景，Rail 是左侧栏，Card 和 Capsule 分别给大卡片与小标签铺底。
    const FSlateBrush* Scrim();
    const FSlateBrush* Rail();
    const FSlateBrush* Card();
    const FSlateBrush* Capsule();
    const FSlateBrush* Keycap();
    const FSlateBrush* Equipped();
    const FSlateBrush* Solid();

    // bActive 表示正显示这个页面。鼠标移到另一页时，当前页仍然保留选中状态。
    const FButtonStyle& NavButton(bool bActive);
    const FButtonStyle& PrimaryButton();
    const FButtonStyle& AmberButton();
    const FButtonStyle& GhostButton();
    const FButtonStyle& DangerButton();
    const FButtonStyle& CardButton();
    // 文本框、数值框、滑条、开关和进度条各自有不同的样式类型，不能互相代用。
    const FEditableTextBoxStyle& DarkInputStyle();
    const FSpinBoxStyle& DarkSpinBoxStyle();
    const FSliderStyle& FrostSliderStyle();
    const FCheckBoxStyle& FrostCheckBoxStyle();
    const FProgressBarStyle& FrostBarStyle();
    const FScrollBarStyle& FrostScrollBarStyle();
}
