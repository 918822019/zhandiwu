#include "BfSlateStyle.h"

#include "BfLanguage.h"
#include "Brushes/SlateColorBrush.h"
#include "Brushes/SlateRoundedBoxBrush.h"
#include "Styling/CoreStyle.h"

namespace BfSlateStyle
{
// 设计稿通常给出 0 到 255 的 sRGB 色值。先转成线性颜色，后面混色和调亮才会符合引擎的计算方式。
const FLinearColor Blue  = FLinearColor::FromSRGBColor(FColor(0x2B, 0xB6, 0xFF));
const FLinearColor Amber = FLinearColor::FromSRGBColor(FColor(0xF5, 0xA6, 0x23));
const FLinearColor Red   = FLinearColor::FromSRGBColor(FColor(0xFF, 0x6D, 0x64));
const FLinearColor Green = FLinearColor::FromSRGBColor(FColor(0x7D, 0xDC, 0x5C));
const FLinearColor White = FLinearColor::FromSRGBColor(FColor(0xF4, 0xF8, 0xFB));
const FLinearColor Muted = FLinearColor::FromSRGBColor(FColor(0xC0, 0xD1, 0xDB));

namespace
{
    // 第四个数字是透明度通道，0 完全透明，1 完全遮住后景。亮天空上也要能看清卡片内的灰字。
    const FLinearColor Glass(0.010f, 0.024f, 0.040f, 0.93f);
    const FLinearColor LitGlass(0.030f, 0.125f, 0.195f, 0.96f);
    const FLinearColor Frost(0.65f, 0.84f, 0.98f, 0.22f);
    const FLinearColor Inset(0.008f, 0.017f, 0.025f, 0.89f);
    const FLinearColor Ink(0.008f, 0.016f, 0.025f);

    // Normal、Hovered、Pressed、Disabled 分别是平时、鼠标悬停、按下和禁用。
    // 按下时只改变底色和描边，内边距相同，文字就不会在点击瞬间上下跳。
    FButtonStyle Button(const FLinearColor& Fill, const FLinearColor& Hover, const FLinearColor& Press,
                        const FLinearColor& Outline, const FLinearColor& HoverOutline,
                        const FLinearColor& Foreground = White)
    {
        FButtonStyle Style;
        Style.SetNormal(FSlateRoundedBoxBrush(Fill, 2.f, Outline, 1.f))
            .SetHovered(FSlateRoundedBoxBrush(Hover, 2.f, HoverOutline, 1.f))
            .SetPressed(FSlateRoundedBoxBrush(Press, 2.f, HoverOutline, 1.f))
            .SetDisabled(FSlateRoundedBoxBrush(Glass, 2.f, Frost, 1.f))
            .SetNormalForeground(Foreground).SetHoveredForeground(Foreground)
            .SetPressedForeground(Foreground).SetDisabledForeground(Muted)
            .SetNormalPadding(FMargin(0)).SetPressedPadding(FMargin(0));
        return Style;
    }
}

const FSlateBrush* Scrim()
{
    static const FSlateColorBrush Brush(FLinearColor(0.006f, 0.017f, 0.024f, 0.54f));
    return &Brush;
}

const FSlateBrush* Rail()
{
    static const FSlateColorBrush Brush(FLinearColor(0.008f, 0.017f, 0.027f, 0.94f));
    return &Brush;
}

const FSlateBrush* Card()
{
    // 参数依次是填充色、圆角半径、描边颜色、描边宽度。背景模糊由主菜单单独绘制一次。
    static const FSlateRoundedBoxBrush Brush(Glass, 3.f, Frost, 1.f);
    return &Brush;
}

const FSlateBrush* Capsule()
{
    static const FSlateRoundedBoxBrush Brush(Inset, 3.f, Frost, 1.f);
    return &Brush;
}

const FSlateBrush* Keycap()
{
    static const FSlateRoundedBoxBrush Brush(Inset, 4.f, Blue.CopyWithNewOpacity(0.55f), 1.f);
    return &Brush;
}

const FSlateBrush* Equipped()
{
    static const FSlateRoundedBoxBrush Brush(Glass, 3.f, Amber, 2.f);
    return &Brush;
}

const FSlateBrush* Solid()
{
    // 纯白画刷与控件传入的颜色相乘，得到的就是目标色，适合分隔线和小标记。
    static const FSlateColorBrush Brush(FLinearColor::White);
    return &Brush;
}

const FButtonStyle& NavButton(bool bActive)
{
    static const FButtonStyle Idle = Button(FLinearColor::Transparent, LitGlass, Glass,
                                             FLinearColor::Transparent, Blue.CopyWithNewOpacity(.60f));
    static const FButtonStyle Active = Button(LitGlass, FLinearColor(0.09f, 0.18f, 0.25f, 0.92f),
                                               Glass, Blue.CopyWithNewOpacity(.42f), Blue);
    return bActive ? Active : Idle;
}

const FButtonStyle& PrimaryButton()
{
    // Lerp 从第一种颜色往第二种颜色靠近一些。悬停变亮，按下变暗，深色文字保持不变。
    static const FButtonStyle Style = Button(Blue, FMath::Lerp(Blue, White, 0.23f),
                                             FMath::Lerp(Blue, Ink, 0.18f), Blue, White, Ink);
    return Style;
}

const FButtonStyle& AmberButton()
{
    static const FButtonStyle Style = Button(Amber, FMath::Lerp(Amber, White, 0.23f),
                                             FMath::Lerp(Amber, Ink, 0.18f), Amber, White, Ink);
    return Style;
}

const FButtonStyle& GhostButton()
{
    static const FButtonStyle Style = Button(Inset, LitGlass, Glass, Frost, Blue);
    return Style;
}

const FButtonStyle& DangerButton()
{
    static const FButtonStyle Style = Button(FLinearColor(0.14f, 0.025f, 0.028f, 0.80f),
                                             FLinearColor(0.24f, 0.04f, 0.035f, 0.94f),
                                             FLinearColor(0.10f, 0.015f, 0.02f),
                                             Red.CopyWithNewOpacity(0.65f), Red);
    return Style;
}

const FButtonStyle& CardButton()
{
    static const FButtonStyle Style = Button(FLinearColor::Transparent, LitGlass, Glass,
                                             FLinearColor::Transparent, Blue.CopyWithNewOpacity(.72f));
    return Style;
}

const FEditableTextBoxStyle& DarkInputStyle()
{
    // 从引擎自带的输入框样式复制一份再换色，保留光标、选区和中文输入法组字时的下划线。
    // [] { ... }() 表示定义后马上调用一个小函数，第一次使用时生成样式，以后直接复用。
    static const FEditableTextBoxStyle Style = [] {
        auto Input = FCoreStyle::Get().GetWidgetStyle<FEditableTextBoxStyle>("NormalEditableTextBox");
        Input.SetFont(BfLanguage::Font(TEXT("Regular"), 12))
            .SetBackgroundImageNormal(FSlateRoundedBoxBrush(Inset, 4.f, Frost, 1.f))
            .SetBackgroundImageHovered(FSlateRoundedBoxBrush(Inset, 4.f, Blue.CopyWithNewOpacity(0.48f), 1.f))
            .SetBackgroundImageFocused(FSlateRoundedBoxBrush(Inset, 4.f, Blue, 1.f))
            .SetBackgroundImageReadOnly(FSlateRoundedBoxBrush(Inset, 4.f, Frost, 1.f))
            .SetBackgroundColor(FLinearColor::White)
            .SetForegroundColor(White).SetFocusedForegroundColor(White).SetReadOnlyForegroundColor(White)
            .SetPadding(FMargin(10, 6));
        return Input;
    }();
    return Style;
}

const FSpinBoxStyle& DarkSpinBoxStyle()
{
    // 可拖动的数值框用于选择人数。外框表示输入焦点，内部浅蓝色条表示数值占可用范围的比例。
    static const FSpinBoxStyle Style = [] {
        auto Spin = FCoreStyle::Get().GetWidgetStyle<FSpinBoxStyle>("SpinBox");
        Spin.SetBackgroundBrush(FSlateRoundedBoxBrush(Inset, 4.f, Frost, 1.f))
            .SetHoveredBackgroundBrush(FSlateRoundedBoxBrush(Inset, 4.f, Blue.CopyWithNewOpacity(0.48f), 1.f))
            .SetActiveBackgroundBrush(FSlateRoundedBoxBrush(Inset, 4.f, Blue, 1.f))
            .SetInactiveFillBrush(FSlateRoundedBoxBrush(Blue.CopyWithNewOpacity(0.10f), 3.f))
            .SetHoveredFillBrush(FSlateRoundedBoxBrush(Blue.CopyWithNewOpacity(0.17f), 3.f))
            .SetActiveFillBrush(FSlateRoundedBoxBrush(Blue.CopyWithNewOpacity(0.24f), 3.f))
            .SetForegroundColor(White).SetTextPadding(FMargin(8, 4)).SetInsetPadding(FMargin(1));
        return Spin;
    }();
    return Style;
}

const FSliderStyle& FrostSliderStyle()
{
    // 滑条由细轨道和可拖动的圆点组成。悬停时只改变圆点配色，保持鼠标命中范围不变。
    static const FSliderStyle Style = [] {
        const FVector2f ThumbSize(16, 16);
        FSliderStyle Slider;
        Slider.SetBarThickness(3.f)
            .SetNormalBarImage(FSlateRoundedBoxBrush(Frost, 1.5f))
            .SetHoveredBarImage(FSlateRoundedBoxBrush(Blue.CopyWithNewOpacity(0.52f), 1.5f))
            .SetDisabledBarImage(FSlateRoundedBoxBrush(Frost, 1.5f))
            .SetNormalThumbImage(FSlateRoundedBoxBrush(Blue, 8.f, White.CopyWithNewOpacity(0.62f), 1.f, ThumbSize))
            .SetHoveredThumbImage(FSlateRoundedBoxBrush(White, 8.f, Blue, 2.f, ThumbSize))
            .SetDisabledThumbImage(FSlateRoundedBoxBrush(Muted, 8.f, ThumbSize));
        return Slider;
    }();
    return Style;
}

const FCheckBoxStyle& FrostCheckBoxStyle()
{
    // 开关关闭时画空框，开启时填蓝。额外设置未确定状态，避免出现与菜单不搭的默认图案。
    static const FCheckBoxStyle Style = [] {
        const FVector2f Size(17, 17);
        const FSlateRoundedBoxBrush Empty(Inset, 3.f, Frost, 1.f, Size);
        const FSlateRoundedBoxBrush EmptyHover(LitGlass, 3.f, Blue, 1.f, Size);
        const FSlateRoundedBoxBrush Checked(Blue, 3.f, Blue, 1.f, Size);
        const FSlateRoundedBoxBrush CheckedHover(Blue, 3.f, White, 1.f, Size);
        FCheckBoxStyle Check;
        Check.SetUncheckedImage(Empty).SetUncheckedHoveredImage(EmptyHover).SetUncheckedPressedImage(EmptyHover)
            .SetCheckedImage(Checked).SetCheckedHoveredImage(CheckedHover).SetCheckedPressedImage(CheckedHover)
            .SetUndeterminedImage(EmptyHover).SetUndeterminedHoveredImage(EmptyHover).SetUndeterminedPressedImage(EmptyHover)
            .SetForegroundColor(White).SetCheckedForegroundColor(White)
            .SetBorderBackgroundColor(FLinearColor::White).SetPadding(FMargin(8, 0, 0, 0));
        return Check;
    }();
    return Style;
}

const FProgressBarStyle& FrostBarStyle()
{
    // 进度条和滑条不同，进度条只读。白色填充允许各页自行上色，关闭流光动画便于对比长度。
    static const FProgressBarStyle Style = [] {
        const FVector2f Size(5, 5);
        FProgressBarStyle Bar;
        Bar.SetBackgroundImage(FSlateRoundedBoxBrush(Frost, 2.f, Size))
            .SetFillImage(FSlateRoundedBoxBrush(FLinearColor::White, 2.f, Size))
            .SetMarqueeImage(FSlateRoundedBoxBrush(Blue, 2.f, Size))
            .SetEnableFillAnimation(false);
        return Bar;
    }();
    return Style;
}

const FScrollBarStyle& FrostScrollBarStyle()
{
    // 滚动条上的短块也叫 Thumb。悬停时变白，拖动时变蓝，便于辨认当前抓住的是哪一栏。
    static const FScrollBarStyle Style = [] {
        const FVector2f Size(7, 7);
        FScrollBarStyle Bar;
        Bar.SetThickness(7.f)
            .SetVerticalBackgroundImage(FSlateRoundedBoxBrush(Inset, 3.f, Size))
            .SetNormalThumbImage(FSlateRoundedBoxBrush(Muted.CopyWithNewOpacity(.78f), 3.f, Size))
            .SetHoveredThumbImage(FSlateRoundedBoxBrush(White, 3.f, Size))
            .SetDraggedThumbImage(FSlateRoundedBoxBrush(Blue, 3.f, Size));
        return Bar;
    }();
    return Style;
}
}
