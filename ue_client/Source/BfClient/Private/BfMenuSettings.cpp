#include "SBfGameMenuOverlay.h"

// 设置：语言、输入、音量和战斗界面。玩家拖动滑条时就能预览结果。
#include "BfMenuWidgets.h"
#include "BfCrosshair.h"
#include "BfFirstPersonPawn.h"
#include "BfRenderDirectorActor.h"
#include "BfUserSettings.h"
#include "Engine/World.h"
#include "Layout/Geometry.h"
#include "Rendering/DrawElements.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SSlider.h"
#include "Widgets/SLeafWidget.h"

using namespace BfMenuWidgets;
using namespace BfSlateStyle;

namespace
{
// 只画矩形的预览控件。它借用玩家的弱引用，退出关卡时不会把角色留在内存里。
class SBfCrosshairPreview final : public SLeafWidget
{
public:
    SLATE_BEGIN_ARGS(SBfCrosshairPreview) {}
        SLATE_ARGUMENT(TWeakObjectPtr<ABfFirstPersonPawn>, Pawn)
    SLATE_END_ARGS()

    void Construct(const FArguments& Args)
    {
        Pawn = Args._Pawn;
        ForceVolatile(true); // 设置页可见时读取最新值，拖动和恢复默认都不用重建控件。
    }

    FVector2D ComputeDesiredSize(float) const override { return FVector2D(74, 54); }

    int32 OnPaint(const FPaintArgs&, const FGeometry& Geometry, const FSlateRect&,
                  FSlateWindowElementList& Elements, int32 Layer, const FWidgetStyle&, bool) const override
    {
        const FVector2f Size = Geometry.GetLocalSize();
        const FVector2f Center = Size * .5f;
        const auto Box = [&](FVector2f At, FVector2f Extent, FLinearColor Tint) {
            const auto Area = Geometry.ToPaintGeometry(Extent, FSlateLayoutTransform(At));
            FSlateDrawElement::MakeBox(Elements, Layer, Area, Solid(), ESlateDrawEffect::None, Tint);
        };
        // 一半模拟阴影，一半模拟日光。准星放大两倍，便于观察最细的线条。
        Box({0, 0}, {Center.X, Size.Y}, FLinearColor(.01f, .03f, .06f));
        Box({Center.X, 0}, {Center.X, Size.Y}, FLinearColor(.55f, .67f, .75f));
        const ABfFirstPersonPawn* Owner = Pawn.Get();
        const FBfCrosshair Sight(Owner ? &Owner->GetUserSettings() : nullptr);
        const float Offset = 2.f * Sight.Gap + Sight.Arm;
        // 同一组矩形画两次。先画稍大的底色，再叠上选中的颜色，就得到一圈深色轮廓。
        for (float Border : {2.f, 0.f})
        {
            ++Layer;
            const FLinearColor Tint = Border > 0.f ? FLinearColor(.005f, .009f, .011f, .88f) : Sight.Color;
            const float HalfWidth = Sight.Width + Border;
            const float HalfLength = Sight.Arm + Border;
            for (float Position : {-Offset, Offset})
            {
                Box(Center + FVector2f(Position - HalfLength, -HalfWidth), {2.f * HalfLength, 2.f * HalfWidth}, Tint);
                Box(Center + FVector2f(-HalfWidth, Position - HalfLength), {2.f * HalfWidth, 2.f * HalfLength}, Tint);
            }
            if (Sight.DotSize > 0.f)
            {
                const float Radius = Sight.DotSize + Border;
                Box(Center - FVector2f(Radius, Radius), {2.f * Radius, 2.f * Radius}, Tint);
            }
        }
        return Layer;
    }

private:
    TWeakObjectPtr<ABfFirstPersonPawn> Pawn;
};
}

// 同一个语言切换器可放在侧栏和设置页。编辑器把 F8 留给 PIE 的控制权切换，因此只在独立游戏里提示它。
TSharedRef<SWidget> SBfGameMenuOverlay::LanguagePicker()
{
    const TSharedRef<SHorizontalBox> Options = SNew(SHorizontalBox);
    if (Pawn.IsValid() && Pawn->GetWorld() && Pawn->GetWorld()->WorldType != EWorldType::PIE)
    {
        Options->AddSlot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 7, 0)
        [SNew(SBorder).BorderImage(Keycap()).Padding(FMargin(4, 1))[Label(BF_MENU("F8", "F8"), 9, Muted, TEXT("Bold"))]];
    }
    for (const bool bChinese : {true, false})
    {
        // 两个按钮始终用各自的语言命名。切到不熟悉的语言后也能找到切回去的入口。
        Options->AddSlot().AutoWidth().Padding(bChinese ? 0 : 4, 0, 0, 0)
        [
            SNew(SButton).ButtonStyle(&NavButton(false)).ContentPadding(FMargin(7, 4))
            .OnClicked_Lambda([this, bChinese] {
                if (Pawn.IsValid() && !Pawn->SetChinese(bChinese))
                    SetFeedback(BF_MENU("已切换语言，但无法保存偏好。", "Language changed, but the preference could not be saved."), true);
                else
                    Feedback.Reset();
                return FReply::Handled();
            })
            [
                SNew(SVerticalBox)
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 3)
                [
                    SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 10))
                    .Text(FText::FromString(bChinese ? TEXT("简体中文") : TEXT("English")))
                    .ColorAndOpacity_Lambda([bChinese] { return bChinese == BfLanguage::IsChinese() ? Blue : White; })
                ]
                + SVerticalBox::Slot().AutoHeight()
                [
                    SNew(SBox).HeightOverride(2)[SNew(SImage).Image(Solid()).ColorAndOpacity_Lambda([bChinese] {
                        return bChinese == BfLanguage::IsChinese() ? Blue : FLinearColor::Transparent;
                    })]
                ]
            ]
        ];
    }
    return Pill(Options);
}

// Member 指向设置中的一个字段。传入不同的字段，同一段代码就能分别读写灵敏度、音量或视野。
TSharedRef<SWidget> SBfGameMenuOverlay::SettingSlider(const FBfMenuText& Name, float FBfUserSettings::* Member,
                                                     float Min, float Max)
{
    return SNew(SVerticalBox)
        + SVerticalBox::Slot().AutoHeight()
        [
            SNew(SHorizontalBox)
            + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)[Label(Name)]
            + SHorizontalBox::Slot().AutoWidth()
            [
                Pill(SNew(STextBlock).Justification(ETextJustify::Right).ColorAndOpacity(Blue)
                    .Font(BfLanguage::Font(TEXT("Bold"), 11)).Text_Lambda([this, Member] {
                        if (!Pawn.IsValid()) return FText::GetEmpty();
                        const float Value = Pawn->GetUserSettings().*Member;
                        if (Member == &FBfUserSettings::BaseFov)
                            return FText::FromString(FString::Printf(TEXT("%.1f°"), Value));
                        if (Member == &FBfUserSettings::MouseSensitivity)
                            return FText::FromString(FString::Printf(TEXT("%.3f"), Value));
                        if (Member == &FBfUserSettings::CrosshairThickness)
                            return FText::FromString(FString::Printf(TEXT("%.2f×"), Value));
                        // 只把显示值转为百分比。例如 HUD 缩放 1.25 显示为 125%，保存时仍用 1.25。
                        return FText::FromString(FString::Printf(TEXT("%.0f%%"), Value * 100.f));
                    }))
            ]
        ]
        + SVerticalBox::Slot().AutoHeight().Padding(0, 3, 0, 0)
        [
            SNew(SSlider).Style(&FrostSliderStyle()).MinValue(Min).MaxValue(Max).StepSize((Max - Min) / 100.f)
            .Value_Lambda([this, Member, Min] { return Pawn.IsValid() ? Pawn->GetUserSettings().*Member : Min; })
            .OnValueChanged_Lambda([this, Member](float Value) {
                if (!Pawn.IsValid()) return;
                Pawn->GetUserSettings().*Member = Value;
                // 预览控件与 HUD 都直接读取准星粗细，拖动时不必反复查询引擎的显示设置。
                if (Member != &FBfUserSettings::CrosshairThickness) Pawn->ApplyUserSettings();
            })
        ];
}

// 复选框也从设置读取当前状态，因此点“恢复默认”后，不用逐个手动重画它们。
TSharedRef<SWidget> SBfGameMenuOverlay::SettingToggle(const FBfMenuText& Name, bool FBfUserSettings::* Member)
{
    return SNew(SCheckBox).Style(&FrostCheckBoxStyle())
        .IsChecked_Lambda([this, Member] {
            return Pawn.IsValid() && Pawn->GetUserSettings().*Member
                ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
        })
        .OnCheckStateChanged_Lambda([this, Member](ECheckBoxState Value) {
            if (!Pawn.IsValid()) return;
            Pawn->GetUserSettings().*Member = Value == ECheckBoxState::Checked;
            Pawn->ApplyUserSettings();
        })
        [Label(Name, 11)];
}

TSharedRef<SWidget> SBfGameMenuOverlay::BuildSettings()
{
    // 一行只能选一个值。按钮只记住要改的字段和数值，边框实时读取设置，重置后也会跟着更新。
    const auto Option = [this](SHorizontalBox& Group, int32 FBfUserSettings::* Member,
                              int32 Value, const FBfMenuText& Title, FLinearColor Tint = White)
    {
        Group.AddSlot().FillWidth(1).Padding(2, 0)
        [
            SNew(SBorder).Padding(2).BorderImage_Lambda([this, Member, Value] {
                return Pawn.IsValid() && Pawn->GetUserSettings().*Member == Value ? Equipped() : BfSlateStyle::Card();
            })
            [
                SNew(SButton).ButtonStyle(&CardButton()).ContentPadding(FMargin(3, 6)).HAlign(HAlign_Center)
                .OnClicked_Lambda([this, Member, Value] {
                    if (Pawn.IsValid())
                    {
                        Pawn->GetUserSettings().*Member = Value;
                        if (Member == &FBfUserSettings::WindowMode || Member == &FBfUserSettings::FrameRateLimit)
                            Pawn->ApplyUserSettings();
                    }
                    return FReply::Handled();
                })
                [Label(Title, 10, Tint, TEXT("Bold"))]
            ]
        ];
    };
    const auto Reticles = SNew(SHorizontalBox);
    Option(*Reticles, &FBfUserSettings::CrosshairStyle, 0, BF_MENU("经典", "Classic"));
    Option(*Reticles, &FBfUserSettings::CrosshairStyle, 1, BF_MENU("紧凑", "Compact"));
    Option(*Reticles, &FBfUserSettings::CrosshairStyle, 2, BF_MENU("十字点", "Dot"));

    // 颜色按钮既给出名称，也直接用该颜色显示文字。增加颜色时，编译器会提醒我们补齐标签。
    const FBfMenuText ColorNames[] = {
        BF_MENU("白", "White"), BF_MENU("冰蓝", "Ice blue"), BF_MENU("荧光绿", "Lime"),
        BF_MENU("琥珀", "Amber"), BF_MENU("红", "Red")
    };
    static_assert(UE_ARRAY_COUNT(ColorNames) == UE_ARRAY_COUNT(FBfUserSettings::CrosshairColors));
    const auto Colors = SNew(SHorizontalBox);
    for (int32 I = 0; I < UE_ARRAY_COUNT(ColorNames); ++I)
        Option(*Colors, &FBfUserSettings::CrosshairColorIndex, I, ColorNames[I], FBfUserSettings::CrosshairColors[I]);

    const TSharedRef<SVerticalBox> Aim = SNew(SVerticalBox);
    Section(*Aim, BF_MENU("瞄准与视野", "Aim & camera"));
    Row(*Aim, SettingSlider(BF_MENU("鼠标灵敏度", "Mouse sensitivity"), &FBfUserSettings::MouseSensitivity,
        FBfUserSettings::MinMouseSensitivity, FBfUserSettings::MaxMouseSensitivity));
    Row(*Aim, SettingSlider(BF_MENU("开镜灵敏度倍率", "ADS sensitivity"), &FBfUserSettings::AdsSensitivityScale, 0, 1));
    Row(*Aim, SettingSlider(BF_MENU("狙击镜灵敏度倍率", "Sniper ADS sensitivity"), &FBfUserSettings::SniperAdsSensitivityScale, 0, 1));
    Row(*Aim, SettingSlider(BF_MENU("基础视野角度", "Base FOV"), &FBfUserSettings::BaseFov, 65, 115));
    Row(*Aim, SettingToggle(BF_MENU("反转鼠标纵轴", "Invert mouse Y"), &FBfUserSettings::bInvertMouseY));
    Row(*Aim, SettingToggle(BF_MENU("单击切换开镜（关闭时按住）", "Toggle aim (off to hold)"), &FBfUserSettings::bToggleAds));
    Row(*Aim, SettingToggle(BF_MENU("单击切换蹲伏（关闭时按住）", "Toggle crouch (off to hold)"), &FBfUserSettings::bToggleCrouch), 0);

    const TSharedRef<SVerticalBox> Audio = SNew(SVerticalBox);
    Section(*Audio, BF_MENU("音频与战斗界面", "Audio & HUD"));
    Row(*Audio, SettingSlider(BF_MENU("主音量", "Master volume"), &FBfUserSettings::MasterVolume, 0, 1));
    Row(*Audio, SettingSlider(BF_MENU("音效音量", "Sound effects"), &FBfUserSettings::SfxVolume, 0, 1));
    Row(*Audio, SettingSlider(BF_MENU("环境音量", "Ambience"), &FBfUserSettings::AmbienceVolume, 0, 1));
    Row(*Audio, SettingSlider(BF_MENU("界面缩放", "HUD scale"), &FBfUserSettings::HudScale, .75f, 1.35f));
    Row(*Audio, SettingToggle(BF_MENU("小地图随玩家旋转", "Rotate minimap with player"), &FBfUserSettings::bMinimapRotateWithPlayer));
    Row(*Audio, SettingToggle(BF_MENU("显示场景目标标记", "Show 3D world markers"), &FBfUserSettings::bShowWorldMarkers));
    Row(*Audio, SettingToggle(BF_MENU("网络遥测 (F9)", "Network telemetry (F9)"), &FBfUserSettings::bShowTelemetry), 0);

    const auto Display = SNew(SVerticalBox);
    Section(*Display, BF_MENU("显示", "Display"));
    const auto Rates = SNew(SHorizontalBox);
    for (const int32 Limit : FBfUserSettings::FrameRates)
    {
        const FString Number = FString::FromInt(Limit);
        Option(*Rates, &FBfUserSettings::FrameRateLimit, Limit,
               Limit ? FBfMenuText(Number, Number) : BF_MENU("不限", "Unlimited"));
    }
    const auto Modes = SNew(SHorizontalBox);
    Option(*Modes, &FBfUserSettings::WindowMode, 0, BF_MENU("无边框", "Borderless"));
    Option(*Modes, &FBfUserSettings::WindowMode, 1, BF_MENU("窗口", "Windowed"));
    Option(*Modes, &FBfUserSettings::WindowMode, 2, BF_MENU("全屏", "Fullscreen"));
    Row(*Display, TwoColumns(NamedControl(BF_MENU("帧率上限（帧/秒）", "Frame limit (FPS)"), Rates),
                             NamedControl(BF_MENU("窗口模式（独立游戏）", "Window mode (standalone)"), Modes)));

    const TSharedRef<SVerticalBox> Bindings = SNew(SVerticalBox);
    Section(*Bindings, BF_MENU("键位速查", "Key bindings"));
    Row(*Bindings, KeyBindings({
        {TEXT("WASD"), BF_MENU("移动", "Move")}, {TEXT("Shift"), BF_MENU("冲刺", "Sprint")},
        {TEXT("Ctrl"), BF_MENU("蹲下", "Crouch")}, {TEXT("C"), BF_MENU("滑铲", "Slide")},
        {TEXT("Space"), BF_MENU("跳跃", "Jump")}, {TEXT("LMB"), BF_MENU("开火", "Fire")},
        // 这里和当前对局页共用同一份按键范围。
        {TEXT("RMB"), BF_MENU("瞄准", "Aim")}, {WeaponKeys(), BF_MENU("切换武器", "Weapons")},
        {TEXT("Wheel"), BF_MENU("循环切换武器", "Cycle weapons")},
        {TEXT("G"), BF_MENU("使用战术道具", "Use gadget")}, {TEXT("Left Shift"), BF_MENU("狙击开镜时屏息", "Hold breath in scope")},
        {TEXT("R"), BF_MENU("换弹", "Reload")}, {TEXT("Q"), BF_MENU("切换队员", "Squad swap")},
        {TEXT("Tab"), BF_MENU("按住查看计分板", "Scoreboard (hold)")}, {TEXT("V"), BF_MENU("按住开启通讯轮盘", "Comms (hold)")},
        {TEXT("N"), BF_MENU("缩放小地图", "Map zoom")}, {TEXT("M"), BF_MENU("战术地图", "Map")},
        {TEXT("F5"), BF_MENU("重载核心", "Reload core")}, {TEXT("F9"), BF_MENU("网络遥测", "Telemetry")},
        {TEXT("Esc"), BF_MENU("对局菜单", "Menu")}
    }), 0);

    const TSharedRef<SVerticalBox> Box = SNew(SVerticalBox);
    Row(*Box, SNew(SHorizontalBox)
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
        [PageTitle(BF_MENU("系统设置", "Settings"))]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 10, 0)
        [Label(BF_MENU("界面语言 · 自动保存", "Language · Auto-save"), 11, White)]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)[LanguagePicker()], 16);
    Row(*Box, TwoColumns(GlassCard(Aim), GlassCard(Audio)), 12);
    // 把预览、样式、颜色与粗细并排放置，方便一边拖动滑块一边比较明暗背景。
    Row(*Box, SNew(SBorder).BorderImage(BfSlateStyle::Card()).Padding(16, 8)
        [
            SNew(SHorizontalBox)
            + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 14, 0)
            [SNew(SBfCrosshairPreview).Pawn(Pawn)]
            + SHorizontalBox::Slot().FillWidth(3.2f).Padding(0, 0, 14, 0)
            [NamedControl(BF_MENU("准星样式", "Crosshair style"), Reticles)]
            + SHorizontalBox::Slot().FillWidth(4.4f).Padding(0, 0, 14, 0)
            [NamedControl(BF_MENU("准星颜色", "Crosshair color"), Colors)]
            + SHorizontalBox::Slot().FillWidth(2.4f).VAlign(VAlign_Center)
            [SettingSlider(BF_MENU("粗细", "Thickness"), &FBfUserSettings::CrosshairThickness,
                FBfUserSettings::MinCrosshairThickness, FBfUserSettings::MaxCrosshairThickness)]
        ], 12);
    const auto Reset = Action(BF_MENU("恢复默认", "RESET DEFAULTS"), [this] {
        if (!Pawn.IsValid()) return;
        Pawn->GetUserSettings().ResetPreferences();
        Pawn->GetUserSettings().bChinese = BfLanguage::IsChinese();
        Pawn->ApplyUserSettings();
        SetFeedback(BF_MENU("已恢复默认设置。点击“应用并保存”即可保留。", "Defaults restored. Apply & Save to keep them."));
    });
    // 测试按这个标记找到真实按钮，在中英文菜单里都能验证重置行为。
    Reset->SetTag(TEXT("BfMenu.ResetDefaults"));
    // 语言由 Pawn 单独自动保存。其他设置先在本局生效，点击保存后才写进磁盘上的 ini 文件。
    // 将两个按钮放到垂直同步右侧，让 720p 窗口也能直接看到保存入口。
    Display->AddSlot().AutoHeight()
    [
        SNew(SHorizontalBox)
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
        [SettingToggle(BF_MENU("垂直同步", "Vertical sync"), &FBfUserSettings::bVSync)]
        + SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 8, 0)
        [
            Action(BF_MENU("应用并保存", "APPLY & SAVE"), [this] {
                if (!Pawn.IsValid()) return;
                Pawn->ApplyUserSettings();
                const bool bSaved = FBfUserSettings::Save(Pawn->GetUserSettings());
                SetFeedback(bSaved ? BF_MENU("设置已保存", "Settings saved") : BF_MENU("无法写入 BfUserSettings.ini", "Could not write BfUserSettings.ini"), !bSaved);
            }, PrimaryButton())
        ]
        + SHorizontalBox::Slot().AutoWidth()[Reset]
    ];
    Row(*Box, GlassCard(Display), 12);
    Row(*Box, GlassCard(Bindings), 12);

    // 重载会影响当前对局，把它单独放在高级选项中。开启遥测的玩家还能看到上次重载耗时。
    const TSharedRef<SVerticalBox> Advanced = SNew(SVerticalBox);
    Section(*Advanced, BF_MENU("高级选项", "Advanced"));
    Row(*Advanced, SNew(SHorizontalBox)
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center).Padding(0, 0, 12, 0)
        [Paragraph(BF_MENU("重载模拟核心会重新开始本地对局。", "Reloading the simulation core restarts the local round."), 11, Muted)]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
        [Action(BF_MENU("重载核心  [F5]", "RELOAD CORE  [F5]"), [this] {
            const bool bReloaded = Director() && Director()->ReloadCore();
            SetFeedback(bReloaded ? BF_MENU("已重载模拟核心", "Core reloaded")
                                  : BF_MENU("模拟核心重载失败", "Core reload failed"), !bReloaded);
        })], 0);
    Advanced->AddSlot().AutoHeight().Padding(0, 6, 0, 0)
    [
        SNew(STextBlock).Font(BfLanguage::Font(TEXT("Regular"), 10)).ColorAndOpacity(Muted)
        .Visibility_Lambda([this] {
            return Pawn.IsValid() && Pawn->GetUserSettings().bShowTelemetry ? EVisibility::Visible : EVisibility::Collapsed;
        })
        .Text_Lambda([this] {
            const auto* D = Director();
            if (!D) return FText::GetEmpty();
            const auto Generation = static_cast<unsigned long long>(D->GetCoreGeneration());
            return FText::FromString(BfLanguage::IsChinese()
                ? FString::Printf(TEXT("核心版本 %llu  ·  上次重载 %.2f 毫秒"), Generation, D->GetLastReloadMs())
                : FString::Printf(TEXT("Generation %llu  ·  Last reload %.2f ms"), Generation, D->GetLastReloadMs()));
        })
    ];
    Row(*Box, GlassCard(Advanced), 0);
    return Box;
}
