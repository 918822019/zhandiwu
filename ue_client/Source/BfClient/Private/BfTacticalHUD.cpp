#include "BfTacticalHUD.h"
#include "BfCrosshair.h"
#include "BfHudCombat.h"
#include "BfHudMap.h"
#include "BfHudKit.h"
#include "BfHudScoreboard.h"
#include "BfContentCatalog.h"
#include "BfRenderDirectorActor.h"
#include "BfFirstPersonPawn.h"
#include "Camera/PlayerCameraManager.h"
#include "Engine/Canvas.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/PlayerController.h"
#include "InputCoreTypes.h"

// HUD 入口只协调视图与每帧状态，下面两块始终与窗口大小同步的内容保留在本文件。
using namespace BfHud;

namespace
{
// 以当前对局模式的起始票数为满宽。时钟和标题分两行，给四位数票数留出空间。
void DrawConquest(const FOverlay& D, const ABfRenderDirectorActor& Director, const SimMatchHudState& H,
                  double Now, uint32 Seconds)
{
    const auto& Map = BfContentCatalog::MapOrDefault(Director.GetCurrentMapId());
    const auto& Mode = BfContentCatalog::GetMode(Director.GetCurrentModeId());
    const float CX = D.W * .5f;
    D.Wash(CX - 251, 0, 502, 113, false);
    D.Text(FHudLabel(TEXT("%s · %s"), Map.Name(), Mode.Name()), CX, 4, 17, White, 0,
           TEXT("Condensed"), 142);
    D.Text(FHudLabel(TEXT("%02u:%02u"), Seconds / 60, Seconds % 60), CX, 24, 17, White, 0, TEXT("Condensed"));
    D.Text(FHudLabel(TEXT("%u"), H.tickets[0]), CX - 114, 3, 39, White, 0, TEXT("Condensed"), 76);
    D.Text(FHudLabel(TEXT("%u"), H.tickets[1]), CX + 114, 3, 39, White, 0, TEXT("Condensed"), 76);
    for (const float Sign : {-1.f, 1.f})
    {
        const float X = CX + Sign * 158.f;
        const FLinearColor Tint = Team(Sign < 0.f ? 0 : 1);
        D.Line(X + Sign * 3, 17, X - Sign * 2, 33, Tint, 3);
        D.Line(X + Sign * 9, 17, X + Sign * 4, 33, Opacity(Tint, .55f), 3);
    }
    // 票数条的坐标独立于用户设置的 HUD 大小。PIE 会在 Y=51..54 和离中心
    // 12..118 个逻辑单位的区域采样，检验两队的颜色是否真的出现在屏幕上。
    constexpr float Rail = 149;
    const float T0 = Rail * FMath::Clamp(float(H.tickets[0]) / Mode.StartingTickets, 0.f, 1.f);
    const float T1 = Rail * FMath::Clamp(float(H.tickets[1]) / Mode.StartingTickets, 0.f, 1.f);
    const FLinearColor Track(.012f, .022f, .026f, .84f);
    D.Box(CX - 5 - Rail, 49.5f, Rail, 7.f, Track);
    D.Box(CX + 5, 49.5f, Rail, 7.f, Track);
    D.Box(CX - 5 - T0, 50.5f, T0, 4.5f, Blue);
    D.Box(CX + 5, 50.5f, T1, 4.5f, Red);
    for (int32 I = 1; I < 4; ++I)
    {
        const float Offset = 5.f + Rail * .25f * I;
        D.Box(CX - Offset - .5f, 50, 1, 6, Opacity(Ink, .65f));
        D.Box(CX + Offset - .5f, 50, 1, 6, Opacity(Ink, .65f));
    }
    const int32 Count = FMath::Min<int32>(H.flag_count, SIM_MAX_FLAGS);
    for (int32 I = 0; I < Count; ++I)
    {
        const SimFlagHud& F = H.flags[I];
        const float X = CX + (I - (Count - 1) * .5f) * 44.f;
        const bool Contested = F.occupants[0] && F.occupants[1];
        if (I)
        {
            D.Line(X - 28, 78, X - 16, 78, Opacity(White, .38f));
        }
        const FLinearColor Tint = Contested ? Amber : Team(F.owner);
        D.Diamond(X, 78, 14, Tint);
        D.Text(FlagName(I), X, 68, 17, White, 0, TEXT("Condensed"));
        // 双方都在点内时菱形变为琥珀色，下方短线闪烁。其余时候菱形沿用归属色，占领进度条按 progress 的正负选颜色、按绝对值定长度。
        if (Contested)
        {
            D.Box(X - 7, 97, 14, 2, Opacity(Amber, .72f + .28f * FMath::Sin(float(Now * 6))));
        }
        else if (FMath::Abs(F.progress) > 0 && FMath::Abs(F.progress) < 100)
        {
            D.Box(X - 9, 97, 18, 2, Grid);
            D.Box(X - 9, 97, 18.f * FMath::Abs(F.progress) * .01f, 2, Team(F.progress > 0 ? 0 : 1));
        }
    }
}

// 遥测面板帮助调试联机。预测帧是本机提前算到的步数，插值帧是画面展示远端角色时用的步数。
// 有的核心版本不提供网络流量或往返时间（RTT），这种情况下给出明确的替代内容。
void DrawTelemetry(const FOverlay& D, const BfFrame& F)
{
    constexpr float X = 26, Y = 24;
    D.GlassPanel(X, Y, 252, 120, IceBlue, EAccentEdge::Left);
    D.Text(BfLanguage::Text(TEXT("调试信息   /   F9"), TEXT("TELEMETRY   /   F9")), X + 9, Y + 4, 16, Amber);
    D.Text(HudFormat(TEXT("预测帧 %u   /   插值帧 %u"), TEXT("Frame %u   /   Interp %u"), F.local_pred_tick,
                     F.remote_interp_tick),
           X + 9, Y + 27, 15, White);
    D.Text(HudFormat(TEXT("回滚 %llu 次   /   重演 %u 帧"), TEXT("Rollbacks %llu   /   Replayed %u"),
                     static_cast<unsigned long long>(F.rollback_count), F.last_replayed_ticks),
           X + 9, Y + 49, 15, White);
    if (F.rtt_ms >= 0)
    {
        D.Text(HudFormat(TEXT("确认帧 %u   /   延迟 %.1f 毫秒"), TEXT("ACK %u   /   RTT %.1f ms"), F.last_ack_tick,
                         F.rtt_ms),
               X + 9, Y + 71, 15, Dim);
    }
    else
    {
        D.Text(HudFormat(TEXT("确认帧 %u   /   延迟未知"), TEXT("ACK %u   /   RTT unavailable"), F.last_ack_tick),
               X + 9, Y + 71, 15, Dim);
    }
    if (F.has_ui_extras)
    {
        D.Text(HudFormat(TEXT("接收 %.1f   /   发送 %.1f 千比特/秒"), TEXT("RX %.1f   /   TX %.1f kbps"),
                         F.ui_extras.rx_kbps, F.ui_extras.tx_kbps),
               X + 9, Y + 93, 15, Dim, -1, TEXT("Regular"), 235);
    }
    else
    {
        D.Text(HudFormat(TEXT("上次重载 %.1f 毫秒"), TEXT("Last reload %.1f ms"), F.last_reload_ms), X + 9, Y + 93,
               15, Dim);
    }
}

}

// 打开主菜单时收起通讯轮盘、战术大地图和记分板，避免它们与 Slate 菜单叠在一起。
void ABfTacticalHUD::SetMenuOpen(bool bOpen)
{
    bMenuOpen = bOpen;
    if (bOpen)
    {
        Combat.RoseOpen = false;
        bFullMapOpen = false;
        bScoreboardOpen = false;
    }
}

// HUD 缩放用比例表示，1 为原始大小。非有限值回落到 1，其余值限制在 0.75 至 1.35。
void ABfTacticalHUD::SetHudScale(float Scale)
{
    HudScale = FMath::IsFinite(Scale) ? FMath::Clamp(Scale, .75f, 1.35f) : 1.f;
}

// 记录小地图是否跟随玩家水平朝向旋转，下次画小地图时传给投影函数。
void ABfTacticalHUD::SetMinimapRotate(bool bRotate)
{
    bMinimapRotate = bRotate;
}

// 切换本地调试面板的可见状态，使玩家设置与 F9 键能通过同一入口更新显示。
void ABfTacticalHUD::SetShowTelemetry(bool bShow)
{
    bShowTelemetry = bShow;
}

// 设置是否在三维视野上方绘制旗点和队友标记，不改变核心里的目标坐标。
void ABfTacticalHUD::SetShowWorldMarkers(bool bShow)
{
    bShowWorldMarkers = bShow;
}

// 记住选择的快捷消息和到期时刻，有有效世界时展示 2.5 秒；界面绘制可以在多帧内重复使用同一条消息。
void ABfTacticalHUD::ShowCommoToast(const FString& Message)
{
    ToastCommand = INDEX_NONE;
    CommoToast = Message;
    ToastUntil = GetWorld() ? GetWorld()->GetTimeSeconds() + 2.5 : 0.;
}

void ABfTacticalHUD::ShowCommoToast(int32 CommandIndex)
{
    if (!GetWorld()) return;
    const double Now = GetWorld()->GetTimeSeconds();
    if (!IssueCommoCommand(Combat, CommandIndex, Now, bToastDefend)) return;
    if (APlayerController* PC = GetOwningPlayerController())
    {
        if (ABfFirstPersonPawn* Pawn = Cast<ABfFirstPersonPawn>(PC->GetPawn())) Pawn->PlayRadioCue(true);
    }
    ToastCommand = CommandIndex;
    ToastUntil = Now + 2.5;
}

bool ABfTacticalHUD::IsEnemyRevealed(int32 Slot) const
{
    return Slot >= 0 && Slot < SIM_MAX_PLAYERS && GetWorld() && GetWorld()->GetTimeSeconds() < EnemyRevealUntil[Slot];
}

// 总览只放最新一条播报。NextKill 指向下次写入位置，往回退一格就是最近的记录。
FString ABfTacticalHUD::GetLatestKillText() const
{
    constexpr int32 Count = UE_ARRAY_COUNT(Combat.Kills);
    const auto& Kill = Combat.Kills[(Combat.NextKill + Count - 1) % Count];
    if (!GetWorld() || Kill.Until <= GetWorld()->GetTimeSeconds() || Kill.Shooter >= SIM_MAX_PLAYERS) return {};
    return FString::Printf(TEXT("%s %02d   %s   %s %02d"), CombatName(Kill.Shooter, Combat.LastLocal), int32(Kill.Shooter),
        BfLanguage::Text(TEXT("击杀"), TEXT("ELIMINATED")), CombatName(Kill.Target, Combat.LastLocal), int32(Kill.Target));
}

// 落地时才开始计时，避免提示在俯冲时被遮挡。接管队友与在队友身旁复活是两种操作。
void ABfTacticalHUD::ShowDeployToast(uint8 Id, bool bTakeover)
{
    using BfLanguage::Text;
    if (bTakeover) ShowCommoToast(Text(TEXT("已接管队友"), TEXT("SQUAD CONTROL")));
    else if (Id == 7) ShowCommoToast(Text(TEXT("已部署 · 小队队友"), TEXT("DEPLOYED · SQUAD")));
    else if (Id == 0) ShowCommoToast(Text(TEXT("已部署 · 大本营"), TEXT("DEPLOYED · HQ")));
    else ShowCommoToast(FString(Text(TEXT("已部署 · 据点 "), TEXT("DEPLOYED · FLAG "))) + FString::Chr(TCHAR('A' + Id - 1)));
    ToastUntil = GetWorld() ? GetWorld()->GetTimeSeconds() + 1.8 : 0.;
}

// 这是引擎每次绘制 HUD 时调用的入口。先确认有可用的画布和玩家控制器，再从导演读取核心结果，依次决定本次要画哪一层。
void ABfTacticalHUD::DrawHUD()
{
    Super::DrawHUD();
    APlayerController* PC = GetOwningPlayerController();
    if (!Canvas || !Canvas->Canvas || Canvas->ClipX <= 0 || Canvas->ClipY <= 0 || !PC)
    {
        return;
    }

    // GFrameCounter 标识当前引擎帧，在同一帧内只读取一次 HUD 快捷键。按住 Tab 决定计分板是否展开，N、M、F9 使用按下瞬间的事件。
    const bool bFirstDraw = LastDrawFrame != GFrameCounter;
    LastDrawFrame = GFrameCounter;
    if (bFirstDraw && !bMenuOpen)
    {
        if (PC->WasInputKeyJustPressed(EKeys::F9))
        {
            SetShowTelemetry(!bShowTelemetry);
        }
        if (PC->WasInputKeyJustPressed(EKeys::N))
        {
            MinimapZoomIndex = (MinimapZoomIndex + 1) % 3;
        }
        if (PC->WasInputKeyJustPressed(EKeys::M))
        {
            bFullMapOpen = !bFullMapOpen;
        }
        bScoreboardOpen = PC->IsInputKeyDown(EKeys::Tab);
    }

    // 导演是把核心数据送到画面上的场景对象。弱引用失效时再找一次，避免每帧遍历场景。
    if (!Director.IsValid())
    {
        for (TActorIterator<ABfRenderDirectorActor> It(GetWorld()); It; ++It)
        {
            Director = *It;
            break;
        }
        LastRenderSequence = 0;
        LastPredTick = 0;
        Combat.LastLocal = INDEX_NONE;
    }
    const FOverlay D(*this, *Canvas, HudScale);
    const float CX = D.W * .5f, CY = D.H * .5f;
    if (!Director.IsValid() || !Director->GetFrame().has_hud)
    {
        if (!bMenuOpen)
        {
            D.GlassPanel(CX - 112, 16, 224, 27, IceBlue, EAccentEdge::Top);
            D.Text(BfLanguage::Text(TEXT("正在同步对局数据"), TEXT("AWAITING MATCH STATE")), CX, 19, 17, Dim, 0);
        }
        return;
    }

    const auto& F = Director->GetFrame();
    const int32 Local = FMath::Clamp<int32>(F.hud.local_slot_id, 0, SIM_MAX_PLAYERS - 1);
    const double Now = GetWorld()->GetTimeSeconds();
    ABfFirstPersonPawn* Pawn = Cast<ABfFirstPersonPawn>(PC->GetPawn());
    // 同一份渲染数据只消费一次。更换核心或模拟步号倒退时清空旧状态，避免同名旗点沿用上一局的指令。
    const bool bNewMatch = Combat.LastLocal == INDEX_NONE || F.local_pred_tick < LastPredTick ||
                           LastCoreGeneration != Director->GetCoreGeneration();
    if (F.render_sequence != LastRenderSequence || bNewMatch)
    {
        if (bNewMatch || Combat.LastLocal != Local)
        {
            // 切换本地角色时清除属于上一视角的标记。新开比赛还需重置全场短期提示、环形消息及网络采样起点。
            FMemory::Memzero(EnemyRevealUntil);
            if (bNewMatch)
            {
                Combat = {};
                ToastUntil = 0;
                NetworkWindowStart = LossWarningUntil = RollbackWarningUntil = -1;
            }
        }
        LastRenderSequence = F.render_sequence;
        LastCoreGeneration = Director->GetCoreGeneration();
        LastPredTick = F.local_pred_tick;
        // 联机时用服务器画面对应的步号，途中加入也能看到已经过去的时间。每秒走 60 步。
        if (bNewMatch || !bPreviouslyMatchOver || !F.hud.match_over)
        {
            MatchSeconds = (Director->IsLocalSession() ? F.local_pred_tick : F.remote_interp_tick) / 60u;
        }
        UpdateEnemyReveals(F, Local, Now, EnemyRevealUntil);
        UpdateNetworkWarnings(F, Now, NetworkWindowStart, WindowDrops, WindowRollbacks, LossWarningUntil,
                              RollbackWarningUntil);
        const FCombatCues Cues = UpdateCombat(Combat, F, Local, Now);
        if (Pawn && !bMenuOpen && !F.hud.match_over)
        {
            if (Cues.Streak) Pawn->PlayStreakCue(Cues.Streak);
            if (Cues.bFlagChanged) Pawn->PlayRadioCue(false);
        }
        if (F.hud.match_over && !bPreviouslyMatchOver)
        {
            bFullMapOpen = false;
        }
        bPreviouslyMatchOver = F.hud.match_over != 0;
    }

    // 菜单打开时仍然接收新快照，但不在 Slate 菜单下绘制战斗信息。
    const bool bFighting = F.health[Local] && !F.hud.match_over;
    const bool bBattleView = !bMenuOpen && !bFullMapOpen && !bScoreboardOpen;
    if (bFirstDraw)
    {
        UpdateCommoRose(Combat, *PC, *this, bBattleView && bFighting, F.hud);
    }
    if (bMenuOpen)
    {
        return;
    }

    const EBfDeployPhase Phase = Pawn ? Pawn->GetDeployPhase() : EBfDeployPhase::Alive;
    if (!F.hud.match_over && (!F.health[Local] || Phase != EBfDeployPhase::Alive))
    {
        // 仍然接收上面的战局事件。倒地时只留票数和击杀播报，总览有自己的票数栏，避免重叠。
        bFullMapOpen = bScoreboardOpen = Combat.RoseOpen = false;
        if (Phase == EBfDeployPhase::Killcam || Phase == EBfDeployPhase::Alive)
        {
            DrawConquest(FOverlay(*this, *Canvas), *Director.Get(), F.hud, Now, MatchSeconds);
            DrawCombatFeedback(D, Combat, F, Local, Now);
        }
        return;
    }
    const bool Ads = Pawn && Pawn->IsAiming();
    // 准星跟随外观。即使目录给同一种外观分配了新编号，仍会显示正确的瞄准图案。
    const auto* Aimed = Ads ? BfContentCatalog::FindWeapon(F.hud.weapon) : nullptr;
    // 枪身收起的同一帧才显示圆形镜片，松开瞄准时两者也同步切换。
    const bool bScoped = Aimed && Aimed->VisualArchetype == TEXT("bolt_sniper") && Pawn->IsScopeReady();
    const bool bSpecialSight = bScoped || (Aimed && Aimed->VisualArchetype == TEXT("rocket_launcher"));
    const float Yaw =
        PC->PlayerCameraManager ? PC->PlayerCameraManager->GetCameraRotation().Yaw : PC->GetControlRotation().Yaw;
    const FOrderMarker Order = ActiveOrder(Combat, Now);
    if (bBattleView && bFighting)
    {
        if (bShowWorldMarkers)
        {
            DrawWorldMarkers(D, F, Local, *PC, Ads, Order);
        }
        if (bSpecialSight) DrawSight(D, bScoped);
        DrawCombatMask(D, Combat, F, Local, Yaw, Now);
    }

    // 另建一支只跟随窗口大小的画笔，即使用户放大了其他 HUD，票数栏仍在固定位置。
    DrawConquest(FOverlay(*this, *Canvas), *Director.Get(), F.hud, Now, MatchSeconds);
    // 票数条先画。接下来按计分板、全图、赛果的顺序检查，每个分支画完就返回，因此这一帧会省略常规装备与生命面板。
    if (bScoreboardOpen)
    {
        DrawScoreboard(D, F, Local);
        return;
    }
    if (bFullMapOpen)
    {
        DrawFullMap(D, *Director.Get(), F, Local, Yaw, EnemyRevealUntil, Now, Order);
        return;
    }
    if (F.hud.match_over)
    {
        DrawResults(D, F, Local);
        return;
    }

    DrawMapAndHealth(D, *Director.Get(), F, Local, Yaw, Combat.DirectionUntil > Now, bMinimapRotate, MinimapZoomIndex,
                     EnemyRevealUntil, Now, Order);
    DrawKit(D, *Director.Get(), F, Local, Now < LossWarningUntil, Now < RollbackWarningUntil, bShowTelemetry, Pawn);
    if (bFighting && !Combat.RoseOpen)
    {
        DrawShortcutHints(D);
    }
    if (bFighting)
    {
        DrawCaptureBanner(D, *Director.Get(), F, Local, Combat, Now);
    }

    // 菜单预览和实战共用一套样式。先画深色轮廓再叠玩家选定的颜色，特殊瞄准视图沿用自己的标线。
    if (bFighting && !Combat.RoseOpen && !bSpecialSight)
    {
        // 移动和开火都会推开四条短线。紧凑式缩短线段，十字点式保留一个不移动的中心点。
        const float Bloom = Pawn ? Pawn->GetCrosshairBloom() : 0.f;
        const float Move = Pawn ? Pawn->GetMoveFraction() : 0.f;
        const FBfCrosshair Sight(Pawn ? &Pawn->GetUserSettings() : nullptr, Ads, Move, Bloom);
        const FLinearColor Rim(.005f, .009f, .011f, .88f);
        for (int I : {-1, 1})
        {
            const float A = I * Sight.Gap, B = I * (Sight.Gap + Sight.Arm);
            D.Line(CX + A - I, CY, CX + B + I, CY, Rim, Sight.Width + 2.f);
            D.Line(CX, CY + A - I, CX, CY + B + I, Rim, Sight.Width + 2.f);
            D.Line(CX + A, CY, CX + B, CY, Sight.Color, Sight.Width);
            D.Line(CX, CY + A, CX, CY + B, Sight.Color, Sight.Width);
        }
        if (Sight.DotSize > 0.f)
        {
            const float Half = Sight.DotSize * .5f;
            D.Box(CX - Half - 1, CY - Half - 1, Sight.DotSize + 2, Sight.DotSize + 2, Rim);
            D.Box(CX - Half, CY - Half, Sight.DotSize, Sight.DotSize, Sight.Color);
        }
    }
    if (bFighting && Combat.HitUntil > Now && !Combat.RoseOpen)
    {
        const float R = Combat.HitHeadshot ? 16.f : 10.f;
        const auto Tint =
            Opacity(Combat.HitHeadshot ? Red : White, FMath::Min(1.f, float((Combat.HitUntil - Now) * 16.)));
        for (int32 I = -1; I <= 1; I += 2)
        {
            for (int32 J = -1; J <= 1; J += 2)
            {
                D.Line(CX + I * .48f * R, CY + J * .48f * R, CX + I * R, CY + J * R, Tint,
                       Combat.HitHeadshot ? 3.f : 2.f);
            }
        }
    }

    // 短暂消息最后画，避免被场景标记或角落面板盖住。
    DrawCombatFeedback(D, Combat, F, Local, Now);
    if (bFighting)
    {
        DrawCommoRose(D, Combat, F.hud);
    }
    if (ToastUntil > Now && !Combat.RoseOpen)
    {
        const float Y = D.ConquestBottom() + 82.f;
        D.GlassPanel(CX - 124, Y, 248, 27, Squad, EAccentEdge::Left);
        if (ToastCommand == INDEX_NONE) D.Text(*CommoToast, CX, Y + 3, 18, Squad, 0);
        else D.Text(CommoLabel(ToastCommand, bToastDefend), CX, Y + 3, 18, Squad, 0);
    }
    if (bShowTelemetry)
    {
        DrawTelemetry(D, F);
    }
}
