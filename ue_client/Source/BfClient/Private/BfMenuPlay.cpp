#include "SBfGameMenuOverlay.h"

// 当前对局：看票数与据点、重新开局、直连服务器、查看按键。
#include "BfMenuWidgets.h"
#include "BfContentCatalog.h"
#include "Algo/AllOf.h"
#include "BfFirstPersonPawn.h"
#include "BfRenderDirectorActor.h"
#include "BfUserSettings.h"
#include "Widgets/Layout/SUniformGridPanel.h"
#include "Widgets/Layout/SWrapBox.h"
#include "Widgets/Notifications/SProgressBar.h"

using namespace BfMenuWidgets;
using namespace BfSlateStyle;

namespace BfMenuWidgets
{
// 刚创建控件时导演可能还没开始首局，先用目录里的默认地图。
const FBfMapEntry& CurrentMenuMap(const ABfRenderDirectorActor* Director)
{
    return BfContentCatalog::MapOrDefault(Director ? Director->GetCurrentMapId() : BfContentCatalog::GetDefaultMapId());
}

// 当前对局的票数上限随已进入的模式变化，和大厅里下一局的暂选模式互不影响。
const FBfModeEntry& CurrentMenuMode(const ABfRenderDirectorActor* Director)
{
    return BfContentCatalog::GetMode(Director && !Director->GetCurrentModeId().IsEmpty()
        ? Director->GetCurrentModeId() : CurrentMenuMap(Director).DefaultMode);
}
}

// 请求场景导演启动新本地局；成功才关闭菜单返回游戏。如果创建新局失败，保留打开的菜单以便继续操作。
void SBfGameMenuOverlay::RestartLocal()
{
    if (!Pawn.IsValid()) return;
    if (Director() && Director()->RestartLocalMatch())
    {
        SetFeedback(BF_MENU("已重新开始本地对局", "Local match restarted"));
        Pawn->SetMenuOpen(false);
        return;
    }
    SetFeedback(BF_MENU("无法开始本地对局", "Could not start local match"), true);
    Pawn->SetMenuOpen(true);
}

// 手动直连从地址最后一个冒号处拆出十进制端口，先检查非空和端口范围，再用默认演示令牌启动 UDP 客户端。大厅票据走另一条路径。
void SBfGameMenuOverlay::DirectConnect()
{
    if (!Pawn.IsValid()) return;
    FString Host, PortText;
    const FString Endpoint = Pawn->GetUserSettings().DirectEndpoint.TrimStartAndEnd();
    if (!Endpoint.Split(TEXT(":"), &Host, &PortText, ESearchCase::CaseSensitive, ESearchDir::FromEnd)
        || Host.IsEmpty() || PortText.IsEmpty() || PortText.Len() > 5
        || !Algo::AllOf(PortText, [](TCHAR C) { return C >= TEXT('0') && C <= TEXT('9'); }))
    {
        SetFeedback(BF_MENU("请输入服务器地址和端口，例如 127.0.0.1:27015", "Enter an address and port, for example 127.0.0.1:27015"), true);
        return;
    }
    const int32 Port = FCString::Atoi(*PortText);
    if (Port < 1 || Port > 65535)
    {
        SetFeedback(BF_MENU("端口号应在 1 到 65535 之间", "Port must be between 1 and 65535"), true);
        return;
    }
    // 只保存已经通过格式检查的地址，不把尚在预览的音量或画面设置一起写入。
    Pawn->GetUserSettings().DirectEndpoint = Endpoint;
    const bool bSaved = FBfUserSettings::SaveConnection(Pawn->GetUserSettings());
    if (Director() && Director()->ConnectUdpAndReinit(Host, static_cast<uint16>(Port), SIM_DEFAULT_CONNECT_TOKEN, 0))
    {
        // 开始握手不代表已经连上。清掉上条提示，让底栏继续显示导演收到的确认或超时信息。
        Feedback.Reset();
        if (!bSaved) SetFeedback(BF_MENU("未能保存连接信息", "Could not save connection details"), true);
    }
    else SetFeedback(BF_MENU("UDP 连接失败", "UDP connection failed"), true);
}

// 每行放两张地图。边框标明当前选择，按钮记住地图编号，显示名可随语言切换。
TSharedRef<SWidget> SBfGameMenuOverlay::MapPicker(bool bLocal)
{
    const TSharedRef<SUniformGridPanel> Choices = SNew(SUniformGridPanel);
    int32 Index = 0;
    for (const FBfMapEntry& Map : BfContentCatalog::GetMaps())
    {
        const FString MapId = Map.MapId;
        Choices->AddSlot(Index % 2, Index / 2).HAlign(HAlign_Fill)
        [
            SNew(SBox).Padding(FMargin(Index % 2 ? 4 : 0, Index >= 2 ? 6 : 0, Index % 2 ? 0 : 4, 0))
            [
                SNew(SBorder).Padding(2).BorderImage_Lambda([this, MapId, bLocal] {
                    const auto& Selected = bLocal ? CurrentMenuMap(Director()).MapId : QueueMapId;
                    return Selected == MapId ? Equipped() : BfSlateStyle::Card();
                })
                [
                    SNew(SButton).ButtonStyle(&CardButton()).HAlign(HAlign_Center).ContentPadding(FMargin(6, 8))
                    .IsEnabled_Lambda([this, bLocal] {
                        return bLocal || CanChooseMatch();
                    })
                    .OnClicked_Lambda([this, MapId, bLocal] {
                        if (!bLocal)
                        {
                            // 换地图后回到该地图的推荐模式，玩家仍可另选。
                            QueueMapId = MapId;
                            QueueModeId = BfContentCatalog::GetMode(BfContentCatalog::MapOrDefault(MapId).DefaultMode).Id;
                        }
                        else if (Director() && Director()->SwitchLocalMap(MapId)) Pawn->SetMenuOpen(false);
                        else SetFeedback(BF_MENU("地图加载失败", "Could not load map"), true);
                        return FReply::Handled();
                    })
                    [Label(FBfMenuText(Map.NameZh, Map.NameEn), 11, White, TEXT("Bold"))]
                ]
            ]
        ];
        ++Index;
    }
    return Choices;
}

TSharedRef<SWidget> SBfGameMenuOverlay::BuildPlay()
{
    // 联机时，打开菜单的玩家暂时不操作，远端对局仍会推进。让 Slate 每次查询时读取最新票数。
    // [this, Side] 单独记下每一栏的队伍编号，以免循环结束后两栏都读到同一支队伍。
    const TSharedRef<SHorizontalBox> Score = SNew(SHorizontalBox);
    for (int32 Side = 0; Side < 2; ++Side)
    {
        const FLinearColor Tint = Side == 0 ? Blue : Red;
        const auto& Team = BfContentCatalog::GetFaction(Side);
        const FBfMenuText Name(Team.NameZh + TEXT("兵力票"), Team.NameEn + TEXT(" tickets"));
        Score->AddSlot().FillWidth(1).Padding(Side ? 12 : 0, 0, Side ? 0 : 12, 0)
        [
            SNew(SVerticalBox)
            + SVerticalBox::Slot().AutoHeight()
            [
                SNew(SHorizontalBox)
                + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
                [Label(Name, 13, Tint, TEXT("Bold"))]
                + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
                [
                    SNew(STextBlock).Font(BfLanguage::Font(TEXT("Condensed"), 28)).ColorAndOpacity(White)
                    .Text_Lambda([this, Side] {
                        const auto* D = Director();
                        return D && D->GetFrame().has_hud ? FText::AsNumber(int32(D->GetFrame().hud.tickets[Side])) : FText::GetEmpty();
                    })
                ]
            ]
            + SVerticalBox::Slot().AutoHeight().Padding(0, 4, 0, 0)
            [
                SNew(SBox).HeightOverride(5)
                [
                    SNew(SProgressBar).Style(&FrostBarStyle()).BorderPadding(FVector2D::ZeroVector)
                    .FillColorAndOpacity(Tint)
                    .Percent_Lambda([this, Side]() -> TOptional<float> {
                        const auto* D = Director();
                        const auto& Mode = CurrentMenuMode(D);
                        return D && D->GetFrame().has_hud
                            ? FMath::Clamp(float(D->GetFrame().hud.tickets[Side]) / Mode.StartingTickets, 0.f, 1.f) : 0.f;
                    })
                ]
            ]
        ];
    }

    // 提前创建最大数量的据点卡。换图时只收起不存在的卡片，空间不足就自动换行。
    const auto Flags = SNew(SWrapBox).UseAllottedSize(true).InnerSlotPadding(FVector2D(8, 8));
    for (int32 Index = 0; Index < SIM_MAX_FLAGS; ++Index)
    {
        const auto Owner = [this, Index]() -> int32 {
            const auto* D = Director();
            if (!D || !D->GetFrame().has_hud || Index >= D->GetFrame().hud.flag_count) return -1;
            const auto& Flag = D->GetFrame().hud.flags[Index];
            if (Flag.occupants[0] && Flag.occupants[1]) return 2;
            return Flag.owner < 2 ? int32(Flag.owner) : -1;
        };
        Flags->AddSlot()
        [
            SNew(SBox).WidthOverride(218).Visibility_Lambda([this, Index] {
                const auto* D = Director();
                return D && D->GetFrame().has_hud && Index < D->GetFrame().hud.flag_count
                    ? EVisibility::Visible : EVisibility::Collapsed;
            })
            [
            Pill(SNew(SHorizontalBox)
            + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 10, 0)
            [
                SNew(SBox).WidthOverride(26).HeightOverride(26)
                [
                    SNew(SBorder).BorderImage(Solid()).Padding(0).HAlign(HAlign_Center).VAlign(VAlign_Center)
                    .BorderBackgroundColor_Lambda([Owner] {
                        const int32 Team = Owner();
                        if (Team == 0 || Team == 1)
                            return FLinearColor::FromSRGBColor(BfContentCatalog::GetFaction(Team).Accent);
                        return Team == 2 ? Amber : Muted;
                    })
                    [
                        SNew(STextBlock).Text(FText::FromString(FString::Chr(TCHAR('A' + Index))))
                        .ColorAndOpacity(FLinearColor(.004f, .010f, .016f)).Font(BfLanguage::Font(TEXT("Condensed"), 14))
                    ]
                ]
            ]
            + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
            [
                SNew(STextBlock).Font(BfLanguage::Font(TEXT("Medium"), 11)).ColorAndOpacity(White).AutoWrapText(true)
                .Text_Lambda([Owner] {
                    const int32 Team = Owner();
                    if (Team == 0 || Team == 1)
                        return FText::FromString(BfContentCatalog::GetFaction(Team).Name());
                    return Team == 2 ? BF_MENU("争夺中", "Contested").Current() : BF_MENU("中立", "Neutral").Current();
                })
            ])
            ]
        ];
    }
    const TSharedRef<SVerticalBox> Situation = SNew(SVerticalBox);
    Row(*Situation, Score, 18);
    Row(*Situation, Flags, 0);

    const TSharedRef<SVerticalBox> Combat = SNew(SVerticalBox);
    Section(*Combat, BF_MENU("本地试玩 · 战场地图", "Local match · Battlefield"));
    Row(*Combat, MapPicker(true));
    // 说明文字占用剩余高度。中英文的行数即使不同，两张卡最下方的按钮仍能对齐。
    Combat->AddSlot().FillHeight(1).VAlign(VAlign_Top).Padding(0, 0, 0, 16)
    [
        SNew(STextBlock).Font(BfLanguage::Font(TEXT("Regular"), 12)).ColorAndOpacity(Muted)
            .AutoWrapText(true).Text_Lambda([this] { return FText::FromString(CurrentMenuMap(Director()).Description()); })
    ];
    // 重新部署只更换自己的出生点和装备。每次显示都检查生命和赛果，联机时打开菜单也可能阵亡。
    const auto Redeploy = Action(BF_MENU("重新部署  [重新选点/换装]", "REDEPLOY  [SPAWN / LOADOUT]"), [this] {
        if (Pawn.IsValid()) Pawn->RequestVoluntaryRedeploy();
    }, PrimaryButton());
    Redeploy->SetTag(TEXT("BfMenu.Redeploy"));
    Redeploy->SetEnabled(TAttribute<bool>::CreateLambda([this] {
        return Pawn.IsValid() && Pawn->CanVoluntarilyRedeploy();
    }));
    Row(*Combat, Redeploy);
    Row(*Combat, Action(BF_MENU("开始新的本地对局", "NEW LOCAL MATCH"), [this] { RestartLocal(); }));
    Row(*Combat, Action(BF_MENU("前往大厅与配装", "LOBBY & ARMORY"), [this] { SelectPage(EPage::Lobby); }), 0);

    const TSharedRef<SVerticalBox> Connect = SNew(SVerticalBox);
    Section(*Connect, BF_MENU("直连服务器", "Direct connection"));
    Row(*Connect, Paragraph(BF_MENU("使用英文冒号分隔地址与端口。", "Separate the address and port with a colon."), 12, Muted), 14);
    Row(*Connect, SettingField(BF_MENU("服务器地址与端口", "Server IP and port"), &FBfUserSettings::DirectEndpoint), 14);
    Row(*Connect, Action(BF_MENU("连接服务器", "CONNECT TO SERVER"), [this] { DirectConnect(); }), 0);

    const TSharedRef<SVerticalBox> Hints = SNew(SVerticalBox);
    Section(*Hints, BF_MENU("快速操作提示", "Quick controls"));
    Row(*Hints, KeyBindings({
        {TEXT("WASD"), BF_MENU("移动", "Move")}, {TEXT("Shift"), BF_MENU("冲刺", "Sprint")},
        {TEXT("C"), BF_MENU("滑铲", "Slide")}, {WeaponKeys(), BF_MENU("切换武器", "Weapons")},
        {TEXT("Wheel"), BF_MENU("循环切换武器", "Cycle weapons")},
        {TEXT("G"), BF_MENU("使用战术道具", "Use gadget")}, {TEXT("Left Shift"), BF_MENU("狙击开镜时屏息", "Hold breath in scope")},
        {TEXT("M"), BF_MENU("战术地图", "Map")}, {TEXT("Tab"), BF_MENU("计分板", "Scoreboard")},
        {TEXT("Q"), BF_MENU("切换队友", "Squad swap")}, {TEXT("V"), BF_MENU("通讯轮盘", "Comms")},
        {TEXT("F9"), BF_MENU("遥测", "Telemetry")}
    }), 0);

    const TSharedRef<SVerticalBox> Box = SNew(SVerticalBox);
    Row(*Box, PageTitle(BF_MENU("当前对局", "Match overview")), 16);
    Row(*Box, GlassCard(Situation), 16);
    Row(*Box, TwoColumns(GlassCard(Combat), GlassCard(Connect)), 16);
    Row(*Box, GlassCard(Hints), 0);
    return Box;
}
