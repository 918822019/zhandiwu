#include "BfHudCombat.h"
#include "BfContentCatalog.h"
#include "BfRenderDirectorActor.h"
#include "Engine/Canvas.h"
#include "GameFramework/PlayerController.h"
#include "InputCoreTypes.h"
#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#endif

namespace BfHud
{
// 这个文件有两类函数。Update 把短暂事件记在 HUD 里，Draw 在接下来的若干帧画出它。
// 例如收到一条击倒事件后要显示五秒，不能只在事件到达的那一帧显示。
constexpr FHudPhrase CommonCommands[] = {
    {TEXT("小队集合"), TEXT("REGROUP")},
    {TEXT("需要弹药"), TEXT("NEED AMMO")}
};

// 集合、要弹药等普通消息只留下短提示。新据点指令会替换上一个，原地易手不改变发令时的攻守语义。
bool IssueCommoCommand(FBfCombatHudState& State, int32 Id, double Now, bool& bDefend)
{
    if (Id < 0 || Id >= SIM_MAX_FLAGS + UE_ARRAY_COUNT(CommonCommands)) return false;
    bDefend = false;
    if (Id < SIM_MAX_FLAGS)
    {
        if (Id >= State.ObjectiveCount) return false;
        bDefend = State.Objectives[Id].Owner == State.LastLocal % 2;
        State.OrderFlag = Id;
        State.OrderUntil = Now + 30.;
    }
    return true;
}

// 三种视图共享一份指令。没有生效的指令时跳过脉动计算。
FOrderMarker ActiveOrder(const FBfCombatHudState& State, double Now)
{
    if (State.OrderFlag == INDEX_NONE || Now >= State.OrderUntil) return {INDEX_NONE, 0.f};
    const float Phase = float((State.OrderUntil - Now) * 2. * PI);
    return {State.OrderFlag, .5f + .5f * FMath::Cos(Phase)};
}

// 轮盘先排当前地图的据点，再排公共指令。用固定编号保存公共指令，换图后提示也不会串成另一个据点。
int32 CommoId(int32 Sector, int32 Flags)
{
    return Sector < Flags ? Sector : SIM_MAX_FLAGS + Sector - Flags;
}

FHudLabel CommoLabel(int32 Id, bool bDefend)
{
    if (Id >= SIM_MAX_FLAGS) return FHudLabel(TEXT("%s"), CommonCommands[Id - SIM_MAX_FLAGS].Get());
    return bDefend ? HudFormat(TEXT("防守 %c"), TEXT("DEFEND %c"), TCHAR('A' + Id))
                   : HudFormat(TEXT("进攻 %c"), TEXT("ATTACK %c"), TCHAR('A' + Id));
}

// 从新到旧保存击杀。新击杀进来时把旧记录往后挪一格，超出六秒的尾部直接舍弃。
// 例如 0、5、10 秒各一次，只会报两次双杀，不会把三次串成三杀。
static void RegisterKill(FBfCombatHudState& State, double Now)
{
    constexpr int32 Capacity = UE_ARRAY_COUNT(State.KillTimes);
    State.RecentKills = FMath::Min(State.RecentKills + 1, Capacity);
    for (int32 I = State.RecentKills - 1; I > 0; --I)
    {
        State.KillTimes[I] = State.KillTimes[I - 1];
        if (Now - State.KillTimes[I] > 6.) --State.RecentKills;
    }
    State.KillTimes[0] = Now;
    State.StreakUntil = State.RecentKills >= 2 ? Now + 1.8 : 0.;
}

// 地图刚加载时不播报初始归属。若新旧帧据点数量不同，就用新的列表重新建立基线。
static bool UpdateObjectives(FBfCombatHudState& State, const SimMatchHudState& Match, double Now)
{
    const int32 Count = FMath::Min<int32>(Match.flag_count, SIM_MAX_FLAGS);
    const bool bReset = Count != State.ObjectiveCount;
    if (bReset)
    {
        State.ObjectiveCount = Count;
        State.OrderFlag = INDEX_NONE;
        State.OrderUntil = 0.;
    }
    bool bChanged = false;
    for (int32 I = 0; I < Count; ++I)
    {
        auto& Objective = State.Objectives[I];
        const uint8 Owner = Match.flags[I].owner;
        if (bReset)
        {
            Objective.ReportUntil = 0.;
        }
        else if (Owner != Objective.Owner)
        {
            Objective.PreviousOwner = Objective.Owner;
            Objective.ReportUntil = Now + 2.2;
            bChanged = true;
        }
        Objective.Owner = Owner;
    }
    return bChanged;
}

// 从核心这一次返回的事件更新 HUD 短期状态。Now 与各提示的到期时间都按秒计算，画面可以在事件结束后保留一小段时间。
FCombatCues UpdateCombat(FBfCombatHudState& State, const BfFrame& F, int32 Local, double Now)
{
    FCombatCues Cues;
    Cues.bFlagChanged = UpdateObjectives(State, F.hud, Now);
    if (State.LastLocal != Local || !F.health[Local])
    {
        State.RecentKills = 0;
        State.StreakUntil = 0.;
    }
    // 切换到另一名队员时清除上一人对应的受伤方向、伤害文本和得分提示；全场击倒记录仍可作为公共动态展示。
    if (State.LastLocal != Local) {
        State.DirectionUntil = State.DamageTextUntil = State.HitUntil = 0;
        for (auto& Score : State.Scores) Score = {};
        State.LastLocal = Local;
        State.LastCaptures = F.hud.stats[Local].captures;
    }

    // 固定五个槽位循环写入，下一次下标对五取余。得分文本保留三秒，这些显示消息本身不会改写游戏积分。
    const auto AddScore = [&](const TCHAR* Chinese, const TCHAR* English) {
        State.Scores[State.NextScore] = { Now + 3., Chinese, English };
        State.NextScore = (State.NextScore + 1) % UE_ARRAY_COUNT(State.Scores);
    };
    const uint32 Captures = F.hud.stats[Local].captures;
    if (Captures > State.LastCaptures) AddScore(TEXT("占领 +250"), TEXT("CAPTURE +250"));
    State.LastCaptures = Captures;
    for (uint32 I = 0; I < F.fx_count; ++I) {
        const SimFxEvent& E = F.fx[I];
        if (E.fx_type == SIM_FX_PLAYER_KILL) {
            // 主动离场的事件没有攻击者，也没造成伤害，不要把它误报成一次环境击杀。
            if (E.shooter_slot == UINT8_MAX && !E.hit_zone && !F.fx_damage[I]) continue;
            // 击杀者和距离等个人复盘信息由 Pawn 在倒地那一帧保存。这里仅更新全场播报。
            State.Kills[State.NextKill] = { Now + 5., E.shooter_slot, E.target_slot, E.hit_zone == 1 };
            State.NextKill = (State.NextKill + 1) % UE_ARRAY_COUNT(State.Kills);
        }
        if (E.fx_type == SIM_FX_IMPACT_PLAYER && E.target_slot == Local) {
            const bool bShooterVisible = E.shooter_slot < SIM_MAX_PLAYERS && F.soldiers[E.shooter_slot].scale[0];
            const float* Source = bShooterVisible ? F.soldiers[E.shooter_slot].position.data() : E.pos;
            State.AttackerXY = FVector2D(Source[0], Source[1]);
            State.DirectionUntil = Now + .95;
        }
        if (E.shooter_slot != Local) continue;
        if (E.fx_type == SIM_FX_BUILDING_BREAK) AddScore(TEXT("摧毁建筑 +75"), TEXT("DEMOLITION +75"));
        if (E.target_slot >= SIM_MAX_PLAYERS || E.target_slot % 2 == Local % 2) continue;
        if (E.fx_type == SIM_FX_IMPACT_PLAYER || E.fx_type == SIM_FX_PLAYER_KILL) {
            State.HitHeadshot = E.hit_zone == 1;
            State.HitUntil = Now + (State.HitHeadshot ? .28 : .18);
        }
        if (E.fx_type == SIM_FX_IMPACT_PLAYER && F.fx_damage[I]) {
            // 连续命中落在同一提示时间内时合并伤害数字；上一条已过期则重新开始计算并清掉旧的命中部位标记。
            if (Now >= State.DamageTextUntil) {
                State.Damage = 0;
                State.DamageHeadshot = false;
            }
            State.Damage += F.fx_damage[I];
            State.DamageHeadshot |= E.hit_zone == 1;
            State.DamageTextUntil = Now + .7;
        }
        if (E.fx_type == SIM_FX_PLAYER_KILL) {
            if (F.health[Local])
            {
                RegisterKill(State, Now);
                if (State.RecentKills >= 2) Cues.Streak = State.RecentKills;
            }
            // 击杀计 100 分，爆头额外加 25 分，与计分板使用同一口径。
            if (E.hit_zone == 1) AddScore(TEXT("爆头击杀 +125"), TEXT("HEADSHOT KILL +125"));
            else AddScore(TEXT("击杀 +100"), TEXT("ELIMINATED +100"));
        }
    }
    return Cues;
}

// 画布坐标的 Y 向下，取负的余弦使角度零指向屏幕上方。方向图标和轮盘都复用这套角度约定。
FVector2D BearingVector(double Angle)
{
    return FVector2D(FMath::Sin(Angle), -FMath::Cos(Angle));
}

// 按观看者的本机槽号选择颜色：本人、本小队、其余友方和敌方各用不同颜色，特殊来源使用暗色。
FLinearColor ContactColor(int32 Slot, int32 Local)
{
    if (Slot >= SIM_MAX_PLAYERS) return Dim;
    if (Slot == Local) return Amber;
    if (Slot % 2 != Local % 2) return Crimson;
    return Slot / 8 == Local / 8 ? Squad : IceBlue;
}

// 让战斗画布和部署地图用同样的称呼，自己切换队员后，称呼也随当前槽号更新。
const TCHAR* CombatName(uint8 Slot, int32 Local)
{
    if (Slot >= SIM_MAX_PLAYERS) return BfLanguage::Text(TEXT("环境"), TEXT("WORLD"));
    if (Slot == Local) return BfLanguage::Text(TEXT("你"), TEXT("YOU"));
    if (Slot % 2 != Local % 2) return BfLanguage::Text(TEXT("敌军"), TEXT("ENEMY"));
    return Slot / 8 == Local / 8 ? BfLanguage::Text(TEXT("队友"), TEXT("SQUAD")) : BfLanguage::Text(TEXT("友军"), TEXT("ALLY"));
}

// 用左右各两片三角形拼出从中心到两翼的冰蓝渐变。入场时略微上浮，退场时整枚徽章一起变透明。
static void DrawStreak(const FOverlay& D, const FBfCombatHudState& State, double Now)
{
    if (State.RecentKills < 2 || Now >= State.StreakUntil) return;
    const float Remaining = float(State.StreakUntil - Now);
    const float Lift = FMath::SmoothStep(0.f, .16f, 1.8f - Remaining);
    const float Alpha = FMath::SmoothStep(0.f, .35f, Remaining);
    const float X = D.W * .5f, Y = D.H * .5f - 49.f - 6.f * Lift;
    const FLinearColor Center = Opacity(FLinearColor(.014f, .105f, .20f, .97f), Alpha);
    const FLinearColor Clear = Opacity(IceBlue, 0.f);
    const FLinearColor Accent = Opacity(State.RecentKills >= 4 ? Amber : IceBlue, Alpha);
    for (int32 Sign : {-1, 1})
    {
        const FVector2D A(X, Y - 15), B(X + Sign * 145, Y - 15);
        const FVector2D C(X + Sign * 134, Y + 15), E(X, Y + 15);
        D.ShadedTriangle(A, B, C, Center, Clear, Clear);
        D.ShadedTriangle(A, C, E, Center, Clear, Center);
        for (int32 I = 0; I < State.RecentKills; ++I)
        {
            const float Mark = X + Sign * (77 + 6 * I);
            D.Line(Mark, Y - 6, Mark - Sign * 4, Y + 6, Accent, 2.5f);
        }
    }
    constexpr FHudPhrase Tiers[] = {
        {TEXT("双杀"), TEXT("DOUBLE KILL")},
        {TEXT("三杀"), TEXT("TRIPLE KILL")},
        {TEXT("大杀特杀"), TEXT("KILLING SPREE")}
    };
    D.Text(Tiers[State.RecentKills - 2].Get(), X, Y - 12, 21, Opacity(White, Alpha), 0, TEXT("Bold"), 134);
}

// 按写入顺序从新到旧读取环形数组，跳过过期项目。击倒记录在右上方，当前玩家的伤害数字与加分文本靠近准星。
void DrawCombatFeedback(const FOverlay& D, const FBfCombatHudState& State, const BfFrame& F,
                        int32 Local, double Now)
{
    const auto ContactName = [Local](uint8 Slot) { return CombatName(Slot, Local); };
    constexpr int32 KillCount = UE_ARRAY_COUNT(State.Kills);
    const float Right = D.W - SideMargin;
    constexpr float CardWidth = 198.f, CardHeight = 24.f;
    const float SideRoom = D.W * .5f - 188.f * D.ViewportScale / D.S;
    float Y = SideRoom < CardWidth + SideMargin ? D.ConquestBottom() + 6.f : 22.f;
    // 亮天空会冲淡小字的颜色。整条播报共用深底和冰色细边，右侧窄条标明来源。
    // 字、图标、底和边框一起淡出，避免最后留下一格空框。
    const FLinearColor Backing(.009f, .021f, .033f, .93f);
    const FLinearColor Rim(.78f, .89f, .96f, .32f);
    for (int32 N = 1; N <= FMath::Min(4, KillCount); ++N) {
        const auto& Kill = State.Kills[(State.NextKill + KillCount - N) % KillCount];
        if (Kill.Until <= Now) continue;
        const float Remaining = float(Kill.Until - Now);
        const float EaseIn = FMath::SmoothStep(0.f,.14f,5.f-Remaining);
        const float Alpha = FMath::SmoothStep(0.f,.74f,Remaining)*(.52f+.48f*EaseIn);
        const float End = Right + 12.f*(1.f-EaseIn);
        const float IconX = End - CardWidth * .5f;
        const float IconY = Y + CardHeight * .5f;
        const FLinearColor Accent = Opacity(ContactColor(Kill.Shooter, Local), Alpha);
        D.GlassPanel(End - CardWidth, Y, CardWidth, CardHeight, Accent, EAccentEdge::Right,
                     Opacity(Backing, Alpha), Opacity(Rim, Alpha));
        if (Kill.Shooter >= SIM_MAX_PLAYERS)
        {
            D.Text(ContactName(Kill.Shooter), IconX - 14, Y + 4, 14, Accent, 1, TEXT("Medium"), 73);
        }
        else
        {
            D.Text(FHudLabel(TEXT("%s %02u"), ContactName(Kill.Shooter), uint32(Kill.Shooter)),
                   IconX - 14, Y + 4, 14, Accent, 1, TEXT("Medium"), 73);
        }
        if (Kill.Headshot)
        {
            D.VectorHeadshotIcon(IconX, IconY, 7, Opacity(Amber, Alpha));
        }
        else
        {
            D.VectorSkullIcon(IconX, IconY, 6, Opacity(White, Alpha));
        }
        D.Text(FHudLabel(TEXT("%s %02u"), ContactName(Kill.Target), uint32(Kill.Target)),
               IconX + 14, Y + 4, 14, Opacity(ContactColor(Kill.Target, Local), Alpha), -1, TEXT("Medium"), 73);
        Y += CardHeight + 3.f;
    }

    if (!F.health[Local] || State.RoseOpen) return;
    DrawStreak(D, State, Now);
    const float X = D.W * .5f + 36;
    Y = D.H * .5f + 25;
    if (State.DamageTextUntil > Now) {
        const float Alpha = FMath::Min(1.f, float(State.DamageTextUntil - Now) * 5.f);
        const TCHAR* Hit = State.DamageHeadshot ? BfLanguage::Text(TEXT("爆头"), TEXT("HEADSHOT")) : BfLanguage::Text(TEXT("命中"), TEXT("HIT"));
        D.Text(FHudLabel(TEXT("%s +%d"), Hit, State.Damage),
               X, Y, 22, Opacity(State.DamageHeadshot ? Amber : White, Alpha), -1, TEXT("Medium"));
    }
    Y += 26;
    constexpr int32 ScoreCount = UE_ARRAY_COUNT(State.Scores);
    for (int32 N = 1; N <= ScoreCount; ++N) {
        const auto& Score = State.Scores[(State.NextScore + ScoreCount - N) % ScoreCount];
        if (Score.Until <= Now) continue;
        const float Fade = FMath::SmoothStep(0.f,.5f,float(Score.Until-Now));
        const float Lift = 5.f * (1.f-FMath::SmoothStep(0.f,.20f,float(Now-Score.Until)+3.f));
        D.Box(X,Y+Lift+3,2,12,Opacity(Amber,Fade));
        D.Text(BfLanguage::Text(Score.Chinese, Score.English), X+7, Y+Lift, 15, Opacity(White,Fade),-1,TEXT("Medium"));
        Y += 20;
    }
}

// 用画布线段和三角形绘制本地观察视野的覆盖层。圆形视野的中间保持透明，玩家仍能看到下面的三维场景。
void DrawSight(const FOverlay& D, bool bSniper)
{
    const FVector2D Center(D.W * .5f, D.H * .5f);
    const auto Line = [&](float X, float Y, float U, float V, FLinearColor C, float Weight = 1.f) {
        D.Line(Center.X + X, Center.Y + Y, Center.X + U, Center.Y + V, C, Weight);
    };
    if (bSniper) {
        const float Radius = .41f * FMath::Min(D.W, D.H);
        const double Outer = Center.Size() * 1.01;
        const FLinearColor Black(.008f,.011f,.012f,.98f);
        FVector2D Prev = BearingVector(0);
        for (int32 I = 1; I <= 64; ++I) {
            const FVector2D Next = BearingVector(2. * PI * I / 64.);
            // 只用三角形盖住圆圈外侧，镜片中心保持透明。
            D.Triangle(Center + Prev * Radius, Center + Prev * Outer, Center + Next * Outer, Black);
            D.Triangle(Center + Prev * Radius, Center + Next * Outer, Center + Next * Radius, Black);
            Prev = Next;
        }
        Line(-Radius, 0, Radius, 0, Black);
        Line(0, -Radius, 0, Radius, Black);
        D.Text(BfLanguage::Text(TEXT("[Shift] 屏息"), TEXT("[Shift] HOLD BREATH")),
               Center.X + Radius * .23f, Center.Y + Radius * .66f, 14, White, 0, TEXT("Medium"), Radius * .40f);
        const float Step = Radius / 12;
        for (int32 Mil = -10; Mil <= 10; ++Mil) {
            const float Tick = Mil % 5 == 0 ? 6.f : 3.f;
            Line(Mil * Step, -Tick, Mil * Step, Tick, Black);
            Line(-Tick, Mil * Step, Tick, Mil * Step, Black);
        }
    } else {
        const FLinearColor Tint = Opacity(Squad, .90f);
        Line(-52, 0, -7, 0, Tint);
        Line(7, 0, 52, 0, Tint);
        Line(0, -11, 0, 0, Tint);
        for (int32 I = 1; I <= 4; ++I) {
            const float Drop = I * I * 4.f;
            const float Width = 22.f - I * 3.f;
            Line(-Width, Drop, Width, Drop, Tint);
            Line(0, Drop - 4, 0, Drop, Tint);
            D.Text(FHudLabel(TEXT("%d"), I * 50), Center.X + Width + 4, Center.Y + Drop - 5, 11, Tint);
        }
    }
}

// 瞄准视图由外层根据装备外观绘制。这里仅叠加低生命边缘和受伤方向。
void DrawCombatMask(const FOverlay& D, const FBfCombatHudState& State, const BfFrame& F,
                    int32 Local, float Yaw, double Now)
{
    if (!F.health[Local]) return;
    if (F.health[Local] <= 30) {
        const float Pulse = .7f + .3f * FMath::Sin(float(Now * 5));
        const float Pad = FMath::Min(D.W, D.H) * .11f;
        const FVector2D Outer[] = {{0,0}, {D.W,0}, {D.W,D.H}, {0,D.H}};
        const FVector2D Inner[] = {{Pad,Pad}, {D.W-Pad,Pad}, {D.W-Pad,D.H-Pad}, {Pad,D.H-Pad}};
        const FLinearColor Edge(.29f,.008f,.012f, .56f * Pulse), Clear = Opacity(Edge, 0);
        for (int32 I = 0; I < 4; ++I) {
            const int32 J = (I + 1) % 4;
            D.ShadedTriangle(Outer[I], Outer[J], Inner[J], Edge, Edge, Clear);
            D.ShadedTriangle(Outer[I], Inner[J], Inner[I], Edge, Clear, Clear);
        }
    }
    if (State.DirectionUntil > Now) {
        const auto& P = F.soldiers[Local].position;
        const FVector2D Offset = State.AttackerXY - FVector2D(P[0], P[1]);
        if (Offset.IsNearlyZero()) return;
        const double Angle = FMath::Atan2(Offset.Y, Offset.X) - FMath::DegreesToRadians(Yaw);
        const FVector2D Center(D.W * .5f, D.H * .5f);
        const FLinearColor C = Opacity(Red, FMath::Min(1.f, float(State.DirectionUntil - Now) / .95f));
        FVector2D Prev = Center + BearingVector(Angle - .37) * 72.;
        for (int32 I = 1; I <= 12; ++I) {
            const FVector2D Next = Center + BearingVector(Angle - .37 + I * .74 / 12.) * 72.;
            D.Line(Prev.X, Prev.Y, Next.X, Next.Y, C, 4.f);
            Prev = Next;
        }
    }
}

// 旗点位于核心的米制 Y 向上空间。先将 Z、X、Y 依次放入 UE 的 X、Y、Z，再乘 100 转为厘米。
FVector FlagWorldPosition(const SimFlagHud& Flag)
{
    return FVector(Flag.center[2] * 100., Flag.center[0] * 100., Flag.center[1] * 100.);
}

// 读取玩家视点，把旗点和队友的世界位置投影到屏幕。前方标记需落在预留边距之内，越界旗点则用边缘箭头指示方向。
void DrawWorldMarkers(const FOverlay& D, const BfFrame& F, int32 Local, APlayerController& PC, bool bAiming,
                      const FOrderMarker& Order)
{
    FVector Eye;
    FRotator Rotation;
    PC.GetPlayerViewPoint(Eye, Rotation);
    const FVector Forward = Rotation.Vector();
    const FVector Right = Rotation.RotateVector(FVector::RightVector);
    const FVector Up = Rotation.RotateVector(FVector::UpVector);
    const FVector2D Center(D.W * .5f, D.H * .5f);
    const float Top = D.ConquestBottom() + 16.f, Bottom = D.H - 54.f, Side = 42.f;
    const auto MarkerAlpha = [bAiming](float DistToCenter) {
        return bAiming ? .20f : FMath::Lerp(.20f, 1.f, FMath::SmoothStep(75.f, 130.f, DistToCenter));
    };
    const auto InViewport = [&](const FVector2D& P) {
        if (P.X < Side || P.X > D.W-Side || P.Y < Top || P.Y > Bottom) return false;
        // 小队名单位于小地图上方，这两块区域都要让出。
        if (P.X<238 && P.Y>D.H-380) return false;
        if (P.X>D.W-270 && P.Y>D.H-336) return false;
        return true;
    };
    // 记录已放好的旗点位置。若另一面旗正好挡住它，就尝试上移，仍放不下才略过。
    FVector2D Placed[SIM_MAX_FLAGS]{};
    int32 PlacedCount=0;
    const auto Crowded=[&](FVector2D Candidate) {
        for(int32 K=0;K<PlacedCount;++K)
            if (FMath::Abs(Placed[K].X-Candidate.X)<39. && FMath::Abs(Placed[K].Y-Candidate.Y)<49.)
                return true;
        return false;
    };
    const int32 Count = FMath::Min<int32>(SIM_MAX_FLAGS, F.hud.flag_count);
    const auto& Me = F.soldiers[Local].position;
    const FVector LocalWorld(Me[0], Me[1], Me[2]);
    // 优先放置正在执行指令的据点，视角重叠时让其他旗点避开它。
    for (int32 N = 0; N < Count; ++N) {
        const int32 I = Order.Flag >= 0 ? (Order.Flag + N) % Count : N;
        const SimFlagHud& Flag = F.hud.flags[I];
        const FVector Base = FlagWorldPosition(Flag);
        // 标记抬高 250 厘米，让菱形出现在旗点上方。Canvas 投影给出屏幕坐标，再除以 HUD 的缩放系数，就能用同一套布局坐标检查边距。
        const FVector World = Base + FVector(0, 0, 250);
        const FVector Ray = World - Eye;
        const bool Front = FVector::DotProduct(Ray, Forward) > 0;
        const FVector Screen = D.Surface.Project(World);
        FVector2D P(Screen.X / D.S, Screen.Y / D.S);
        const bool bInside = Front && InViewport(P);
        const FLinearColor Tint = Flag.occupants[0] && Flag.occupants[1] ? Amber : Flag.owner > 1 ? White : Team(Flag.owner);
        if (!bInside) {
            FVector2D Dir = Front ? P - Center : FVector2D(FVector::DotProduct(Ray, Right), -FVector::DotProduct(Ray, Up));
            if (!Front && FMath::Abs(Dir.X) < Ray.Size() * .05) Dir.Y = FMath::Max(FMath::Abs(Dir.Y), 1.);
            Dir.Normalize();
            if (Dir.IsNearlyZero()) Dir = FVector2D(0, 1);
            // 从屏幕中心沿指示方向向外走，TX、TY 分别算出遇到左右边界和上下边界所需的距离。取较小值，箭头就落在先碰到的那条边上。
            const double TX = (Center.X - Side) / FMath::Max(FMath::Abs(Dir.X), .0001);
            const double TY = (Dir.Y < 0 ? Center.Y - Top : Bottom - Center.Y) / FMath::Max(FMath::Abs(Dir.Y), .0001);
            P = Center + Dir * FMath::Min(TX, TY);
            if (P.X<238) P.Y=FMath::Min(P.Y,double(D.H-380));
            if (P.X>D.W-270) P.Y=FMath::Min(P.Y,double(D.H-336));
            if (Crowded(P)) continue;
            Placed[PlacedCount++]=P;
            const FVector2D Normal(-Dir.Y, Dir.X);
            const FLinearColor EdgeColor = Opacity(Tint, MarkerAlpha(float((P - Center).Size())));
            if (I == Order.Flag) Order.Draw(D, P - Dir * 14., 10, EdgeColor.A);
            D.Triangle(P + Dir * 10., P - Dir * 2. + Normal * 5., P - Dir * 2. - Normal * 5., EdgeColor);
            D.Text(FlagName(I), P.X - Dir.X * 14, P.Y - Dir.Y * 14 - 7, 16, EdgeColor, 0, TEXT("Condensed"));
            continue;
        }
        const float DistToCenter = float((P - Center).Size());
        if (DistToCenter<26.f)
        {
            // 准星正对目标时，把指令挪到准星上方，保留中心视野。
            if (I != Order.Flag) continue;
            P.Y = Center.Y - 109.;
        }
        for (int32 Offset=0; Offset<2 && Crowded(P); ++Offset) P.Y-=50.;
        if (Crowded(P) || P.Y<Top) continue;
        Placed[PlacedCount++]=P;
        const float Alpha = MarkerAlpha(DistToCenter);
        D.Diamond(P.X, P.Y, 12, Tint, Alpha);
        if (I == Order.Flag) Order.Draw(D, P, 12, bAiming ? .5f : 1.f);
        D.Text(FlagName(I), P.X, P.Y - 9, 16, Opacity(White, Alpha), 0, TEXT("Condensed"));
        D.Box(P.X - 12, P.Y + 15, 24, 2, Opacity(GlassDark, Alpha));
        D.Box(P.X - 12, P.Y + 15, 24 * FMath::Clamp(FMath::Abs(int32(Flag.progress)) / 100.f, 0.f, 1.f), 2,
              Opacity(Team(Flag.progress > 0 ? 0 : 1), .72f * Alpha));
        if (DistToCenter >= 75.f) {
            const int32 Distance = FMath::RoundToInt(FVector::Distance(Base, LocalWorld) / 100.);
            D.Text(HudFormat(TEXT("%d米"),TEXT("%dm"),Distance), P.X, P.Y + 19, 13, Opacity(White, Alpha), 0, TEXT("Medium"));
        }
    }
    // 队伍由槽号奇偶区分，每次加 2 就只会遍历本队。队友标记跳过自己、阵亡者和不可见模型，只有屏幕内的同小队队友才额外显示 SQUAD 字样。
    for (int32 Slot = Local % 2; Slot < SIM_MAX_PLAYERS; Slot += 2) {
        const auto& S = F.soldiers[Slot];
        if (Slot == Local || !F.health[Slot] || !S.scale[0]) continue;
        const FVector World(S.position[0], S.position[1], S.position[2] + 194.f);
        if (FVector::DotProduct(World - Eye, Forward) <= 0) continue;
        const FVector Screen = D.Surface.Project(World);
        const FVector2D P(Screen.X / D.S, Screen.Y / D.S);
        if (!InViewport(P) || Crowded(P)) continue;
        const bool bSquad = Slot / 8 == Local / 8;
        const float DistToCenter = float((P - Center).Size());
        const float Alpha = MarkerAlpha(DistToCenter);
        const FLinearColor C = bSquad ? Squad : IceBlue;
        D.Diamond(P.X, P.Y, bSquad ? 5.f : 3.5f, C, Alpha);
        if (bSquad && DistToCenter >= 75.f)
            D.Text(BfLanguage::Text(TEXT("队友"), TEXT("SQUAD")), P.X, P.Y - 21, 12, Opacity(C, Alpha), 0);
        if (F.health[Slot] < 100) {
            D.Box(P.X - 10, P.Y + 7, 20, 2, Opacity(GlassDark, Alpha));
            D.Box(P.X - 10, P.Y + 7, F.health[Slot] * .2f, 2, Opacity(C, Alpha));
        }
    }
}

// 同一时刻可能有多个据点变色。先数仍在显示的消息，再把整行平分，保证每条战报都不挤到票数或两侧面板。
static bool DrawObjectiveReports(const FOverlay& D, const FBfCombatHudState& State, int32 Ally, double Now)
{
    int32 Count = 0;
    for (int32 I = 0; I < State.ObjectiveCount; ++I)
        if (State.Objectives[I].ReportUntil > Now) ++Count;
    if (!Count) return false;

    const float Pitch = FMath::Min(272.f, (D.W - 458.f) / Count);
    float X = .5f * (D.W - (Count - 1) * Pitch);
    const float Y = D.ConquestBottom() + 7.f;
    for (int32 I = 0; I < State.ObjectiveCount; ++I)
    {
        const auto& Objective = State.Objectives[I];
        if (Objective.ReportUntil <= Now) continue;
        const float Remaining = float(Objective.ReportUntil - Now);
        const float Alpha = FMath::SmoothStep(0.f, .3f, Remaining);
        const bool bTaken = Objective.Owner == Ally;
        const bool bLost = Objective.PreviousOwner == Ally;
        const bool bNeutral = Objective.Owner == UINT8_MAX;
        const FLinearColor Color = Opacity(bTaken ? IceBlue : bLost || !bNeutral ? Crimson : Amber, Alpha);
        const TCHAR* Status = bTaken ? BfLanguage::Text(TEXT("我方夺取"), TEXT("CAPTURED")) :
                              bLost ? BfLanguage::Text(TEXT("我方失守"), TEXT("LOST")) :
                              bNeutral ? BfLanguage::Text(TEXT("已中立"), TEXT("NEUTRALIZED")) :
                                         BfLanguage::Text(TEXT("敌方夺取"), TEXT("ENEMY TOOK"));
        D.GlassPanel(X - Pitch * .5f + 2, Y, Pitch - 4, 29, Color, EAccentEdge::Top,
                     Opacity(GlassDark, Alpha), Opacity(FrostBorder, Alpha));
        if (Pitch < 93.f)
        {
            D.Text(FHudLabel(TEXT("%c %c"), bTaken ? '+' : bLost || !bNeutral ? '-' : '=', 'A' + I),
                   X, Y + 4, 18, Color, 0, TEXT("Bold"), Pitch - 8);
        }
        else
        {
            D.Text(FHudLabel(TEXT("%s  %c"), Status, 'A' + I), X, Y + 4, 18, Color, 0, TEXT("Bold"), Pitch - 16);
        }
        X += Pitch;
    }
    return true;
}

// 地图可以为每个据点单独设置占领半径。旧版核心没有提供该值时，才回退到本局模式的默认值。
void DrawCaptureBanner(const FOverlay& D, const ABfRenderDirectorActor& Director, const BfFrame& F,
                       int32 Local, FBfCombatHudState& State, double Now)
{
    const auto& Me = F.soldiers[Local].position;
    const FVector Position(Me[0], Me[1], Me[2]);
    const SimMapInfo& Map = Director.GetMapInfo();
    const int32 Ally = Local % 2;
    const bool bCompact = DrawObjectiveReports(D, State, Ally, Now);
    if (State.RoseOpen) return;
    for (int32 I = 0; I < FMath::Min<int32>(SIM_MAX_FLAGS, F.hud.flag_count); ++I) {
        const SimFlagHud& Flag = F.hud.flags[I];
        const float Meters = I < Map.flag_count ? Map.flag_radii[I] : 0.f;
        const float Radius = Meters > 0.f && FMath::IsFinite(Meters) ? Meters
            : BfContentCatalog::GetMode(Director.GetCurrentModeId()).CaptureRadiusM;
        // 核心以米记录半径，画面坐标使用厘米。只比较水平距离，楼层高度不影响提示。
        if (FVector::DistSquared2D(Position, FlagWorldPosition(Flag)) > FMath::Square(100. * Radius)) continue;
        const bool bContested = Flag.occupants[0] && Flag.occupants[1];
        const TCHAR* Status = bContested ? BfLanguage::Text(TEXT("激烈争夺"), TEXT("CONTESTED")) :
            Flag.owner == Ally ? BfLanguage::Text(TEXT("已控制"), TEXT("CONTROLLED")) : BfLanguage::Text(TEXT("正在夺取"), TEXT("CAPTURING"));
        const FLinearColor Tint = bContested ? Amber : Team(Ally);
        // 收到易手战报时，原来的两行并成一行，把顶部位置让给战报，进度条仍保持在原位。
        const float X = D.W * .5f, Y = D.ConquestBottom() + 8.f;
        D.GlassPanel(X - 111, Y + (bCompact ? 31 : 0), 222, bCompact ? 33 : 64, Tint, EAccentEdge::Top);
        D.Text(FHudLabel(TEXT("%s %c"), Status, TCHAR('A' + I)), X - (bCompact ? 52 : 0),
               Y + (bCompact ? 35 : 5), bCompact ? 15 : 21, Tint, 0, TEXT("Medium"), bCompact ? 100 : 200);
        D.Text(HudFormat(TEXT("友军 %d  :  %d 敌军"), TEXT("ALLY %d  :  %d ENEMY"), int32(Flag.occupants[Ally]), int32(Flag.occupants[1 - Ally])),
               X + (bCompact ? 52 : 0), Y + (bCompact ? 35 : 32), 15, White, 0, TEXT("Regular"), bCompact ? 100 : 200);

        const float Target = FMath::Clamp(Flag.progress / 100.f, -1.f, 1.f);
        const double Elapsed = Now - State.BannerTime;
        if (State.BannerFlag != I || Elapsed < 0. || Elapsed > .25)
            State.BannerProgress = Target;
        else
            State.BannerProgress = FMath::Lerp(State.BannerProgress, Target, 1.f - FMath::Exp(-16.f * float(Elapsed)));
        State.BannerFlag = I;
        State.BannerTime = Now;
        D.Box(X - 96, Y + 55, 192, 3, FrostBorder);
        D.Box(X - 96, Y + 55, 192 * FMath::Abs(State.BannerProgress), 3, Team(State.BannerProgress >= 0 ? 0 : 1));
        return;
    }
    State.BannerFlag = INDEX_NONE;
}

// V 刚按下时打开轮盘。根据指针方向和实际扇区数选中指令，松开 V 或按下左键确认。
void UpdateCommoRose(FBfCombatHudState& State, APlayerController& PC, ABfTacticalHUD& Hud,
                     bool bAllowed, const SimMatchHudState& Match)
{
    if (!bAllowed) {
        State.RoseOpen = false;
        return;
    }
    if (PC.WasInputKeyJustPressed(EKeys::V)) {
        State.RoseCursor = FVector2D(0, -1);
        State.RoseSector = 0;
        State.RoseOpen = true;
    }
    if (!State.RoseOpen) return;
    const int32 Flags = FMath::Min<int32>(SIM_MAX_FLAGS, Match.flag_count);
    const int32 Count = Flags + UE_ARRAY_COUNT(CommonCommands);
    // 游戏会把鼠标锁在视口内，因此用本帧鼠标移动了多少来控制轮盘指针。
    float DX = 0, DY = 0;
    PC.GetInputMouseDelta(DX, DY);
    State.RoseCursor = (State.RoseCursor + FVector2D(DX, -DY)).GetClampedToMaxSize(65.);
    if (!State.RoseCursor.IsNearlyZero()) {
        const double Bearing = FMath::Atan2(State.RoseCursor.X, -State.RoseCursor.Y);
        const int32 Sector = FMath::RoundToInt(Bearing / (2. * PI / Count));
        State.RoseSector = (Sector + Count) % Count;
    }
    if (!PC.IsInputKeyDown(EKeys::V) || PC.WasInputKeyJustPressed(EKeys::LeftMouseButton)) {
        Hud.ShowCommoToast(CommoId(State.RoseSector % Count, Flags));
        State.RoseOpen = false;
    }
}

// 分区数量随地图变化。绘制和选中使用同一套角度，英文长标签按每个扇区的可用宽度缩放。
void DrawCommoRose(const FOverlay& D, const FBfCombatHudState& State, const SimMatchHudState& Match)
{
    if (!State.RoseOpen) return;
    const int32 Flags = FMath::Min<int32>(SIM_MAX_FLAGS, Match.flag_count);
    const int32 Count = Flags + UE_ARRAY_COUNT(CommonCommands);
    const double Step = 2. * PI / Count;
    const FVector2D Center(D.W * .5f, D.H * .5f);
    for (int32 I = 0; I < Count; ++I) {
        const bool bSelected = I == State.RoseSector;
        const double Angle = I * Step;
        const FLinearColor Rim = bSelected ? IceBlue : FrostBorder;
        const FLinearColor Fill = bSelected ? FLinearColor(.055f,.24f,.36f,.87f) : GlassDark;
        FVector2D Prev = BearingVector(Angle - Step * .5 + .018);
        for (int32 J = 1; J <= 8; ++J) {
            const FVector2D Next = BearingVector(Angle - Step * .5 + .018 + (Step - .036) * J / 8.);
            const FVector2D OuterA = Center + Prev * 145., OuterB = Center + Next * 145.;
            const FVector2D InnerA = Center + Prev * 38., InnerB = Center + Next * 38.;
            D.ShadedTriangle(InnerA, OuterA, OuterB, GlassDark, Fill, Fill);
            D.ShadedTriangle(InnerA, OuterB, InnerB, GlassDark, Fill, GlassDark);
            D.Line(OuterA.X, OuterA.Y, OuterB.X, OuterB.Y, Rim, bSelected ? 2.f : 1.f);
            Prev = Next;
        }
        const FVector2D P = Center + BearingVector(Angle) * 101.;
        const bool bDefend = I < Flags && Match.flags[I].owner == Match.local_slot_id % 2;
        D.Text(CommoLabel(CommoId(I, Flags), bDefend), P.X, P.Y - 9, 17, bSelected ? White : Dim, 0,
               TEXT("Medium"), FMath::Min(80.f, 520.f / Count));
    }
}
} // namespace BfHud

#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS
// 只给战斗状态机喂入小段已知事件，验证时间边界。使用独立帧，不改变正在试玩的角色或服务器数据。
void BfVerifyCombatState(FAutomationTestBase& Test)
{
    using namespace BfHud;
    auto F = MakeUnique<BfFrame>();
    FBfCombatHudState State;
    F->health[0] = F->health[2] = 100;
    F->hud.flag_count = 3;
    F->hud.flags[1].owner = UINT8_MAX;
    Test.TestFalse(TEXT("首次读取三据点地图不播报"), UpdateCombat(State, *F, 0, 0.).bFlagChanged);
    bool bDefend = false;
    Test.TestTrue(TEXT("已控制的 A 点显示防守"), IssueCommoCommand(State, 0, 1., bDefend) && bDefend);
    Test.TestTrue(TEXT("中立的 B 点显示进攻"), IssueCommoCommand(State, 1, 2., bDefend) && !bDefend);
    Test.TestFalse(TEXT("三据点轮盘不可选 E"), IssueCommoCommand(State, 4, 3., bDefend));
    Test.TestTrue(TEXT("重新集合不覆盖据点标记，满三十秒过期"),
                  IssueCommoCommand(State, CommoId(3, 3), 4., bDefend) &&
                  ActiveOrder(State, 31.99).Flag == 1 && ActiveOrder(State, 32.).Flag == INDEX_NONE);

    F->hud.flag_count = 5;
    Test.TestFalse(TEXT("五据点重建基线"), UpdateCombat(State, *F, 0, 5.).bFlagChanged);
    Test.TestTrue(TEXT("五据点可以选 E 且公共指令编号不变"),
                  ActiveOrder(State, 5.).Flag == INDEX_NONE && CommoId(5, 5) == CommoId(3, 3) &&
                  IssueCommoCommand(State, CommoId(4, 5), 5., bDefend) && State.OrderFlag == 4);
    F->hud.flags[1].owner = 0;
    F->hud.flags[4].owner = 1;
    Test.TestTrue(TEXT("同时夺取和失去据点各保留 2.2 秒，静止帧不重复播报"),
                  UpdateCombat(State, *F, 0, 6.).bFlagChanged &&
                  FMath::IsNearlyEqual(State.Objectives[1].ReportUntil, 8.2) &&
                  FMath::IsNearlyEqual(State.Objectives[4].ReportUntil, 8.2) &&
                  !UpdateCombat(State, *F, 0, 6.1).bFlagChanged);

    // 0 号为本机，偶数为友军。第 10 秒的击杀在第 20 秒已离开六秒窗口。
    F->fx_count = 1;
    F->fx[0].fx_type = SIM_FX_PLAYER_KILL;
    const auto Kill = [&](uint8 Target, double Time)
    {
        F->fx[0].target_slot = Target;
        return UpdateCombat(State, *F, 0, Time).Streak;
    };
    Test.TestTrue(TEXT("友军不计入连杀"), Kill(2, 9.) == 0 && Kill(1, 10.) == 0);
    Test.TestTrue(TEXT("六秒滑动窗口内累计双杀、三杀及四杀"),
                  Kill(3, 15.) == 2 && Kill(5, 20.) == 2 && Kill(7, 20.5) == 3 &&
                  Kill(9, 21.) == 4 && Kill(11, 21.) == 4);
    Test.TestTrue(TEXT("超过六秒单次击杀不播报"), Kill(13, 27.01) == 0);
    F->fx_count = 0;
    UpdateCombat(State, *F, 2, 27.2);
    Test.TestTrue(TEXT("接管队友清空个人连杀"), State.RecentKills == 0 && State.StreakUntil == 0.);
}
#endif
