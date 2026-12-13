#include "BfHudScoreboard.h"
#include "BfContentCatalog.h"
#include "BfShellCoreBridge.h"

namespace BfHud
{
// 战术积分仅用于展示。先转成 64 位整数再相乘，长时间对局也不会因为统计值较大而溢出。
uint64 TacticalScore(const SimSlotStats& S)
{
    return 100ull * S.kills + 25ull * S.headshots + 250ull * S.captures + 75ull * S.buildings_broken;
}

// 画两队并排的计分板。数据都来自同一帧 F，Local 是受控槽号，用来突出本人及同小队队员。
void DrawScoreboard(const FOverlay& D, const BfFrame& F, int32 Local)
{
    constexpr FHudPhrase Columns[] = {
        {TEXT("玩家"), TEXT("PLAYER")}, {TEXT("小队"), TEXT("SQUAD")}, {TEXT("积分"), TEXT("SCORE")},
        {TEXT("击杀"), TEXT("K")}, {TEXT("阵亡"), TEXT("D")}, {TEXT("爆头"), TEXT("HS")},
        {TEXT("占点"), TEXT("CAP")}, {TEXT("摧毁"), TEXT("BLD")}
    };
    // ColumnX 存放每列中心离左边的距离占面板宽度的比例。窗口改变大小时，同一列的标题和数字一起移动。
    constexpr float ColumnX[] = {.105f, .25f, .408f, .54f, .637f, .734f, .831f, .928f};
    constexpr float ColumnWidth[] = {.12f, .15f, .145f, .09f, .09f, .09f, .09f, .09f};
    static_assert(UE_ARRAY_COUNT(Columns) == UE_ARRAY_COUNT(ColumnX));
    static_assert(UE_ARRAY_COUNT(Columns) == UE_ARRAY_COUNT(ColumnWidth));
    const float Width = FMath::Min(920.f, D.W - 24.f);
    const float Half = (Width - 8.f) * .5f;
    // 每队最多 32 个槽。把新队员插到积分较低的队员前面，同分时保留槽号顺序。
    // 整个表留在栈上，按住 Tab 时不用每帧申请和释放内存。
    struct FRow { int32 Slot; uint64 Score; };
    FRow Ranked[2][SIM_MAX_PLAYERS / 2]{};
    int32 TeamRows[2]{};
    for (int32 Slot = 0; Slot < SIM_MAX_PLAYERS; ++Slot)
    {
        if (!OnRoster(F, Slot)) continue;
        const int32 Side = Slot % 2;
        const uint64 Score = TacticalScore(F.hud.stats[Slot]);
        int32 Rank = TeamRows[Side]++;
        while (Rank > 0 && Ranked[Side][Rank - 1].Score < Score)
        {
            Ranked[Side][Rank] = Ranked[Side][Rank - 1];
            --Rank;
        }
        Ranked[Side][Rank] = {Slot, Score};
    }
    // 先数两队各有几行，再以较多的一队计算行高。这样两块面板上下对齐，队员多时在可用高度内缩小行间距。
    const int32 Rows = FMath::Max(1, FMath::Max(TeamRows[0], TeamRows[1]));
    const float SafeTop = D.ConquestBottom()+10.f;
    const float Pitch = FMath::Min(26.f, (D.H - SafeTop - 110.f) / Rows);
    const float Height = Rows * Pitch + 60.f;
    const float Left = (D.W - Width) * .5f;
    const float Top = FMath::Max(SafeTop+38.f,(D.H - Height + 38.f) * .5f);
    D.GlassPanel(Left, Top - 38, Width, 32, IceBlue, EAccentEdge::Left);
    D.Text(BfLanguage::Text(TEXT("征服计分板"),TEXT("CONQUEST SCOREBOARD")),
           Left + 12, Top - 35, 22, White, -1, TEXT("Medium"));
    D.Text(HudFormat(TEXT("参战人数  %d"),TEXT("%d PLAYERS"),TeamRows[0]+TeamRows[1]),
           Left + Width - 12, Top - 30, 14, Dim, 1, TEXT("Medium"));
    for (int32 Side = 0; Side < 2; ++Side)
    {
        const float X = Left + Side * (Half + 8.f);
        D.GlassPanel(X, Top, Half, Height, Team(Side), EAccentEdge::Top);
        const TCHAR* TeamName = BfContentCatalog::GetFaction(Side).Name();
        D.Text(TeamName, X + 12, Top + 6, 21, Team(Side), -1, TEXT("Medium"), Half - 157);
        D.Text(HudFormat(TEXT("剩余 %u 票"), TEXT("%u TICKETS"), F.hud.tickets[Side]), X + Half - 10, Top + 8, 18, White, 1, TEXT("Condensed"));
        for (int32 C = 0; C < UE_ARRAY_COUNT(Columns); ++C)
            D.Text(Columns[C].Get(), X + Half * ColumnX[C], Top + 34, 13, Dim, 0, TEXT("Medium"), Half * ColumnWidth[C]);
        D.Box(X + 10, Top + 52, Half - 20, 1, FrostBorder);
        float Y = Top + 55;
        for (int32 Rank = 0; Rank < TeamRows[Side]; ++Rank)
        {
            const auto& Row = Ranked[Side][Rank];
            const int32 Slot = Row.Slot;
            const bool InSquad = Side == Local % 2 && Slot / 8 == Local / 8;
            if (Slot == Local) D.Box(X + 2, Y, Half - 4, Pitch, Opacity(Amber, .23f));
            else if (Rank % 2) D.Box(X + 2,Y,Half - 4,Pitch,Opacity(White,.04f));
            if (InSquad) D.Box(X + 4, Y + 2, 3, Pitch - 4, Squad);
            // 宽度和高度一样时，这条圆角生命条就是圆点。绿色代表存活，灰色代表阵亡。
            const FLinearColor Status = F.health[Slot] ? Squad : FLinearColor(.25f, .29f, .32f);
            DrawHealthBar(D, X + 11, Y + .5f * Pitch, 5.f, Status, Status);
            const SimSlotStats& S = F.hud.stats[Slot];
            const float FontSize = FMath::Min(17.f, Pitch - 2.f);
            const float NumberY = Y + (Pitch - FontSize * 1.14f) * .5f;
            const auto Cell = [&](int32 C, FStringView Value)
            {
                const FLinearColor Color = Slot == Local ? Amber : C == 1 && InSquad ? Squad : F.health[Slot] ? White : Dim;
                D.Text(Value, X + Half * ColumnX[C], NumberY, FontSize, Color, 0, TEXT("Condensed"), Half * ColumnWidth[C]);
            };
            if (Slot == Local) Cell(0, BfLanguage::Text(TEXT("你"), TEXT("YOU")));
            else Cell(0, FHudLabel(TEXT("%02d"), Slot));
            Cell(1, SquadName(Slot));
            Cell(2, FHudLabel(TEXT("%llu"), static_cast<unsigned long long>(Row.Score)));
            const uint32 Values[] = {S.kills, S.deaths, S.headshots, S.captures, S.buildings_broken};
            for (int32 C = 0; C < UE_ARRAY_COUNT(Values); ++C)
                Cell(C + 3, FHudLabel(TEXT("%u"), Values[C]));
            Y += Pitch;
        }
    }
}

// 倒地回放和选点由 Slate 部署层绘制。这里仅处理计分板与最终赛果。

// 结算面板根据核心给出的胜方队号判定本人胜负，随后显示双方最终票数、本人的累计统计和三项个人最高记录。
void DrawResults(const FOverlay& D, const BfFrame& F, int32 Local)
{
    const float Mid = D.W * .5f, Top = D.H * .5f - 158;
    const float Width = FMath::Min(548.f, D.W - 32.f), Left = Mid - Width * .5f;
    const bool Won = F.hud.winner_team == Local % 2;
    D.GlassPanel(Left, Top, Width, 316, Won ? IceBlue : Crimson, EAccentEdge::Top);
    D.Text(Won ? BfLanguage::Text(TEXT("胜利"), TEXT("VICTORY")) : BfLanguage::Text(TEXT("战败"), TEXT("DEFEAT")), Mid, Top + 10, 38, White, 0, TEXT("Bold"));
    // 阵营名称来自目录，较长的自定义名称也只能占面板的一半。
    D.Text(FHudLabel(TEXT("%s   %u"), BfContentCatalog::GetFaction(0).Name(), F.hud.tickets[0]),
           Mid - 12, Top + 62, 23, Team(0), 1, TEXT("Condensed"), Width * .5f - 30);
    D.Text(FHudLabel(TEXT("%u   %s"), F.hud.tickets[1], BfContentCatalog::GetFaction(1).Name()),
           Mid + 12, Top + 62, 23, Team(1), -1, TEXT("Condensed"), Width * .5f - 30);
    const auto& S = F.hud.stats[Local];
    constexpr FHudPhrase Stats[] = {{TEXT("击杀"),TEXT("KILLS")},{TEXT("死亡"),TEXT("DEATHS")},
        {TEXT("爆头"),TEXT("HEADSHOTS")},{TEXT("占点"),TEXT("CAPTURES")},{TEXT("摧毁建筑"),TEXT("DEMOLITION")}};
    const uint32 Values[] = {S.kills,S.deaths,S.headshots,S.captures,S.buildings_broken};
    const float CellWidth=(Width-32)/UE_ARRAY_COUNT(Stats);
    for (int32 I=0; I<UE_ARRAY_COUNT(Stats); ++I)
    {
        const float Center=Left+16+(I+.5f)*CellWidth;
        D.Text(Stats[I].Get(), Center, Top+102, 13, Dim, 0, TEXT("Medium"));
        D.Text(FHudLabel(TEXT("%u"),Values[I]), Center, Top+121, 23, White, 0, TEXT("Condensed"));
    }
    D.Box(Left + 20, Top + 157, Width - 40, 1, FrostBorder);
    // 例如第一项把每个人的击杀数与目前最高值比较，后两项只需换掉所读的字段。
    constexpr FHudPhrase Titles[] = {
        {TEXT("击杀之星"), TEXT("MVP  /  KILLS")}, {TEXT("占点之星"), TEXT("TOP CAPTURES")}, {TEXT("爆破专家"), TEXT("DEMOLITIONIST")}
    };
    // 每项奖的取值方式由对应成员指针指定，每项奖分别遍历一次所有槽位。仅在严格大于时更新，所以并列取较小槽号，全员为零则显示横线。
    const uint32 SimSlotStats::* Metrics[] = {
        &SimSlotStats::kills, &SimSlotStats::captures, &SimSlotStats::buildings_broken
    };
    for (int32 Award = 0; Award < UE_ARRAY_COUNT(Titles); ++Award)
    {
        uint32 Best = 0;
        int32 Leader = INDEX_NONE;
        for (int32 Slot = 0; Slot < SIM_MAX_PLAYERS; ++Slot)
        {
            const uint32 Value = F.hud.stats[Slot].*Metrics[Award];
            if (Value > Best)
            {
                Leader = Slot;
                Best = Value;
            }
        }
        const float Y = Top + 170 + Award * 31;
        D.Text(Titles[Award].Get(), Left + 25, Y, 18, Dim);
        if (Leader == Local)
            D.Text(HudFormat(TEXT("你   /   %u"), TEXT("YOU   /   %u"), Best), Left + Width - 25, Y, 18, Amber, 1, TEXT("Medium"));
        else if (Leader != INDEX_NONE)
            D.Text(HudFormat(TEXT("玩家 %02d   /   %u"), TEXT("SLOT %02d   /   %u"), Leader, Best), Left + Width - 25, Y, 18, Team(Leader % 2), 1, TEXT("Medium"));
        else D.Text(TEXT("—"), Left + Width - 25, Y, 18, Dim, 1);
    }
    D.Text(BfLanguage::Text(TEXT("[Esc] 打开菜单"), TEXT("[ESC] OPEN MENU")), Mid, Top + 278, 16, Amber, 0);
}
} // namespace BfHud
