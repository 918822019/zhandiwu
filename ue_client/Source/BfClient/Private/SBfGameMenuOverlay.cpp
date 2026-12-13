#include "SBfGameMenuOverlay.h"

#include "BfMenuWidgets.h"
#include "BfContentCatalog.h"
#include "BfFirstPersonPawn.h"
#include "BfLobbyClient.h"
#include "BfRenderDirectorActor.h"
#include "BfUserSettings.h"
#include "GameFramework/PlayerController.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Widgets/Colors/SComplexGradient.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBackgroundBlur.h"
#include "Widgets/Layout/SDPIScaler.h"
#include "Widgets/Layout/SWidgetSwitcher.h"
#include "Widgets/SOverlay.h"

using namespace BfSlateStyle;

using namespace BfMenuWidgets;

// Slate 在 SNew 或 SAssignNew 创建控件时调用 Construct。OwnerPawn 由视口的拥有者传入，菜单保存该引用、创建 HTTP 大厅客户端，然后一次性搭建四页控件。
void SBfGameMenuOverlay::Construct(const FArguments& Args)
{
    Pawn = Args._OwnerPawn;
    Lobby = MakeShared<FBfLobbyClient>();
    QueueMapId = BfContentCatalog::GetDefaultMapId();
    QueueModeId = BfContentCatalog::GetMode(BfContentCatalog::MapOrDefault(QueueMapId).DefaultMode).Id;
    // 透明的顶层只让子控件接收点击。关闭菜单时，点击和移动仍交给游戏视口。
    SetVisibility(EVisibility::SelfHitTestInvisible);

    // 下标同时对应 EPage 和下面的 SWidgetSwitcher，新增一页时请保持三处顺序一致。
    const FBfMenuText Titles[] = {
        BF_MENU("当前对局", "MATCH"), BF_MENU("大厅与配装", "LOBBY & ARMORY"),
        BF_MENU("生涯战绩", "CAREER"), BF_MENU("系统设置", "SETTINGS")
    };
    const TSharedRef<SVerticalBox> Tabs = SNew(SVerticalBox);
    for (int32 Index = 0; Index < UE_ARRAY_COUNT(Titles); ++Index)
    {
        const EPage Target = static_cast<EPage>(Index);
        TSharedPtr<SButton> Button;
        Row(*Tabs, SAssignNew(Button, SButton).ButtonStyle(&NavButton(Page == Target))
            .HAlign(HAlign_Fill).ContentPadding(0)
            .OnClicked_Lambda([this, Target] { SelectPage(Target); return FReply::Handled(); })
            [
                SNew(SHorizontalBox)
                + SHorizontalBox::Slot().AutoWidth()
                [
                    SNew(SBox).WidthOverride(3)[SNew(SImage).Image(Solid()).ColorAndOpacity_Lambda([this, Target] {
                        return Page == Target ? Blue : FLinearColor::Transparent;
                    })]
                ]
                + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(12, 0, 11, 0)
                [
                    SNew(STextBlock).Font(BfLanguage::Font(TEXT("Condensed"), 10))
                    .Text(FText::FromString(FString::Printf(TEXT("%02d"), Index + 1)))
                    .ColorAndOpacity_Lambda([this, Target] { return Page == Target ? Blue : Muted; })
                ]
                + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center).Padding(0, 13, 5, 13)
                [Label(Titles[Index], 12, White, TEXT("Bold"))]
            ], 6);
        // 给自动化测试一个不随语言变化的标记，方便从实际视口找到这四个按钮。
        Button->SetTag(TEXT("BfMenu.Nav"));
        NavButtons.Add(Button);
    }

    const TSharedRef<SVerticalBox> RailContent = SNew(SVerticalBox);
    RailContent->AddSlot().AutoHeight().HAlign(HAlign_Left).Padding(0, 0, 0, 16)[LanguagePicker()];
    // 切换地图后用同一套控件读新标题，避免重建菜单时丢失账号和排队状态。
    Row(*RailContent, SNew(STextBlock).Font(BfLanguage::Font(TEXT("Condensed"), 22)).ColorAndOpacity(White)
        .AutoWrapText(true).Text_Lambda([this] { return FText::FromString(CurrentMenuMap(Director()).Name()); }), 4);
    Row(*RailContent, SNew(STextBlock).Font(BfLanguage::Font(TEXT("Medium"), 11)).ColorAndOpacity(Blue)
        .Text_Lambda([this] {
            return FText::FromString(CurrentMenuMode(Director()).Name());
        }), 16);
    Row(*RailContent, Rule(), 16);
    RailContent->AddSlot().FillHeight(1).Padding(0, 0, 0, 8)[Scroll(Tabs)];
    RailContent->AddSlot().AutoHeight().HAlign(HAlign_Left).Padding(0, 0, 0, 10)
    [
        Pill(SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 10))
            .ColorAndOpacity_Lambda([this] { return Lobby->GetState().bLoggedIn ? Green : Muted; })
            .Text_Lambda([this] {
                return Lobby->GetState().bLoggedIn ? BF_MENU("平台已登录", "SIGNED IN").Current()
                    : BF_MENU("平台未登录", "SIGNED OUT").Current();
            }))
    ];
    Row(*RailContent, Action(BF_MENU("返回战场  [退出键]", "RETURN  [ESC]"), [this] {
        if (Pawn.IsValid()) Pawn->SetMenuOpen(false);
    }, PrimaryButton()));
    Row(*RailContent, Action(BF_MENU("退出游戏", "QUIT GAME"), [this] {
        if (Pawn.IsValid())
            UKismetSystemLibrary::QuitGame(Pawn.Get(), Cast<APlayerController>(Pawn->GetController()), EQuitPreference::Quit, false);
    }, DangerButton()), 0);

    // 每页有自己的滚动位置，切页只改变显示的下标。下面的连接状态栏始终留在滚动区域之外。
    const TSharedRef<SVerticalBox> Stage = SNew(SVerticalBox);
    Stage->AddSlot().FillHeight(1)
    [
        SNew(SWidgetSwitcher).WidgetIndex_Lambda([this] { return static_cast<int32>(Page); })
        + SWidgetSwitcher::Slot()[Scroll(BuildPlay())]
        + SWidgetSwitcher::Slot()[Scroll(BuildLobby())]
        + SWidgetSwitcher::Slot()[Scroll(BuildCareer())]
        + SWidgetSwitcher::Slot()[Scroll(BuildSettings())]
    ];
    Stage->AddSlot().AutoHeight().Padding(0, 12, 0, 0)
    [
        SNew(SBorder).BorderImage(Capsule()).Padding(14, 10)
        [
            SNew(SHorizontalBox)
            + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 9, 0)
            [
                SNew(SBox).WidthOverride(4).HeightOverride(15)[SNew(SImage).Image(Solid())
                .ColorAndOpacity_Lambda([this] {
                    const bool bPlatformError = (Page == EPage::Lobby || Page == EPage::Career)
                        && !Lobby->GetState().DisplayError().IsEmpty();
                    return bPlatformError || (Feedback.IsSet() && bFeedbackWarning) ? Amber : Blue;
                })]
            ]
            + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
            [
                SNew(STextBlock).Font(BfLanguage::Font(TEXT("Regular"), 11))
                .ColorAndOpacity(White).Text(this, &SBfGameMenuOverlay::Footer).AutoWrapText(true)
            ]
        ]
    ];

    // SOverlay 按从后往前的顺序叠放控件。最先模糊场景，再加暗角，最后画清晰的文字。
    const TArray<FLinearColor> Vignette = {
        FLinearColor(.006f, .016f, .03f, .48f), FLinearColor::Transparent, FLinearColor(.006f, .016f, .03f, .48f)
    };
    ChildSlot
    [
        SNew(SOverlay).Visibility(EVisibility::SelfHitTestInvisible)
        + SOverlay::Slot()
        [
            SNew(SOverlay).Visibility(this, &SBfGameMenuOverlay::MenuVisibility)
            + SOverlay::Slot()[SNew(SBackgroundBlur).BlurStrength(7.f).Padding(0)]
            + SOverlay::Slot()[SNew(SImage).Image(Scrim())]
            + SOverlay::Slot()[SNew(SComplexGradient).Orientation(Orient_Horizontal).GradientColors(Vignette)]
            + SOverlay::Slot()[SNew(SComplexGradient).Orientation(Orient_Vertical).GradientColors(Vignette)]
            + SOverlay::Slot()
            [
                // 720p 视口经引擎的 DPI 换算后约有 1920 × 1080 个布局单位。
                // 只缩放菜单内容，给双栏留足宽度。背景模糊始终铺满屏幕。
                SNew(SDPIScaler).DPIScale_Lambda([this] {
                    const FVector2D Size = GetCachedGeometry().GetLocalSize();
                    return FMath::Clamp(float(FMath::Min(Size.X / 1300., Size.Y / 765.)), .75f, 1.42f);
                })
                [
                    SNew(SHorizontalBox)
                    + SHorizontalBox::Slot().AutoWidth()
                    [SNew(SBox).WidthOverride(254)[SNew(SBorder).BorderImage(Rail()).Padding(18, 20)[RailContent]]]
                    + SHorizontalBox::Slot().FillWidth(1).Padding(24, 20)
                    [
                        SNew(SHorizontalBox)
                        + SHorizontalBox::Slot().FillWidth(1).MaxWidth(1100)[Stage]
                    ]
                ]
            ]
        ]
        + SOverlay::Slot().VAlign(VAlign_Bottom).HAlign(HAlign_Center).Padding(0, 0, 0, 20)
        [
            SNew(SBackgroundBlur).Visibility(this, &SBfGameMenuOverlay::MatchBarVisibility)
            .BlurStrength(10.f).CornerRadius(FVector4(18, 18, 18, 18)).Padding(0)
            [
                SNew(SBorder).BorderImage(Capsule()).Padding(10, 6)
                [
                    SNew(SHorizontalBox)
                    // 联机结算默认回大厅。只有玩家明确选择本地试玩才重建本地对局。
                    + SHorizontalBox::Slot().AutoWidth()
                    [
                        SNew(SBox).Visibility_Lambda([this] {
                            return Director() && Director()->IsLocalSession() ? EVisibility::Visible : EVisibility::Collapsed;
                        })
                        [Action(BF_MENU("再来一局", "PLAY AGAIN"), [this] { RestartLocal(); }, PrimaryButton())]
                    ]
                    + SHorizontalBox::Slot().AutoWidth().Padding(8, 0)
                    [Action(BF_MENU("返回大厅重新匹配", "RETURN TO LOBBY"), [this] {
                        if (!Pawn.IsValid()) return;
                        if (Director() && !Director()->IsLocalSession() && Lobby->GetState().Ticket.HoldsRoom())
                            Lobby->LeaveMatch();
                        SelectPage(EPage::Lobby);
                        Pawn->SetMenuOpen(true);
                    }, PrimaryButton())]
                    + SHorizontalBox::Slot().AutoWidth()
                    [
                        SNew(SBox).Padding(0, 0, 8, 0).Visibility_Lambda([this] {
                            return Director() && !Director()->IsLocalSession() ? EVisibility::Visible : EVisibility::Collapsed;
                        })
                        [Action(BF_MENU("开始本地试玩", "PLAY LOCAL"), [this] { RestartLocal(); })]
                    ]
                    + SHorizontalBox::Slot().AutoWidth()
                    [Action(BF_MENU("打开菜单", "OPEN MENU"), [this] { if (Pawn.IsValid()) Pawn->SetMenuOpen(true); })]
                ]
            ]
        ]
    ];
}

void SBfGameMenuOverlay::SelectPage(EPage Target)
{
    Page = Target;
    Feedback.Reset();
    // 只在切页时发起请求，后续每帧只检查版本号。登录后的刷新由大厅客户端单独触发。
    if ((Page == EPage::Lobby || Page == EPage::Career) && Pawn.IsValid())
    {
        Lobby->SetServerUrl(Pawn->GetUserSettings().ServerUrl);
        Lobby->RefreshLists();
    }
    for (int32 Index = 0; Index < NavButtons.Num(); ++Index)
        NavButtons[Index]->SetButtonStyle(&NavButton(static_cast<EPage>(Index) == Target));
}

void SBfGameMenuOverlay::SetFeedback(const FBfMenuText& Message, bool bWarning)
{
    Feedback = Message;
    bFeedbackWarning = bWarning;
}

// 通过菜单持有的弱引用查找当前玩家的导演；角色销毁以后返回空，按钮处理程序据此跳过操作。
ABfRenderDirectorActor* SBfGameMenuOverlay::Director() const
{
    return Pawn.IsValid() ? Pawn->GetDirector() : nullptr;
}

// 每次 Slate 查询时从角色读取菜单开关；关闭时 Collapsed 同时取消显示与布局占位。
EVisibility SBfGameMenuOverlay::MenuVisibility() const
{
    return Pawn.IsValid() && Pawn->IsMenuOpen() ? EVisibility::Visible : EVisibility::Collapsed;
}

// 只有导演提供了有效 HUD 状态、对局已经结束而且主菜单关闭时，才显示重新开始和打开菜单的按钮。
EVisibility SBfGameMenuOverlay::MatchBarVisibility() const
{
    const auto* D = Director();
    return D && !Pawn->IsMenuOpen() && D->GetFrame().has_hud && D->GetFrame().hud.match_over
        ? EVisibility::Visible : EVisibility::Collapsed;
}

// 底部同时显示连接状态和最近一次菜单操作反馈。大厅与生涯页另附平台状态和错误，从而区分进入游戏失败与登录或查票失败。
FText SBfGameMenuOverlay::Footer() const
{
    FString Result = Director() ? Director()->GetConnectionLabel() : BfLanguage::Text(TEXT("正在等待模拟核心"), TEXT("Waiting for simulation"));
    if (Page == EPage::Lobby || Page == EPage::Career)
    {
        const FBfLobbyState& State = Lobby->GetState();
        Result += State.bLoggedIn
            ? FString::Printf(TEXT("    |    %s %lld"), BfLanguage::Text(TEXT("账号"), TEXT("Account")), static_cast<long long>(State.UserId))
            : BfLanguage::Text(TEXT("    |    未登录"), TEXT("    |    Signed out"));
        const FString Status = State.DisplayStatus();
        const FString Error = State.DisplayError();
        if (!Status.IsEmpty()) Result += TEXT("    |    ") + Status;
        if (!Error.IsEmpty()) Result += TEXT("    |    ") + Error;
    }
    if (Feedback.IsSet()) Result += TEXT("    |    ") + Feedback->Current().ToString();
    return FText::FromString(Result);
}

// 输入只更新内存。发起登录或直连时单独保存连接信息，密码不经过这里。
TSharedRef<SWidget> SBfGameMenuOverlay::SettingField(const FBfMenuText& Name, FString FBfUserSettings::* Member)
{
    return NamedControl(Name, SNew(SEditableTextBox).Style(&DarkInputStyle()).Font(BfLanguage::Font(TEXT("Regular"), 12))
        .Text_Lambda([this, Member] {
            return Pawn.IsValid() ? FText::FromString(Pawn->GetUserSettings().*Member) : FText::GetEmpty();
        })
        .OnTextChanged_Lambda([this, Member](const FText& Value) {
            if (Pawn.IsValid()) Pawn->GetUserSettings().*Member = Value.ToString();
        }));
}
