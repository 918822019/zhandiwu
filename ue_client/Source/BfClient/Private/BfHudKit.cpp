#include "BfHudKit.h"
#include "BfContentCatalog.h"
#include "BfRenderDirectorActor.h"
#include "BfFirstPersonPawn.h"

namespace BfHud
{
// 右下角的装备、连接提示和左下角的队员名单都在这里排版。BfFrame 是核心交来的本帧快照，
// 画布只读取它。Now 以秒计，适合显示超时提示，不能用它替代模拟的步数。
// 丢包和回滚计数都是累计量。每隔至少一秒，用相邻两次的差除以实际间隔；每秒丢包至少 2 个或回滚至少 4 次时，分别保留两秒画面警告。
void UpdateNetworkWarnings(const BfFrame& F, double Now, double& WindowStart, uint32& WindowDrops,
                           uint64& WindowRollbacks, double& LossUntil, double& RollbackUntil)
{
    const uint32 Drops = F.has_ui_extras ? F.ui_extras.dropped_packets : 0;
    // 首次读取、时间倒退或累计计数减小时重建基准，以免把新会话的较小计数当作无符号整数回绕后的一大批错误。
    if (WindowStart < 0 || Now < WindowStart || Drops < WindowDrops || F.rollback_count < WindowRollbacks)
    {
        WindowStart = Now;
        WindowDrops = Drops;
        WindowRollbacks = F.rollback_count;
        LossUntil = RollbackUntil = -1;
        return;
    }
    const double Seconds = Now - WindowStart;
    if (Seconds < 1.)
    {
        return;
    }
    if (F.has_ui_extras && double(Drops - WindowDrops) / Seconds >= 2.)
    {
        LossUntil = Now + 2.;
    }
    if (double(F.rollback_count - WindowRollbacks) / Seconds >= 4.)
    {
        RollbackUntil = Now + 2.;
    }
    WindowDrops = Drops;
    WindowRollbacks = F.rollback_count;
    WindowStart = Now;
}

// 一个小方块代表头部，线段代表身体和四肢。降低髋部、前移上身，就能在不同语言下直观区分姿态。
void DrawPosture(const FOverlay& D, float X, float Y, int32 Stance, FLinearColor Tint)
{
    const bool Low = Stance == 1 || Stance == 3 || Stance == 4;
    const bool Moving = Stance >= 2;
    const float Hip = Low ? Y + 5 : Y + 1;
    const float Chest = Hip - 7, Lean = Moving ? 3.f : 0.f;
    D.Box(X + Lean - 2, Chest - 5, 4, 4, Tint);
    D.Line(X + Lean, Chest, X, Hip, Tint, 2.6f);
    D.Line(X + Lean, Chest + 1, X + Lean + 4, Chest + 4, Tint, 1.7f);
    D.Line(X + Lean + 4, Chest + 4, X + Lean + 7, Chest + 3, Tint, 1.7f);
    D.Line(X, Hip, X - 3, Y + 9, Tint, 2.f);
    D.Line(X, Hip, X + 4, Hip + (Low ? 0 : 3), Tint, 2.f);
    D.Line(X + 4, Hip + (Low ? 0 : 3), X + (Moving ? 7 : 4), Y + 9, Tint, 2.f);
}

// 常用按键只在常规战斗视图里显示。这里和实际绑定保持一致，按住 V 打开通讯轮盘。
void DrawShortcutHints(const FOverlay& D)
{
    // 用较宽的角落面板计算两侧留白，保证提示仍在正中央。HUD 放大或窗口变窄时
    // 分为两行，保留全部快捷键，避免把一长行文字压成看不清的小字。
    const float Clearance = SideMargin + FMath::Max(MinimapSize, KitWidth) + 16.f;
    const float Width = FMath::Min(D.W - 2.f * Clearance, BfLanguage::IsChinese() ? 510.f : 588.f);
    if (Width <= 24.f)
    {
        return;
    }
    const bool bCompact = Width < 486.f;
    const float Center = D.W * .5f;
    const float Height = bCompact ? 44.f : 26.f;
    const float Top = D.H - BottomMargin - Height;
    D.GlassPanel(Center - Width * .5f, Top, Width, Height, FLinearColor::Transparent, EAccentEdge::None,
                 Opacity(GlassDark, .84f), Opacity(FrostBorder, .75f));
    const auto Row = [&](const TCHAR* Chinese, const TCHAR* English, float Y)
    {
        D.Text(BfLanguage::Text(Chinese, English), Center, Y, 14, Opacity(White, .91f), 0, TEXT("Medium"),
               Width - 20.f);
    };
    if (bCompact)
    {
        Row(TEXT("[ESC] 菜单  ·  [TAB] 计分板  ·  [M] 地图"), TEXT("[ESC] Menu  ·  [TAB] Scoreboard  ·  [M] Map"), Top + 4);
        Row(TEXT("[Q] 接管  ·  [V] 指令  ·  [G] 道具  ·  [F9] 遥测"), TEXT("[Q] Swap  ·  [V] Comms  ·  [G] Gadget  ·  [F9] Telemetry"),
            Top + 22);
    }
    else
    {
        Row(TEXT("[ESC] 菜单  ·  [TAB] 计分板  ·  [M] 地图  ·  [Q] 接管  ·  [V] 指令  ·  [G] 道具  ·  [F9] 遥测"),
            TEXT("[ESC] Menu  ·  [TAB] Scoreboard  ·  [M] Map  ·  [Q] Swap  ·  [V] Comms  ·  [G] Gadget  ·  [F9] Telemetry"), Top + 5);
    }
}

// 进度条只是本机的时间提示。按键、道具选择与冷却都由 Pawn 跟踪，画面刷新不会改变可用时刻。
static void DrawGadgetBadge(const FOverlay& D, const ABfFirstPersonPawn& Pawn, float Left, float Top)
{
    const int32 Id = Pawn.GetGadgetId();
    const auto& Gadgets = BfContentCatalog::GetGadgets();
    if (!Gadgets.IsValidIndex(Id)) return;
    const auto& Item = Gadgets[Id];
    const float Remaining = Pawn.GetGadgetCooldownRemaining();
    const float Duration = FMath::Max(.01f, Pawn.GetGadgetCooldownDuration());
    const float Progress = FMath::Clamp(1.f - Remaining / Duration, 0.f, 1.f);
    const bool bReady = Remaining <= 0.f;
    const FLinearColor Tint = bReady ? Squad : IceBlue;
    D.GlassPanel(Left, Top, KitWidth, 34, Tint, EAccentEdge::Left);
    D.Box(Left + 7, Top + 5, 32, 21, Opacity(Tint, .18f));
    D.Text(TEXT("[G]"), Left + 23, Top + 6, 16, Tint, 0, TEXT("Bold"));
    D.Text(BfLanguage::Text(*Item.NameZh, *Item.NameEn), Left + 46, Top + 6, 16, White, -1, TEXT("Medium"), 111);
    if (bReady)
    {
        D.Text(BfLanguage::Text(TEXT("就绪"), TEXT("READY")), Left + KitWidth - 9, Top + 7, 14,
               Tint, 1, TEXT("Bold"), 53);
    }
    else
    {
        // 向上取整，避免还需等待几十毫秒时就显示 0.0 秒。
        const float Seconds = FMath::CeilToFloat(Remaining * 10.f) * .1f;
        D.Text(HudFormat(TEXT("%.1f 秒"), TEXT("%.1f s"), Seconds), Left + KitWidth - 9, Top + 6, 15,
               Tint, 1, TEXT("Condensed"), 53);
    }
    D.Box(Left + 7, Top + 28, KitWidth - 14, 2, FrostBorder);
    D.Box(Left + 7, Top + 28, (KitWidth - 14) * Progress, 2, Tint);
}

void DrawKit(const FOverlay& D, const ABfRenderDirectorActor& Director, const BfFrame& F, int32 Local,
             bool bPacketLoss, bool bRollingBack, bool bShowTelemetry, const ABfFirstPersonPawn* Pawn)
{
    static constexpr FHudPhrase Stances[] = {{TEXT("站立"), TEXT("STAND")},  {TEXT("蹲伏"), TEXT("CROUCH")},
                                             {TEXT("冲刺"), TEXT("SPRINT")}, {TEXT("蹲跑"), TEXT("CROUCH RUN")},
                                             {TEXT("滑铲"), TEXT("SLIDE")},  {TEXT("翻越"), TEXT("VAULT")}};
    // 先读导演在开局时从核心取回的参数。旧核心没有查询接口，才用目录中的数值。
    const int32 Gun = F.hud.weapon, Ammo = F.hud.ammo;
    const auto* Entry = BfContentCatalog::FindWeapon(Gun);
    SimWeaponInfo Info{};
    const bool bKnown = Director.GetWeaponInfo(Gun, Info);
    const int32 Capacity = FMath::Max(1, bKnown ? int32(Info.ammo) : Entry ? Entry->Ammo : Ammo);
    const int32 ReloadTicks = FMath::Max(1, bKnown ? int32(Info.reload_ticks) : Entry ? Entry->ReloadTicks : 1);
    const bool bLoading = F.hud.reload_ticks > 0;
    const FLinearColor AmmoTint = Ammo == 0 && !bLoading                                 ? Crimson
                                  : Ammo <= FMath::Max(1, Capacity / 5) || bLoading ? Amber
                                                                                         : White;
    // 从右下角往上排，依次是快捷槽、名称、余量数字和临时提示。
    const float Right = D.W - SideMargin, Bottom = D.H - BottomMargin;
    constexpr float Width = KitWidth, KeyGap = 4.f, KeyHeight = 26.f;
    const auto& Weapons = BfContentCatalog::GetWeapons();
    const int32 KeyCount = FMath::Clamp(Director.GetWeaponCount(), 1, FMath::Min(Weapons.Num(), 9));
    const float KeyW = (Width - (KeyCount - 1) * KeyGap) / KeyCount;
    const float Left = Right - Width, KeysY = Bottom - KeyHeight;
    const float NameY = KeysY - 35, NumberY = NameY - 66;
    D.Wash(Left - 64, NumberY - 36, Width + SideMargin + 64, D.H - NumberY + 36, true);

    // 数字靠右对齐。左边固定留给姿态或换弹提示，状态变化时其他行不会跟着移动。
    D.Text(FHudLabel(TEXT("%d"), Ammo), Right - 55, NumberY - 7, 62, AmmoTint, 1, TEXT("Condensed"));
    D.Line(Right - 44, NumberY + 49, Right - 35, NumberY + 23, Opacity(White, .72f), 1.6f);
    D.Text(FHudLabel(TEXT("%d"), Capacity), Right, NumberY + 21, 28, White, 1, TEXT("Condensed"));
    D.Text(Entry ? Entry->Name() : TEXT("—"), Right, NameY + 1, 19, White, 1, TEXT("Medium"), Width);
    const float StanceY = NumberY + 33;
    const bool bShowReload = bLoading || !Ammo;
    D.GlassPanel(Left, StanceY - 15, 91, 30, bShowReload ? AmmoTint : FrostBorder, EAccentEdge::Left);
    if (bShowReload)
    {
        D.Text(bLoading ? BfLanguage::Text(TEXT("换弹中"), TEXT("RELOADING"))
                        : BfLanguage::Text(TEXT("[R] 换弹"), TEXT("[R] RELOAD")),
               Left + 46, StanceY - 9, 15, AmmoTint, 0, TEXT("Condensed"), 79);
    }
    else
    {
        const int32 Stance = FMath::Clamp<int32>(F.hud.stance, 0, 5);
        DrawPosture(D, Left + 12, StanceY, Stance, White);
        D.Text(Stances[Stance].Get(), Left + 27, StanceY - 8, 14, White, -1, TEXT("Condensed"), 59);
    }

    // 每格表示一个单位。换弹时改为显示完成比例，最后一格允许只亮一部分。
    const float Step = Width / Capacity;
    const float Fraction = bLoading ? FMath::Clamp(1.f - float(F.hud.reload_ticks) / ReloadTicks, 0.f, 1.f)
                                    : FMath::Clamp(float(Ammo) / Capacity, 0.f, 1.f);
    D.Box(Left, NameY - 5, Width, 4, Opacity(Ink, .62f));
    for (int32 I = 0; I < Capacity; ++I)
    {
        const float X = Left + I * Step;
        const float Segment = Step - FMath::Min(Step * .4f, FMath::Max(1.f, 1.f / D.S));
        D.Box(X, NameY - 4, Segment, 2.5f, FrostBorder);
        D.Box(X, NameY - 4, Segment * FMath::Clamp(Fraction * Capacity - I, 0.f, 1.f), 2.5f, AmmoTint);
    }
    // 数字与简称一起居中。槽位增多时按实际宽度缩小文字，避免相邻快捷键重叠。
    for (int32 I = 0; I < KeyCount; ++I)
    {
        const float X = Left + I * (KeyW + KeyGap);
        const bool Selected = I == Gun;
        const FLinearColor Tone = Selected ? IceBlue : Dim;
        D.Box(X, KeysY, KeyW, KeyHeight, Selected ? FLinearColor(.018f, .096f, .16f, .96f) : GlassDark);
        D.Box(X, KeysY + KeyHeight - 2, KeyW, 2, Selected ? IceBlue : FrostBorder);
        D.Text(FHudLabel(TEXT("%d %s"), I + 1, Weapons[I].ShortName()), X + KeyW * .5f, KeysY + 5,
               14, Tone, 0, TEXT("Condensed"), KeyW - 4);
    }

    // 槽号按奇偶区分阵营。每八个槽里有四人同队，排除自己后只需三个固定位置。
    const int32 First = (Local / 8) * 8 + Local % 2;
    int32 Members[3]{}, Count = 0;
    for (int32 Slot = First; Slot < FMath::Min(First + 8, int32(SIM_MAX_PLAYERS)); Slot += 2)
    {
        if (Slot != Local && OnRoster(F, Slot))
        {
            Members[Count++] = Slot;
        }
    }

    // 用一整张深色卡片托住标题和全部姓名，左边的绿线代表本小队。
    // 先算出行数，再由卡片底部反推顶部，零名队员时也能完整保留标题。
    constexpr float RowPitch = 23.f, SquadW = MinimapSize, HeaderHeight = 26.f;
    const float PanelHeight = HeaderHeight + Count * RowPitch + 4.f;
    const float HeaderY = Bottom - 35.f - MinimapSize - 8.f - PanelHeight;
    constexpr float SquadX = SideMargin, SquadRight = SquadX + SquadW;
    const FHudLabel Callsign = SquadName(Local);
    D.GlassPanel(SquadX, HeaderY, SquadW, PanelHeight, Squad, EAccentEdge::Left);
    for (int32 N = 0; N < 2; ++N)
    {
        const float Y = HeaderY + 12 + N * 4;
        D.Line(SquadX + 10, Y, SquadX + 15, Y - 3, Squad, 1.5f);
        D.Line(SquadX + 15, Y - 3, SquadX + 20, Y, Squad, 1.5f);
    }
    D.Text(HudFormat(TEXT("%s小队"), TEXT("%s SQUAD"), Callsign.Buffer), SquadX + 26, HeaderY + 5, 15, White, -1,
           TEXT("Medium"), 89);
    // 只有本地试玩才能断定其他槽是电脑队友。线上只报队友人数，不猜测谁是真人。
    const auto RosterCount = Director.IsLocalSession() ? HudFormat(TEXT("电脑 %d"), TEXT("BOTS %d"), Count)
                                                       : HudFormat(TEXT("队友 %d"), TEXT("MATES %d"), Count);
    D.Text(RosterCount, SquadRight - 9, HeaderY + 5, 14, Squad, 1, TEXT("Condensed"), 60);
    if (Count > 0)
    {
        D.Box(SquadX + 10, HeaderY + HeaderHeight - 1, SquadW - 20, 1, FrostBorder);
    }
    for (int32 I = 0; I < Count; ++I)
    {
        const int32 Slot = Members[I];
        const float Y = HeaderY + HeaderHeight + I * RowPitch;
        const bool bNext = F.has_ui_extras && F.ui_extras.squad_next_slot == Slot;
        const bool bAlive = F.health[Slot] > 0;
        D.Triangle({SquadX + 11, Y + 14}, {SquadX + 15, Y + 7}, {SquadX + 19, Y + 14}, bAlive ? Squad : Dim);
        D.Text(FHudLabel(TEXT("%s %d"), Callsign.Buffer, (Slot - First) / 2 + 1), SquadX + 26, Y + 3, 15,
               bAlive ? White : Dim, -1, TEXT("Medium"), 61);
        if (!bAlive)
        {
            D.Text(BfLanguage::Text(TEXT("倒地 · 等待复活"), TEXT("DOWN · RESPAWNING")),
                   SquadRight - 9, Y + 4, 13, Dim, 1, TEXT("Condensed"), 88);
            continue;
        }
        const FLinearColor HealthColor = F.health[Slot] <= 30 ? Amber : Squad;
        D.Box(SquadX + 91, Y + 10, 30, 3, FrostBorder);
        D.Box(SquadX + 91, Y + 10, 30 * FMath::Clamp(F.health[Slot] / 100.f, 0.f, 1.f), 3, HealthColor);
        if (bNext)
        {
            D.Text(BfLanguage::Text(TEXT("[Q] 接管"), TEXT("[Q] SWAP")), SquadRight - 9, Y + 4, 13, Squad, 1,
                   TEXT("Condensed"), 52);
        }
    }

    // 临时提示从装备栏上方向上排。网络细节只在打开 F9 遥测时展示。
    const float BadgeY = NumberY - 43.f;
    if (Pawn) DrawGadgetBadge(D, *Pawn, Left, BadgeY);
    float PromptY = Pawn ? BadgeY - 27.f : NumberY - 34.f;
    if (F.has_ui_extras && F.health[Local])
    {
        const auto& Extra = F.ui_extras;
        if (Extra.can_vault_hint)
        {
            D.FeatherStripRight(Right, PromptY, 158, 22, White, .92f);
            D.Text(BfLanguage::Text(TEXT("[空格] 翻越"), TEXT("[SPACE] VAULT")), Right - 9, PromptY + 2, 15, White, 1,
                   TEXT("Medium"));
            PromptY -= 26;
        }
        if (Extra.slide_cooldown)
        {
            D.FeatherStripRight(Right, PromptY, 158, 22, Amber, .92f);
            D.Text(BfLanguage::Text(TEXT("滑铲冷却中"), TEXT("SLIDE COOLDOWN")), Right - 9, PromptY + 2, 14, Amber, 1,
                   TEXT("Medium"));
            D.Box(Right - 118, PromptY + 20, 116 * FMath::Clamp(Extra.slide_cooldown / 45.f, 0.f, 1.f), 2, Amber);
            PromptY -= 26;
        }
    }
    if (!bShowTelemetry)
    {
        return;
    }
    const auto Warning = [&](FStringView Label, FLinearColor Tint)
    {
        D.FeatherStripRight(Right, PromptY, 153, 22, Tint, 1.f);
        D.Text(Label, Right - 9, PromptY + 2, 14, Tint, 1, TEXT("Medium"), 116);
        PromptY -= 24;
    };
    if (F.rtt_ms > 100.f)
    {
        Warning(HudFormat(TEXT("延迟 %.0f 毫秒"), TEXT("RTT %.0f ms"), F.rtt_ms), F.rtt_ms > 200.f ? Crimson : Amber);
    }
    if (bPacketLoss)
    {
        Warning(BfLanguage::Text(TEXT("丢包"), TEXT("PACKET LOSS")), Crimson);
    }
    if (bRollingBack)
    {
        Warning(BfLanguage::Text(TEXT("回滚"), TEXT("ROLLBACK")), Amber);
    }
}
} // namespace BfHud
