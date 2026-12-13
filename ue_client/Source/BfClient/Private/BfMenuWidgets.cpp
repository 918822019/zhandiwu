#include "BfMenuWidgets.h"

#include "BfContentCatalog.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Layout/SWrapBox.h"

using namespace BfSlateStyle;

FText FBfMenuText::Current() const
{
    return BfLanguage::IsChinese() ? Chinese : English;
}

namespace BfMenuWidgets
{
// Slate 是 UE 的 C++ 界面库。SNew 创建控件，方括号装入子控件，+ Slot() 决定它们的排列。
// Text_Lambda 存下一个可重复调用的函数，切换语言时再读取文字，页面里的输入内容也就不会丢。
TSharedRef<STextBlock> Label(const FBfMenuText& Caption, int32 Size, FSlateColor Color,
                             const TCHAR* Typeface)
{
    return SNew(STextBlock).Text_Lambda([Caption] { return Caption.Current(); })
        .ColorAndOpacity(Color).Font(BfLanguage::Font(Typeface, Size));
}

// 按钮、快捷键等短标签按整行文字的自然宽度排版，只有长段落才启用自动换行。
// 否则从中文切到英文后，自动宽度槽会沿用短中文的宽度，把英文按钮挤成几行。
TSharedRef<STextBlock> Paragraph(const FBfMenuText& Caption, int32 Size, FSlateColor Color)
{
    TSharedRef<STextBlock> Text = Label(Caption, Size, Color);
    Text->SetAutoWrapText(true);
    return Text;
}

// 标题使用按钮传下来的前景色，亮底按钮配深色字。Handled 表示这次点击已经处理完。
TSharedRef<SButton> Action(const FBfMenuText& Title, TFunction<void()> Callback,
                           const FButtonStyle& Style)
{
    return SNew(SButton).ButtonStyle(&Style).HAlign(HAlign_Center).VAlign(VAlign_Center)
        .ContentPadding(FMargin(14, 9))
        .OnClicked_Lambda([Callback = MoveTemp(Callback)] { Callback(); return FReply::Handled(); })
        [ Label(Title, 11, FSlateColor::UseForeground(), TEXT("Bold")) ];
}

void Row(SVerticalBox& Box, TSharedRef<SWidget> Child, float Bottom)
{
    Box.AddSlot().AutoHeight().Padding(0, 0, 0, Bottom)[Child];
}

// 页面标题直接叠在模糊的战场上，需要阴影。卡片自带深色背景，用短竖线标出分组即可。
TSharedRef<SWidget> PageTitle(const FBfMenuText& Title)
{
    return SNew(STextBlock).Text_Lambda([Title] { return Title.Current(); })
        .Font(BfLanguage::Font(TEXT("Bold"), 24)).ColorAndOpacity(White)
        .ShadowOffset(FVector2D(0, 2)).ShadowColorAndOpacity(FLinearColor(0, 0, 0, .60f))
        .AutoWrapText(true);
}

TSharedRef<SWidget> CardTitle(const FBfMenuText& Title)
{
    return SNew(SHorizontalBox)
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 10, 0)
        [SNew(SBox).WidthOverride(3).HeightOverride(16)[SNew(SImage).Image(Solid()).ColorAndOpacity(Blue)]]
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
        [Label(Title, 15, White, TEXT("Bold"))];
}

void Section(SVerticalBox& Box, const FBfMenuText& Title)
{
    Row(Box, CardTitle(Title), 14);
}

TSharedRef<SWidget> GlassCard(TSharedRef<SWidget> Content)
{
    return SNew(SBorder).BorderImage(BfSlateStyle::Card()).Padding(18, 16)[Content];
}

TSharedRef<SWidget> TwoColumns(TSharedRef<SWidget> Left, TSharedRef<SWidget> Right)
{
    return SNew(SHorizontalBox)
        + SHorizontalBox::Slot().FillWidth(1).Padding(0, 0, 8, 0)[Left]
        + SHorizontalBox::Slot().FillWidth(1).Padding(8, 0, 0, 0)[Right];
}

TSharedRef<SWidget> Pill(TSharedRef<SWidget> Content)
{
    return SNew(SBorder).BorderImage(Capsule()).Padding(FMargin(10, 4))[Content];
}

TSharedRef<SWidget> NamedControl(const FBfMenuText& Name, TSharedRef<SWidget> Control)
{
    return SNew(SVerticalBox)
        + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 4)[Label(Name, 11, Muted)]
        + SVerticalBox::Slot().AutoHeight()[Control];
}

TSharedRef<SWidget> Rule()
{
    return SNew(SBox).HeightOverride(1)[SNew(SImage).Image(Solid()).ColorAndOpacity(Blue.CopyWithNewOpacity(.55f))];
}

TSharedRef<SWidget> Scroll(TSharedRef<SWidget> Content, bool bNested)
{
    // 滚轮只滚当前区域。用 Tab 移到屏幕外的按钮时，也让它自动滚到可见范围内。
    return SNew(SScrollBox)
        .ScrollBarStyle(&FrostScrollBarStyle()).ScrollBarThickness(FVector2f(7, 7))
        .ScrollBarPadding(FMargin(8, 0, 0, 0)).AllowOverscroll(EAllowOverscroll::No)
        .AnimateWheelScrolling(true).ScrollWhenFocusChanges(EScrollWhenFocusChanges::AnimatedScroll)
        .NavigationScrollPadding(8.f).ConsumeMouseWheel(bNested ? EConsumeMouseWheel::WhenScrollingPossible : EConsumeMouseWheel::Always)
        + SScrollBox::Slot()[Content];
}

// 鼠标和功能键显示本地化名称，字母键及数字键保留键帽上的字符。
FBfMenuText KeyName(const FString& Key)
{
    if (Key == TEXT("Space")) return BF_MENU("空格", "Space");
    if (Key == TEXT("LMB")) return BF_MENU("鼠标左键", "LMB");
    if (Key == TEXT("RMB")) return BF_MENU("鼠标右键", "RMB");
    if (Key == TEXT("Wheel")) return BF_MENU("滚轮", "Wheel");
    if (Key == TEXT("Shift")) return BF_MENU("上档键", "Shift");
    if (Key == TEXT("Left Shift")) return BF_MENU("左 Shift", "Left Shift");
    if (Key == TEXT("Ctrl")) return BF_MENU("控制键", "Ctrl");
    if (Key == TEXT("Tab")) return BF_MENU("制表键", "Tab");
    if (Key == TEXT("Esc")) return BF_MENU("退出键", "Esc");
    return FBfMenuText(Key, Key);
}

// 一个按键和它的说明是同一个槽位。英文较长时，SWrapBox 会将整组一起移到下一行。
TSharedRef<SWidget> KeyBindings(std::initializer_list<FBinding> Bindings)
{
    const TSharedRef<SWrapBox> Keys = SNew(SWrapBox).UseAllottedSize(true).InnerSlotPadding(FVector2D(12, 10));
    for (const FBinding& Binding : Bindings)
    {
        Keys->AddSlot()
        [
            SNew(SHorizontalBox)
            + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
            [
                SNew(SBorder).BorderImage(Keycap()).Padding(FMargin(8, 4))
                [ Label(KeyName(Binding.Key), 10, Blue, TEXT("Bold")) ]
            ]
            + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(5, 0, 0, 0)
            [ Label(Binding.Meaning, 11) ]
        ];
    }
    return Keys;
}

// 房间和历史记录共用一行地图与模式。老平台省略模式时按地图默认值显示。
FBfMenuText MapAndMode(const FString& MapName, const FString& MapCrc, const FString& ModeId)
{
    const FBfMapEntry* Map = BfContentCatalog::FindMap(MapName);
    if (!Map) Map = BfContentCatalog::FindMapByCrc(MapCrc);
    const FString& Id = ModeId.IsEmpty() && Map ? Map->DefaultMode : ModeId;
    const auto& Mode = BfContentCatalog::GetMode(Id);
    const bool bKnown = Id.IsEmpty() || Id == Mode.Id;
    return FBfMenuText((Map ? Map->NameZh : MapName) + TEXT("  ·  ") + (bKnown ? Mode.NameZh : Id),
                       (Map ? Map->NameEn : MapName) + TEXT("  ·  ") + (bKnown ? Mode.NameEn : Id));
}

FString WeaponKeys()
{
    const int32 Count = FMath::Min(BfContentCatalog::GetWeaponCount(), 9);
    return Count > 1 ? FString::Printf(TEXT("1–%d"), Count) : FString(TEXT("1"));
}

} // namespace BfMenuWidgets
