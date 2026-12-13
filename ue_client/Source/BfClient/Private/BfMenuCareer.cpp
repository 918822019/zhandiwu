#include "SBfGameMenuOverlay.h"

// 生涯：汇总面板读最新数据，下面的每行对应一场历史对局。
#include "BfMenuWidgets.h"
#include "BfContentCatalog.h"
#include "BfLobbyClient.h"

using namespace BfMenuWidgets;
using namespace BfSlateStyle;

// 生涯页读平台汇总值而非本地对局的实时记分板。没有比赛时胜率为零，计算击杀死亡比时分母至少为一，避免页面出现除零值。
TSharedRef<SWidget> SBfGameMenuOverlay::BuildCareer()
{
    const TSharedRef<SVerticalBox> Box = SNew(SVerticalBox);
    Row(*Box, SNew(SHorizontalBox)
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
        [PageTitle(BF_MENU("生涯战绩", "Career record"))]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
        [Action(BF_MENU("刷新战绩", "Refresh record"), [this] {
            Feedback.Reset();
            Lobby->RefreshLists();
        })], 16);

    // 每张卡记住标题和取值方法。网络请求回来后，同一张卡再次取值就能显示最新战绩。
    struct FMetric
    {
        FBfMenuText Name;
        FText (*Read)(const FBfLobbyCareer&);
    };
    const FMetric Metrics[] = {
        { BF_MENU("总场次", "Matches played"), [](const FBfLobbyCareer& C) { return FText::AsNumber(C.Matches); } },
        { BF_MENU("胜率", "Win rate"), [](const FBfLobbyCareer& C) {
            const double Rate = C.Matches > 0 ? 100.0 * C.Wins / C.Matches : 0.0;
            return FText::FromString(FString::Printf(TEXT("%.1f%%"), Rate));
        } },
        { BF_MENU("击杀死亡比", "Kill / death ratio"), [](const FBfLobbyCareer& C) {
            return FText::FromString(FString::Printf(TEXT("%.2f"), double(C.Kills) / FMath::Max(C.Deaths, 1)));
        } },
        { BF_MENU("爆头数", "Headshots"), [](const FBfLobbyCareer& C) { return FText::AsNumber(C.Headshots); } },
        { BF_MENU("占点数", "Captures"), [](const FBfLobbyCareer& C) { return FText::AsNumber(C.Captures); } },
        { BF_MENU("摧毁建筑", "Buildings destroyed"), [](const FBfLobbyCareer& C) { return FText::AsNumber(C.BuildingsBroken); } },
    };
    for (int32 First = 0; First < UE_ARRAY_COUNT(Metrics); First += 3)
    {
        const TSharedRef<SHorizontalBox> MetricsRow = SNew(SHorizontalBox);
        for (int32 Column = 0; Column < 3; ++Column)
        {
            const FMetric& Metric = Metrics[First + Column];
            MetricsRow->AddSlot().FillWidth(1).Padding(Column ? 8 : 0, 0, Column == 2 ? 0 : 8, 0)
            [
                GlassCard(SNew(SVerticalBox)
                    + SVerticalBox::Slot().AutoHeight().HAlign(HAlign_Center)
                    [SNew(STextBlock).Font(BfLanguage::Font(TEXT("Condensed"), 28)).ColorAndOpacity(First == 0 ? Blue : White)
                        .Text_Lambda([this, Read = Metric.Read] { return Read(Lobby->GetState().Career); })]
                    + SVerticalBox::Slot().AutoHeight().HAlign(HAlign_Center).Padding(0, 4, 0, 0)
                    [Label(Metric.Name, 11, Muted)])
            ];
        }
        Row(*Box, MetricsRow, 16);
    }
    // 爆头率是爆头击杀占全部击杀的比例。没有击杀或没有对局时显示零。
    Row(*Box, GlassCard(SNew(STextBlock).Font(BfLanguage::Font(TEXT("Medium"), 12))
        .ColorAndOpacity(White).AutoWrapText(true).Text_Lambda([this] {
            const auto& Stats = Lobby->GetState().Career;
            const double HeadshotRate = Stats.Kills > 0 ? 100.0 * Stats.Headshots / Stats.Kills : 0.0;
            const double Average = Stats.Matches > 0 ? double(Stats.Kills) / Stats.Matches : 0.0;
            return FText::FromString(BfLanguage::IsChinese()
                ? FString::Printf(TEXT("击杀 %d    /    死亡 %d    /    爆头率 %.1f%%    /    场均击杀 %.2f"),
                                  Stats.Kills, Stats.Deaths, HeadshotRate, Average)
                : FString::Printf(TEXT("%d kills    /    %d deaths    /    %.1f%% headshots    /    %.2f kills per match"),
                                  Stats.Kills, Stats.Deaths, HeadshotRate, Average));
        })), 16);
    Row(*Box, Pill(CardTitle(BF_MENU("近期对局记录", "Recent matches"))), 12);
    Row(*Box, SAssignNew(HistoryList, SVerticalBox), 12);
    Row(*Box, Pill(CardTitle(BF_MENU("全服战绩排行榜 · 击杀前 20 名", "Global leaderboard · Top 20 by kills"))), 12);
    Row(*Box, SAssignNew(LeaderboardList, SVerticalBox), 0);
    return Box;
}

// 只在打开生涯页且数据已更新时重建列表，切换语言只改变每一行要显示的文字。
void SBfGameMenuOverlay::RefreshHistoryList()
{
    const auto& State = Lobby->GetState();
    if (LastHistoryRevision == State.HistoryRevision)
        return;
    LastHistoryRevision = State.HistoryRevision;
    HistoryList->ClearChildren();
    if (State.History.IsEmpty())
    {
        Row(*HistoryList, GlassCard(SNew(STextBlock).Font(BfLanguage::Font(TEXT("Regular"), 11))
            .ColorAndOpacity(Muted).AutoWrapText(true).Text_Lambda([this] {
                return Lobby->GetState().bLoggedIn
                    ? BF_MENU("暂无记录，点击“刷新战绩”查询近期对局。", "No matches yet. Select Refresh record to check again.").Current()
                    : BF_MENU("请先在大厅登录，再刷新战绩。", "Sign in through the lobby, then refresh your record.").Current();
            })));
    }
    for (const auto& Match : State.History)
    {
        const bool bDraw = Match.WinnerTeam == 2 || Match.WinnerTeam == 255;
        const FLinearColor Accent = bDraw ? Muted : Match.bWon ? Blue : Red;
        const FBfMenuText Outcome = bDraw ? BF_MENU("平局", "Draw")
            : Match.bWon ? BF_MENU("胜利", "Victory") : BF_MENU("战败", "Defeat");
        const auto Map = MapAndMode(Match.MapName, Match.MapCrc64Hex, Match.ModeId);
        // 平台以每秒 60 步记录时长，先转成整秒再拆成分和秒。
        const int64 Seconds = FMath::Max<int64>(0, Match.DurationTicks) / 60;
        const FString Duration = FString::Printf(TEXT("%02lld:%02lld"), static_cast<long long>(Seconds / 60),
            static_cast<long long>(Seconds % 60));
        const auto& Team = BfContentCatalog::GetFaction(Match.PlayerTeam);
        const FBfMenuText Context(Team.NameZh + TEXT("  ·  ") + Duration, Team.NameEn + TEXT("  ·  ") + Duration);
        const FBfMenuText Details(
            FString::Printf(TEXT("击杀 %d  /  死亡 %d  /  爆头 %d  /  占点 %d  /  拆楼 %d"),
                Match.Kills, Match.Deaths, Match.Headshots, Match.Captures, Match.BuildingsBroken),
            FString::Printf(TEXT("%d kills  /  %d deaths  /  %d headshots  /  %d captures  /  %d buildings"),
                Match.Kills, Match.Deaths, Match.Headshots, Match.Captures, Match.BuildingsBroken));
        Row(*HistoryList, SNew(SBorder).BorderImage(BfSlateStyle::Card()).Padding(FMargin(0, 6, 14, 6))
            [
                SNew(SHorizontalBox)
                + SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 12, 0)
                [SNew(SBox).WidthOverride(3)[SNew(SImage).Image(Solid()).ColorAndOpacity(Accent)]]
                + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
                [Pill(Label(Outcome, 11, Accent, TEXT("Bold")))]
                + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center).Padding(12, 0)
                [
                    SNew(SVerticalBox)
                    + SVerticalBox::Slot().AutoHeight()[Paragraph(Map, 13, White)]
                    + SVerticalBox::Slot().AutoHeight()[Label(Context, 11, Blue)]
                    + SVerticalBox::Slot().AutoHeight()[Paragraph(FBfMenuText(Match.MatchId, Match.MatchId), 9, Muted)]
                ]
                + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center).HAlign(HAlign_Right)
                [Paragraph(Details, 11, White)]
            ], 8);
    }
}

// 个人记录和全服榜单是两条请求，按各自版本重画，先到的回复不必等另一条。
void SBfGameMenuOverlay::RefreshLeaderboard()
{
    const auto& State = Lobby->GetState();
    if (LastLeaderboardRevision == State.LeaderboardRevision) return;
    LastLeaderboardRevision = State.LeaderboardRevision;
    LeaderboardList->ClearChildren();
    if (State.Leaderboard.IsEmpty())
    {
        Row(*LeaderboardList, GlassCard(Label(BF_MENU("暂无上榜记录", "No ranked players yet"), 11, Muted)));
        return;
    }
    // 表头和每个玩家共用同一排版，切换语言时名次和数字仍然对齐。
    const auto AddLine = [this](const FBfMenuText& Rank, const FBfMenuText& Name, const FBfMenuText& Matches,
                                const FBfMenuText& Wins, const FBfMenuText& Kills, const FBfMenuText& Deaths,
                                const FBfMenuText& Ratio, const FBfMenuText& Captures, FLinearColor Tint) {
        Row(*LeaderboardList, SNew(SBorder).BorderImage(BfSlateStyle::Card()).Padding(12, 8)
            [
                SNew(SHorizontalBox)
                + SHorizontalBox::Slot().FillWidth(.8f)[Label(Rank, 11, Tint, TEXT("Bold"))]
                + SHorizontalBox::Slot().FillWidth(2.5f).Padding(0, 0, 10, 0)[Paragraph(Name, 11, Tint)]
                + SHorizontalBox::Slot().FillWidth(1)[Label(Matches, 11, Tint)]
                + SHorizontalBox::Slot().FillWidth(1)[Label(Wins, 11, Tint)]
                + SHorizontalBox::Slot().FillWidth(1)[Label(Kills, 11, Blue, TEXT("Bold"))]
                + SHorizontalBox::Slot().FillWidth(1)[Label(Deaths, 11, Tint)]
                + SHorizontalBox::Slot().FillWidth(1.2f)[Label(Ratio, 11, Tint)]
                + SHorizontalBox::Slot().FillWidth(1)[Label(Captures, 11, Tint)]
            ], 4);
    };
    AddLine(BF_MENU("名次", "Rank"), BF_MENU("玩家", "Player"), BF_MENU("场次", "Matches"),
        BF_MENU("胜场", "Wins"), BF_MENU("击杀", "Kills"), BF_MENU("死亡", "Deaths"),
        BF_MENU("击杀死亡比", "K/D"), BF_MENU("占点", "Captures"), Muted);
    const auto Value = [](const FString& Text) { return FBfMenuText(Text, Text); };
    for (const auto& Player : State.Leaderboard)
    {
        AddLine(Value(FString::FromInt(Player.Rank)), Value(Player.Username), Value(FString::FromInt(Player.Matches)),
            Value(FString::FromInt(Player.Wins)), Value(FString::FromInt(Player.Kills)), Value(FString::FromInt(Player.Deaths)),
            Value(FString::Printf(TEXT("%.2f"), Player.Kd)), Value(FString::FromInt(Player.Captures)),
            State.bLoggedIn && Player.UserId == State.UserId ? Amber : White);
    }
}
