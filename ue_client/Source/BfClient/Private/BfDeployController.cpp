#include "BfDeployController.h"
#include "BfContentCatalog.h"
#include "BfRenderDirectorActor.h"
#include "BfTacticalHUD.h"
#include "BfViewportOverlayHost.h"
#include "Camera/CameraComponent.h"
#include "GameFramework/PlayerController.h"
#include "InputCoreTypes.h"

FBfDeployController::FBfDeployController(ABfFirstPersonPawn& InPawn, const TObjectPtr<UCameraComponent>& InCamera,
                                         const TWeakObjectPtr<ABfTacticalHUD>& InHUD, FBfViewportOverlayHost& InOverlays)
    : Pawn(InPawn), Camera(InCamera), AppliedHUD(InHUD), Overlays(InOverlays)
{
}

// 第一个键对应编号 0。等 UE 已经初始化好按键名称后，首次查询时再建表。
const std::array<FKey, 9>& FBfDeployController::WeaponKeys()
{
    static const std::array<FKey, 9> Keys{
        EKeys::One, EKeys::Two, EKeys::Three, EKeys::Four, EKeys::Five,
        EKeys::Six, EKeys::Seven, EKeys::Eight, EKeys::Nine};
    return Keys;
}

// 先看输入和选点。地图上的 0 是大本营，1 到 6 依次对应可部署的据点，7 留给小队。
bool FBfDeployController::CanVoluntarilyRedeploy() const
{
    const auto* Director = Pawn.GetDirector();
    if (!Director || DeployPhase != EBfDeployPhase::Alive || ConfirmWait > 0.f) return false;
    const auto& F = Director->GetFrame();
    return F.has_hud && !F.hud.match_over && F.hud.local_slot_id < SIM_MAX_PLAYERS && F.health[F.hud.local_slot_id];
}

bool FBfDeployController::CanTakeOverSquad() const
{
    const auto* Director = Pawn.GetDirector();
    if (!Director) return false;
    const auto& F = Director->GetFrame();
    return F.has_hud && !F.hud.match_over && F.has_ui_extras && F.ui_extras.squad_next_slot < SIM_MAX_PLAYERS;
}

EBfSpawnStatus FBfDeployController::GetSpawnStatus(uint8 Id) const
{
    const auto* Director = Pawn.GetDirector();
    if (!Director) return EBfSpawnStatus::Unavailable;
    const auto& F = Director->GetFrame();
    if (!F.has_hud || F.hud.match_over) return EBfSpawnStatus::Unavailable;
    if (Id == 0) return EBfSpawnStatus::Available;
    if (Id == 7) return CanTakeOverSquad() ? EBfSpawnStatus::Available : EBfSpawnStatus::Unavailable;
    if (Id > 6 || Id > F.hud.flag_count) return EBfSpawnStatus::Unavailable;

    const auto& Flag = F.hud.flags[Id - 1];
    const int32 Team = F.hud.local_slot_id % 2;
    // 己方旗圈里只要还有敌人，核心就不会让人出生，即使此时没有友军留守。
    if (Flag.occupants[1 - Team] && (Flag.owner == Team || Flag.occupants[Team])) return EBfSpawnStatus::Contested;
    if (Flag.owner > 1) return EBfSpawnStatus::Neutral;
    return Flag.owner == Team ? EBfSpawnStatus::Available : EBfSpawnStatus::Enemy;
}

namespace
{
// 士兵和镜头已经换成 UE 厘米坐标，可以直接依次读取三个分量。
FVector RenderPoint(const std::array<float, 3>& Point)
{
    return FVector(Point[0], Point[1], Point[2]);
}
}

FVector FBfDeployController::GetSpawnPosition(uint8 Id) const
{
    const auto* Director = Pawn.GetDirector();
    if (!Director) return KillerRecap.DeathPosition;
    const auto& F = Director->GetFrame();
    if (Id == 7 && CanTakeOverSquad())
        return RenderPoint(F.soldiers[F.ui_extras.squad_next_slot].position);
    if (Id >= 1 && Id <= 6 && Id <= F.hud.flag_count)
    {
        // 只有旗点中心仍用模拟的米制坐标。北、东、高分别是第 3、1、2 个分量。
        const float* Center = F.hud.flags[Id - 1].center;
        return FVector(Center[2], Center[0], Center[1]) * 100.;
    }
    const auto& Home = HomePositions[(F.hud.local_slot_id % 8) / 2];
    return Home.IsSet() ? Home.GetValue() : KillerRecap.DeathPosition;
}

bool FBfDeployController::IsEnemyRevealed(int32 Slot) const
{
    return AppliedHUD.IsValid() && AppliedHUD->IsEnemyRevealed(Slot);
}

uint16 FBfDeployController::GetRespawnTicks() const
{
    const auto* Director = Pawn.GetDirector();
    if (!Director) return 0;
    const auto& F = Director->GetFrame();
    return F.has_ui_extras ? F.ui_extras.respawn_ticks : 0;
}

float FBfDeployController::GetDeployProgress() const
{
    const auto* Director = Pawn.GetDirector();
    // 各模式等待时间不同。用核心返回的剩余步数除以本局模式的总步数，零等待时直接填满。
    if (!Director) return 0.f;
    const auto& Mode = BfContentCatalog::GetMode(Director->GetCurrentModeId());
    const int32 Total = KillerRecap.bVoluntary ? Mode.RedeployTicks : Mode.RespawnTicks;
    return Total > 0 ? FMath::Clamp(1.f - GetRespawnTicks() / float(Total), 0.f, 1.f) : 1.f;
}

bool FBfDeployController::CanDeploy() const
{
    const auto* Director = Pawn.GetDirector();
    if (DeployPhase != EBfDeployPhase::Overview || Overlays.IsMenuOpen() || ConfirmWait > 0.f || !Director) return false;
    const auto& F = Director->GetFrame();
    return F.has_hud && !F.hud.match_over && F.has_ui_extras && F.ui_extras.respawn_ticks == 0 &&
           F.hud.local_slot_id < SIM_MAX_PLAYERS && !F.health[F.hud.local_slot_id];
}

void FBfDeployController::RequestVoluntaryRedeploy()
{
    if (!CanVoluntarilyRedeploy()) return;
    Pawn.SetMenuOpen(false);
    PendingRequest = ERequest::Redeploy;
}

void FBfDeployController::SkipKillcamToOverview()
{
    if (!Overlays.IsMenuOpen() && DeployPhase == EBfDeployPhase::Killcam) EnterDeployPhase(EBfDeployPhase::Overview);
}

void FBfDeployController::SelectDeploySpawnPoint(uint8 Id)
{
    if (DeployPhase != EBfDeployPhase::Overview || Overlays.IsMenuOpen() || ConfirmWait > 0.f ||
        GetSpawnStatus(Id) != EBfSpawnStatus::Available) return;
    SelectedSpawn = Id;
    FallbackSeconds = 0.f;
}

void FBfDeployController::SelectDeployWeapon(uint8 Id)
{
    const auto* Director = Pawn.GetDirector();
    if (DeployPhase != EBfDeployPhase::Overview || Overlays.IsMenuOpen() || ConfirmWait > 0.f ||
        !Director || Id >= Director->GetWeaponCount() || !ABfFirstPersonPawn::WeaponButtons(Id)) return;
    SelectedWeapon = Id;
    // 倒计时内也能先换装。等待确认时改了主意，就取消上一次部署。
    if (PendingRequest == ERequest::None || PendingRequest == ERequest::AwaitSelection)
        PendingRequest = ERequest::Weapon;
}

void FBfDeployController::RequestDeploy(uint8 SpawnPointId, uint8 WeaponId)
{
    const auto* Director = Pawn.GetDirector();
    if (!Director || !CanDeploy() || WeaponId >= Director->GetWeaponCount() || !ABfFirstPersonPawn::WeaponButtons(WeaponId) ||
        GetSpawnStatus(SpawnPointId) != EBfSpawnStatus::Available) return;
    SelectedSpawn = SpawnPointId;
    SelectedWeapon = WeaponId;
    PendingRequest = ERequest::Deploy;
}

void FBfDeployController::RequestSquadTakeover()
{
    if (!Overlays.IsMenuOpen() && ConfirmWait <= 0.f && CanTakeOverSquad() && DeployPhase != EBfDeployPhase::DeploySwoop)
        PendingRequest = ERequest::Takeover;
}

bool FBfDeployController::HandleDeployKey(const FKey& Key, bool bRepeat)
{
    const auto* Director = Pawn.GetDirector();
    if (Overlays.IsMenuOpen() || (DeployPhase != EBfDeployPhase::Killcam && DeployPhase != EBfDeployPhase::Overview)) return false;
    if (Key == EKeys::Q)
    {
        if (!bRepeat) RequestSquadTakeover();
        return true;
    }
    if (Key == EKeys::SpaceBar || (Key == EKeys::Enter && DeployPhase == EBfDeployPhase::Overview))
    {
        // 按住跳过键不会自动确认。进入总览后必须再按一次。
        if (bRepeat) return true;
        if (DeployPhase == EBfDeployPhase::Killcam) SkipKillcamToOverview();
        else RequestDeploy(SelectedSpawn, SelectedWeapon);
        return true;
    }
    if (DeployPhase != EBfDeployPhase::Overview || !Director) return false;
    const auto& Keys = WeaponKeys();
    const int32 Limit = FMath::Min(Director->GetWeaponCount(), int32(Keys.size()));
    for (uint8 Id = 0; Id < Limit; ++Id)
        if (Key == Keys[Id])
        {
            if (!bRepeat) SelectDeployWeapon(Id);
            return true;
        }
    return false;
}

// 发送前再检查一次。点击和下一帧之间可能已换人或阵亡，同一个确认位在生死两种状态下含义相反。
uint16 FBfDeployController::ConsumeDeployButtons(const APlayerController& PC)
{
    // Slate 优先处理部署快捷键；直接送到控制器的输入（例如自动化按键）也走同一套检查。
    if (!Overlays.IsMenuOpen() && (DeployPhase == EBfDeployPhase::Killcam || DeployPhase == EBfDeployPhase::Overview))
    {
        for (const FKey& Key : {EKeys::Q, EKeys::SpaceBar, EKeys::Enter})
            if (PC.WasInputKeyJustPressed(Key)) HandleDeployKey(Key, false);
        for (const FKey& Key : WeaponKeys())
            if (PC.WasInputKeyJustPressed(Key)) HandleDeployKey(Key, false);
    }
    const auto* Director = Pawn.GetDirector();
    const ERequest Request = PendingRequest;
    PendingRequest = ERequest::None;
    if (!Director || Overlays.IsMenuOpen() || Overlays.IsMatchOver()) return 0;
    const uint16 Loadout = ABfFirstPersonPawn::WeaponButtons(SelectedWeapon);
    if (Request == ERequest::Weapon && DeployPhase == EBfDeployPhase::Overview) return Loadout;
    if (Request == ERequest::Takeover && CanTakeOverSquad()) return SIM_BTN_SQUAD_SWAP;
    // 再次确认同一请求可能导致刚复活又倒地。收到状态变化就解除保护，丢包时稍后也可重试。
    if (Request == ERequest::Redeploy && CanVoluntarilyRedeploy())
    {
        ConfirmWait = 1.5f;
        return SIM_BTN_DEPLOY_CONFIRM;
    }
    if ((Request == ERequest::Deploy || Request == ERequest::AwaitSelection) &&
        CanDeploy() && GetSpawnStatus(SelectedSpawn) == EBfSpawnStatus::Available)
    {
        const uint16 Spawn = SIM_BTN_DEPLOY_CONFIRM | ((SelectedSpawn & 7u) << SIM_BTN_SPAWN_POINT_SHIFT);
        if (SelectedWeapon >= 4)
        {
            // 144 Hz 画面可能连续两帧共用同一个 60 Hz 模拟步。必须等核心真的收下选装，
            // 才能把高三位交给出生点。超时后丢掉请求，避免延迟很久又突然部署。
            const auto& F = Director->GetFrame();
            if (Request == ERequest::Deploy)
            {
                SelectionTick = F.local_pred_tick;
                PendingRequest = ERequest::AwaitSelection;
                return Loadout;
            }
            if (F.local_pred_tick - SelectionTick > 90) return 0;
            if (F.local_pred_tick == SelectionTick || F.hud.weapon != SelectedWeapon)
            {
                PendingRequest = ERequest::AwaitSelection;
                return 0;
            }
            ConfirmWait = 1.5f;
            return Spawn;
        }
        ConfirmWait = 1.5f;
        return Spawn | Loadout;
    }
    return 0;
}

// 角色倒地后会从可见士兵数组中消失，脚下位置要从独立的本机镜头通道读取。
void FBfDeployController::CaptureRecap(int32 Slot, const bf::shell::BfFrame& F)
{
    KillerRecap = {};
    KillerRecap.DeathPosition = RenderPoint(F.camera_position);
    KillerRecap.bVoluntary = DeployPhase == EBfDeployPhase::Alive && ConfirmWait > 0.f;
    for (uint32 I = 0; I < F.fx_count; ++I)
    {
        const auto& Event = F.fx[I];
        if (Event.fx_type != SIM_FX_PLAYER_KILL || Event.target_slot != Slot) continue;
        KillerRecap.HitZone = Event.hit_zone;
        const int32 Killer = Event.shooter_slot;
        // 主动重部署的来源是 255。若恰好先被对方击倒，以实际事件为准。
        if (Killer >= SIM_MAX_PLAYERS) break;
        KillerRecap.bVoluntary = false;
        KillerRecap.KillerSlot = Killer;
        KillerRecap.bFriendly = Killer % 2 == Slot % 2;
        KillerRecap.KillerHealth = F.health[Killer];
        if (F.soldiers[Killer].scale[0])
        {
            KillerRecap.KillerPosition = RenderPoint(F.soldiers[Killer].position);
            KillerRecap.DistanceMeters = float(FVector::Dist(KillerRecap.DeathPosition, KillerRecap.KillerPosition) / 100.);
        }
        else KillerRecap.KillerPosition = KillerRecap.DeathPosition;
        break;
    }
}

void FBfDeployController::EnterDeployPhase(EBfDeployPhase Next)
{
    if (DeployPhase == Next) return;
    DeployPhase = Next;
    DeployTime = 0.f;
    StartLocation = Camera->GetComponentLocation();
    StartRotation = Camera->GetComponentQuat();
    StartFov = Camera->FieldOfView;
    if (Next == EBfDeployPhase::Overview) OverviewFocus = GetSpawnPosition(SelectedSpawn);
    Overlays.OnDeployPhaseChanged();
}

// 失去控制权时直接取消等待，不能让上一个控制器留下的操作在重新接管时生效。
void FBfDeployController::CancelDeployment()
{
    DeployPhase = EBfDeployPhase::Alive;
    PendingRequest = ERequest::None;
    ConfirmWait = 0.f;
}

FBfDeployUpdate FBfDeployController::UpdateDeployment(float Dt, int32 Slot, const bf::shell::BfFrame& F)
{
    FBfDeployUpdate Update;
    Update.bFreshFrame = F.render_sequence != LastSequence;
    Update.bRoundBoundary = F.render_sequence < LastSequence || Overlays.IsMatchOver();
    Update.bResetPlayer = !F.has_hud || Update.bRoundBoundary;
    // 新局会清空渲染帧计数。上局遗留的选择、死亡镜头与待发指令都不能带进新局。
    if (Update.bResetPlayer)
    {
        LastSlot = INDEX_NONE;
        PendingRequest = ERequest::None;
        ConfirmWait = FallbackSeconds = 0.f;
        for (auto& Home : HomePositions) Home.Reset();
        EnterDeployPhase(EBfDeployPhase::Alive);
    }
    LastSequence = F.render_sequence;
    // 启动时空帧的生命值也是 0。等首份对局数据到达后才判断生死。
    if (!F.has_hud || Overlays.IsMatchOver() || (!F.last_ack_tick && !F.player_count)) return Update;
    for (int32 I = 0; I < 4; ++I)
    {
        const int32 Member = Slot / 8 * 8 + Slot % 2 + I * 2;
        if (!HomePositions[I].IsSet() && F.soldiers[Member].scale[0])
            HomePositions[I] = RenderPoint(F.soldiers[Member].position);
    }
    if (!Overlays.IsMenuOpen())
    {
        DeployTime += Dt;
        ConfirmWait = FMath::Max(0.f, ConfirmWait - Dt);
        FallbackSeconds = FMath::Max(0.f, FallbackSeconds - Dt);
    }
    const bool bChangedSlot = LastSlot != INDEX_NONE && LastSlot != Slot;
    LastSlot = Slot;
    const bool bWatching = DeployPhase == EBfDeployPhase::Killcam || DeployPhase == EBfDeployPhase::Overview;
    if (!F.health[Slot])
    {
        if (!bWatching || bChangedSlot)
        {
            CaptureRecap(Slot, F);
            PendingRequest = ERequest::None;
            SelectedSpawn = 0;
            SelectedWeapon = ABfFirstPersonPawn::WeaponButtons(F.hud.weapon) ? F.hud.weapon : 0;
            ConfirmWait = FallbackSeconds = 0.f;
            Update.Change = FBfDeployUpdate::EChange::Downed;
            EnterDeployPhase(EBfDeployPhase::Killcam);
        }
        else if (DeployPhase == EBfDeployPhase::Killcam && DeployTime >= (KillerRecap.bVoluntary ? .8f : 1.5f))
            SkipKillcamToOverview();
        if (DeployPhase == EBfDeployPhase::Overview && SelectedSpawn &&
            GetSpawnStatus(SelectedSpawn) != EBfSpawnStatus::Available)
        {
            // 选中后旗点失守或队友全灭，退回大本营并留出时间让玩家看清提示。
            SelectedSpawn = 0;
            FallbackSeconds = 3.f;
        }
    }
    else if (bWatching || bChangedSlot)
    {
        // 只在核心已经给出活人时收起地图。接管队友可能发生在倒计时结束之前。
        bTookOver = bChangedSlot;
        PendingRequest = ERequest::None;
        ConfirmWait = 0.f;
        Update.Change = FBfDeployUpdate::EChange::Respawned;
        EnterDeployPhase(EBfDeployPhase::DeploySwoop);
    }
    else if (DeployPhase == EBfDeployPhase::DeploySwoop && DeployTime >= .38f)
    {
        EnterDeployPhase(EBfDeployPhase::Alive);
        Update.Change = FBfDeployUpdate::EChange::Landed;
        if (auto* Hud = AppliedHUD.Get()) Hud->ShowDeployToast(SelectedSpawn, bTookOver);
    }
    return Update;
}

// 每帧先算正常眼睛位置，再根据阶段覆盖相机。这样俯冲终点能跟着新士兵移动，核心的脚底坐标始终不变。
void FBfDeployController::AnimateDeployCamera(float Dt, float Yaw, const TArray<FBox2D>& Banks)
{
    if (DeployPhase == EBfDeployPhase::Alive) return;
    FVector Target = Camera->GetComponentLocation();
    FQuat Rotation = Camera->GetComponentQuat();
    float Fov = Camera->FieldOfView;
    float Alpha;
    if (DeployPhase == EBfDeployPhase::Killcam)
    {
        Alpha = FMath::SmoothStep(0.f, .44f, DeployTime);
        Target = KillerRecap.DeathPosition + FVector(0, 0, 46);
        FRotator Look = FRotator(4., Yaw, -11.);
        if (KillerRecap.DistanceMeters > 0.f)
        {
            // 保留击倒一刻的方向，对方跑开后不继续跟踪他。
            const FVector Direction = KillerRecap.KillerPosition + FVector(0, 0, 115) - Target;
            Look.Yaw = Direction.Rotation().Yaw;
            Look.Pitch = FMath::Clamp(Direction.Rotation().Pitch, -35., 35.);
        }
        Rotation = Look.Quaternion();
        Fov = 73.f;
    }
    else if (DeployPhase == EBfDeployPhase::Overview)
    {
        Alpha = FMath::SmoothStep(0.f, .70f, DeployTime);
        FBox2D Bounds(ForceInit);
        for (const FBox2D& Bank : Banks) Bounds += Bank;
        const FVector Center = Bounds.bIsValid ? FVector(Bounds.GetCenter(), 0.) : FVector::ZeroVector;
        OverviewFocus = FMath::VInterpTo(OverviewFocus, GetSpawnPosition(SelectedSpawn), Dt, 4.f);
        const FVector Focus = FMath::Lerp(Center, OverviewFocus, .22);
        // 向后退一段再俯视，让运河中心落在画面中央。只跟随选点偏移的一小部分，避免整幅地图来回晃。
        const FRotator Look(-58., 21., 0.);
        Rotation = Look.Quaternion();
        Target = Focus - Look.Vector() * (4200. / -Look.Vector().Z);
        Fov = 78.f;
    }
    else
    {
        Alpha = FMath::SmoothStep(0.f, .38f, DeployTime);
        // 俯冲中途略微放宽视野，落地时正好恢复用户设置的视野。
        Fov += 12.f * FMath::Sin(PI * Alpha);
    }
    Camera->SetWorldLocationAndRotation(FMath::Lerp(StartLocation, Target, Alpha),
                                        FQuat::Slerp(StartRotation, Rotation, Alpha));
    Camera->SetFieldOfView(FMath::Lerp(StartFov, Fov, Alpha));
}
