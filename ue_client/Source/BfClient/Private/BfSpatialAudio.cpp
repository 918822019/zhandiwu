// ============================================================================
// 文件导读：3D 空间脚步声与近身子弹呼啸声（Whiz）的计算实现
// ----------------------------------------------------------------------------
// 算法分两段：
//   1. 脚步声：追踪 18 米内所有其他存活地面士兵的水平位移，按蹲伏/站立步幅交替播左右脚。
//   2. 呼啸声：先记录本帧枪口火光的来源与方向，再检查 3.5 米内擦过的敌方高速弹迹。
// ============================================================================
#include "BfSpatialAudio.h"
#include "BfHarborAudio.h"
#include "BfShellCoreBridge.h"

void FBfSpatialAudio::Observe(FBfHarborMix& Mix, const bf::shell::BfFrame& Frame, int32 Local,
                              const FVector& Ear, const FVector& Right, float SlowStepCm)
{
    // 本机阵亡或比赛结束时清空所有追踪缓存，防止复活后瞬间产生误判。
    if (Local < 0 || Local >= SIM_MAX_PLAYERS || !Frame.health[Local] || Frame.hud.match_over)
    {
        for (auto& Walk : Walkers) Walk.bTracked = false;
        for (auto& Report : Reports) Report.Slot = INDEX_NONE;
        return;
    }
    // 第一段：周围士兵脚步声。水平位移决定步频，听者右向投影决定左右声道；传送、腾空或超出 18 米则重置。
    for (int32 Slot=0; Slot<SIM_MAX_PLAYERS; ++Slot)
    {
        auto& Walk = Walkers[Slot];
        const auto& Body = Frame.soldiers[Slot];
        const auto& XYZ = Body.position;
        const FVector Feet(XYZ[0],XYZ[1],XYZ[2]);
        const FVector Offset = Feet-Ear;
        if (Slot == Local || !Frame.health[Slot] || !Body.scale[0] || Frame.anim_id[Slot] >= 4 ||
            Offset.SizeSquared2D() > 1800.*1800. || FMath::Abs(Offset.Z) > 1800.)
        {
            Walk.bTracked = false;
            continue;
        }
        const FVector Delta = Feet-Walk.Last;
        Walk.Last = Feet;
        if (!Walk.bTracked || Delta.SizeSquared2D() > 125.*125. || FMath::Abs(Delta.Z) > 64.)
        {
            Walk.Distance = 0.f;
            Walk.bTracked = true;
            continue;
        }
        const bool bLow = Frame.stance[Slot] != 0;
        const float Stride = bLow ? 96.f : 145.f;
        Walk.Distance += float(Delta.Size2D());
        if (Walk.Distance < Stride) continue;
        Walk.Distance -= Stride;
        Walk.bLeft = !Walk.bLeft;
        const float Distance = float(Offset.Size());
        const float Pan = float(FVector::DotProduct(Right, Offset.GetSafeNormal2D()));
        const float Gain = (bLow ? .24f : .48f) * (1.f-FMath::SmoothStep(180.f,1800.f,Distance));
        Mix.Trigger(Walk.bLeft ? EHarborCue::LeftStep : EHarborCue::RightStep,
            Gain, Pan, .94f + .025f*(Slot%6), Distance);
    }

    // 第二段：记录所有阵营的枪口火光，供下方反查弹迹归属（避免把穿过友军身旁的弹迹误算成敌方）。
    for (uint32 I=0; I<Frame.fx_count; ++I)
    {
        const auto& E = Frame.fx[I];
        if (E.fx_type != SIM_FX_MUZZLE_FLASH || E.shooter_slot >= SIM_MAX_PLAYERS) continue;
        auto& Report = Reports[NextReport];
        NextReport = (NextReport+1) % SIM_MAX_FX_EVENTS;
        Report = {FVector(E.pos[0],E.pos[1],E.pos[2]),FVector(E.normal[0],E.normal[1],E.normal[2]).GetSafeNormal(),
                  Frame.local_pred_tick, E.shooter_slot, false};
    }
    // 遍历高速弹迹：若有限线段离耳朵不到 3.5 米且匹配到敌方开火记录，则触发一次近身呼啸音。
    for (uint32 I=0; I<Frame.projectile_count; ++I)
    {
        const auto& T = Frame.tracers[I];
        if (T.transform.scale[0] <= FMath::Max(300.f,SlowStepCm)) continue;
        const FVector A(T.tail[0],T.tail[1],T.tail[2]), B(T.head[0],T.head[1],T.head[2]);
        // 必须取有限线段的最近点；若当作无限直线会提前几帧听到尚在远处的呼啸声。
        const FVector Offset = FMath::ClosestPointOnSegment(Ear,A,B)-Ear;
        if (Offset.SizeSquared() >= 350.*350.) continue;
        const FVector Direction = (B-A).GetSafeNormal();
        FReport* Source = nullptr;
        double Best = 160.*160.;
        for (auto& Report : Reports)
        {
            if (Report.Slot == INDEX_NONE || Frame.local_pred_tick-Report.Tick > 36 ||
                FVector::DotProduct(Direction,Report.Direction) < .985) continue;
            const FVector Path = A-Report.Origin;
            const double Along = FVector::DotProduct(Path,Direction);
            if (Along < -75.) continue;
            const double Error = (Path-Direction*Along).SizeSquared();
            if (Error < Best)
            {
                Best = Error;
                Source = &Report;
            }
        }
        // 同一段飞行轨迹可能连续出现好几帧，播过一次后就置位 bPlayed 防止重复刷屏。
        if (!Source || Source->bPlayed || (Source->Slot&1) == (Local&1)) continue;
        Source->bPlayed = true;
        const float Distance = float(Offset.Size());
        const float Pan = float(FVector::DotProduct(Right, Offset.GetSafeNormal()));
        Mix.Trigger(EHarborCue::Whiz,.28f+.45f*(1.f-Distance/350.f),Pan,1.f,Distance);
    }
}
