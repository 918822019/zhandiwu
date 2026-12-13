#include "BfFirstPersonPawn.h"
#include "BfDeployController.h"
#include "BfFirstPersonViewModel.h"
#include "BfViewportOverlayHost.h"
#include "BfLanguage.h"
#include "BfHarborFX.h"
#include "BfRenderDirectorActor.h"
#include "BfTacticalHUD.h"
#include "Camera/CameraComponent.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "GameFramework/GameUserSettings.h"
#include "GameFramework/PlayerController.h"
#include "InputCoreTypes.h"
#include "Kismet/GameplayStatics.h"

// 三个控制器的完整类型只在这里可见，UE 的辅助构造函数和析构函数也放在这里。
DEFINE_VTABLE_PTR_HELPER_CTOR(ABfFirstPersonPawn)
ABfFirstPersonPawn::~ABfFirstPersonPawn() = default;

ABfFirstPersonPawn::ABfFirstPersonPawn()
{
    PrimaryActorTick.bCanEverTick = true;
    SetReplicates(false);
    SetActorEnableCollision(false);
    // 根组件跟随角色脚下的位置；相机相对脚底抬高，手持模型又挂在相机下，所以视线转动时模型会跟随。UE 长度单位是厘米。
    RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("CoreFeet"));
    Camera = CreateDefaultSubobject<UCameraComponent>(TEXT("Eyes"));
    Camera->SetupAttachment(RootComponent);
    Camera->SetRelativeLocation(FVector(0, 0, 162));
    Camera->bUsePawnControlRotation = false;
    Camera->SetFieldOfView(90);
    Camera->SetEnableFirstPersonFieldOfView(true);
    Camera->SetFirstPersonFieldOfView(84);
    Camera->SetEnableFirstPersonScale(true);
    Camera->SetFirstPersonScale(0.64f);
    Weapon = CreateDefaultSubobject<USceneComponent>(TEXT("ViewModel"));
    Weapon->SetupAttachment(Camera);
    Weapon->SetRelativeLocation(FVector(29, 15, -12));
    bUseControllerRotationPitch = bUseControllerRotationYaw = bUseControllerRotationRoll = false;

    ViewModel = MakeUnique<FBfFirstPersonViewModel>(*this);
    Overlays = MakeUnique<FBfViewportOverlayHost>(*this);
    Deployment = MakeUnique<FBfDeployController>(*this, Camera, AppliedHUD, *Overlays);
}

// 关卡开始后，先创建只给当前玩家看的手持模型，再查找由 GameMode 安排的导演。先后依赖在下面用引擎的 Tick 顺序声明。
void ABfFirstPersonPawn::BeginPlay()
{
    Super::BeginPlay();
    UserSettings = FBfUserSettings::Load();
    BfLanguage::SetChinese(UserSettings.bChinese);
    UE_LOG(LogTemp, Display, TEXT("Bf UI language: %s"), UserSettings.bChinese ? TEXT("zh-Hans") : TEXT("en"));
    Overlays->InitializeMenu();
    ApplyUserSettings();
    ViewModel->BuildViewModel();
    Director = Cast<ABfRenderDirectorActor>(UGameplayStatics::GetActorOfClass(this, ABfRenderDirectorActor::StaticClass()));
    // 同一帧先让导演推进核心，再让 Pawn 读取这一帧的脚底位置。Pawn 随后写入的按键会在导演下次 Tick 时被消费。
    if (Director.IsValid()) AddTickPrerequisiteActor(Director.Get());
    if (auto* PC = Cast<APlayerController>(GetController())) Overlays->Attach(*PC);
    UE_LOG(LogTemp, Display, TEXT("Bf FPS pawn ready: %d view model parts, director=%s"), Parts.Num(), *GetNameSafe(Director.Get()));
}

// Pawn 进入关卡与本地控制器接管 Pawn 是两个时机。把输入模式设在客户端重新接管的回调里，可在拿到控制器后再捕获鼠标。
void ABfFirstPersonPawn::PawnClientRestart()
{
    Super::PawnClientRestart();
    if (auto* PC = Cast<APlayerController>(GetController()); PC && PC->IsLocalController())
    {
        if (HasActorBegunPlay()) Overlays->Attach(*PC);
        Overlays->UpdateInputMode(*PC);
    }
}

// 从弱引用取得当前关卡导演；尚未创建或已被销毁时返回空，菜单调用前需检查。
ABfRenderDirectorActor* ABfFirstPersonPawn::GetDirector() const { return Director.Get(); }

void ABfFirstPersonPawn::DetachMenu()
{
    if (Overlays->Detach())
    {
        Deployment->CancelDeployment();
        ApplyUserSettings();
        if (auto* PC = Cast<APlayerController>(GetController())) Overlays->UpdateInputMode(*PC);
    }
    AppliedHUD.Reset();
}

// 控制器放弃这个 Pawn 时先解除菜单与快捷键绑定，防止下一名受控角色收到重复响应。
void ABfFirstPersonPawn::UnPossessed()
{
    DetachMenu();
    Super::UnPossessed();
}

// 关卡退出也会移除菜单。即使角色此前失去控制权已经清理过，DetachMenu 仍会检查引用有效性。
void ABfFirstPersonPawn::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
    DetachMenu();
    if (EditorFrameRate.IsSet() && GEngine)
    {
        if (auto* Display = GEngine->GetGameUserSettings())
        {
            Display->SetFrameRateLimit(EditorFrameRate.GetValue());
            Display->SetVSyncEnabled(bEditorVSync);
            Display->ApplyNonResolutionSettings();
        }
    }
    Super::EndPlay(EndPlayReason);
}

// 切换时清掉送往核心的移动和按钮，并清理控制器里仍按下的键，避免在菜单中沿用之前的操作。视角保留最后的水平角和俯仰角。
void ABfFirstPersonPawn::SetMenuOpen(bool bOpen)
{
    if (IsMenuOpen() == bOpen) return;
    bAdsLatched = bCrouchLatched = false;
    WheelTarget = INDEX_NONE;
    if (auto* D = Director.Get()) D->SetLocalInput(Yaw, Pitch, 0, 0, SIM_BTN_MANUAL_DEPLOY);
    Overlays->SetMenuOpen(bOpen, AppliedHUD.Get());
}

// 先让当前界面立即切换，再写入偏好文件。返回值只回答“下次启动时能否记住这次选择”。
bool ABfFirstPersonPawn::SetChinese(bool bChinese)
{
    UserSettings.bChinese = bChinese;
    BfLanguage::SetChinese(bChinese);
    const bool bSaved = FBfUserSettings::SaveLanguage(bChinese);
    UE_LOG(LogTemp, Display, TEXT("Bf UI language: %s, saved=%d"), bChinese ? TEXT("zh-Hans") : TEXT("en"), bSaved);
    return bSaved;
}

// 把 Pawn 持有的界面偏好写入当前 HUD，菜单开关、界面缩放、小地图旋转和标记便能即时更新。此函数不负责把设置保存到磁盘。
void ABfFirstPersonPawn::ApplyUserSettings()
{
    // 拖动音量滑块也会来到这里。只有显示选项真的变化时，才通知引擎重新应用画面设置。
    if (auto* Display = GEngine ? GEngine->GetGameUserSettings() : nullptr)
    {
        const bool bPIE = GetWorld() && GetWorld()->WorldType == EWorldType::PIE;
        if (Display->GetFrameRateLimit() != UserSettings.FrameRateLimit ||
            Display->IsVSyncEnabled() != UserSettings.bVSync)
        {
            if (bPIE && !EditorFrameRate.IsSet())
            {
                EditorFrameRate = Display->GetFrameRateLimit();
                bEditorVSync = Display->IsVSyncEnabled();
            }
            Display->SetFrameRateLimit(float(UserSettings.FrameRateLimit));
            Display->SetVSyncEnabled(UserSettings.bVSync);
            Display->ApplyNonResolutionSettings();
        }
        // 编辑器持有试玩窗口，只在独立游戏里请求改变窗口模式。
        const EWindowMode::Type Mode = UserSettings.WindowMode == 1 ? EWindowMode::Windowed :
            UserSettings.WindowMode == 2 ? EWindowMode::Fullscreen : EWindowMode::WindowedFullscreen;
        if (!bPIE && Display->GetFullscreenMode() != Mode)
        {
            Display->SetFullscreenMode(Mode);
            Display->ApplyResolutionSettings(false);
        }
    }
    if (auto* PC = Cast<APlayerController>(GetController()))
    {
        AppliedHUD = Cast<ABfTacticalHUD>(PC->GetHUD());
        if (auto* Hud = AppliedHUD.Get())
        {
            Hud->SetMenuOpen(IsMenuOpen());
            Hud->SetHudScale(UserSettings.HudScale);
            Hud->SetMinimapRotate(UserSettings.bMinimapRotateWithPlayer);
            Hud->SetShowWorldMarkers(UserSettings.bShowWorldMarkers);
            Hud->SetShowTelemetry(UserSettings.bShowTelemetry);
        }
    }
}

// HUD、菜单和测试沿用原来的 Pawn 接口。这里只转发，不再保存第二份状态。
bool ABfFirstPersonPawn::IsMenuOpen() const { return Overlays->IsMenuOpen(); }
bool ABfFirstPersonPawn::IsAiming() const { return ViewModel->IsAiming(); }
bool ABfFirstPersonPawn::IsScopeReady() const { return ViewModel->IsScopeReady(); }
float ABfFirstPersonPawn::GetCrosshairBloom() const { return ViewModel->GetCrosshairBloom(); }
float ABfFirstPersonPawn::GetMoveFraction() const { return ViewModel->GetMoveFraction(); }
bool ABfFirstPersonPawn::IsWeaponModelVisible(int32 Id) const { return ViewModel->IsWeaponModelVisible(Id); }

bool ABfFirstPersonPawn::CanVoluntarilyRedeploy() const { return Deployment->CanVoluntarilyRedeploy(); }
void ABfFirstPersonPawn::RequestVoluntaryRedeploy() { Deployment->RequestVoluntaryRedeploy(); }
void ABfFirstPersonPawn::SkipKillcamToOverview() { Deployment->SkipKillcamToOverview(); }
void ABfFirstPersonPawn::SelectDeploySpawnPoint(uint8 SpawnPointId) { Deployment->SelectDeploySpawnPoint(SpawnPointId); }
void ABfFirstPersonPawn::SelectDeployWeapon(uint8 WeaponId) { Deployment->SelectDeployWeapon(WeaponId); }
void ABfFirstPersonPawn::RequestDeploy(uint8 Point, uint8 Id) { Deployment->RequestDeploy(Point, Id); }
void ABfFirstPersonPawn::RequestSquadTakeover() { Deployment->RequestSquadTakeover(); }
bool ABfFirstPersonPawn::HandleDeployKey(const FKey& Key, bool bRepeat) { return Deployment->HandleDeployKey(Key, bRepeat); }
EBfDeployPhase ABfFirstPersonPawn::GetDeployPhase() const { return Deployment->GetDeployPhase(); }
const FBfKillerRecap& ABfFirstPersonPawn::GetKillerRecap() const { return Deployment->GetKillerRecap(); }
uint8 ABfFirstPersonPawn::GetSelectedSpawnPoint() const { return Deployment->GetSelectedSpawnPoint(); }
uint8 ABfFirstPersonPawn::GetSelectedDeployWeapon() const { return Deployment->GetSelectedDeployWeapon(); }
EBfSpawnStatus ABfFirstPersonPawn::GetSpawnStatus(uint8 Id) const { return Deployment->GetSpawnStatus(Id); }
FVector ABfFirstPersonPawn::GetSpawnPosition(uint8 SpawnPointId) const { return Deployment->GetSpawnPosition(SpawnPointId); }
bool ABfFirstPersonPawn::IsEnemyRevealed(int32 Slot) const { return Deployment->IsEnemyRevealed(Slot); }
bool ABfFirstPersonPawn::CanTakeOverSquad() const { return Deployment->CanTakeOverSquad(); }
bool ABfFirstPersonPawn::CanDeploy() const { return Deployment->CanDeploy(); }
uint16 ABfFirstPersonPawn::GetRespawnTicks() const { return Deployment->GetRespawnTicks(); }
float ABfFirstPersonPawn::GetDeployProgress() const { return Deployment->GetDeployProgress(); }
bool ABfFirstPersonPawn::HasDeployFallback() const { return Deployment->HasDeployFallback(); }

int32 ABfFirstPersonPawn::GetGadgetId() const { return Director.IsValid() ? Director->GetAssignedGadget() : 0; }

float ABfFirstPersonPawn::GetGadgetCooldownDuration() const { return FBfGadgetInput::DurationTicks(GetGadgetId()) / 60.f; }

float ABfFirstPersonPawn::GetGadgetCooldownRemaining() const
{
    if (!Director.IsValid()) return 0.f;
    const auto& Frame = Director->GetFrame();
    const int32 Slot = Frame.has_hud ? Frame.hud.local_slot_id : Director->LocalSlot;
    return GadgetInput.RemainingTicks(Frame.local_pred_tick, Slot) / 60.f;
}

void ABfFirstPersonPawn::PlayStreakCue(int32 Count)
{
    if (auto* FX = Director.IsValid() ? Director->GetFeedback() : nullptr) FX->PlayStreak(Count);
}

void ABfFirstPersonPawn::PlayRadioCue(bool bOrder)
{
    if (auto* FX = Director.IsValid() ? Director->GetFeedback() : nullptr) FX->PlayRadio(bOrder);
}

uint16 ABfFirstPersonPawn::WeaponButtons(int32 Id)
{
    // 低两位放在第 9、10 位，高三位与出生点共用。五位只能表示 0 到 31。
    if (Id < 0 || Id >= 32) return 0;
    return static_cast<uint16>(SIM_BTN_SELECT_WEAPON | ((Id & 3) << 9) |
                               (((Id >> 2) & 7) << SIM_BTN_WEAPON_HIGH_SHIFT));
}

uint16 ABfFirstPersonPawn::ReadWeaponButtons(const APlayerController& PC, int32 Count)
{
    const auto& Keys = FBfDeployController::WeaponKeys();
    const int32 Limit = FMath::Min(Count, int32(Keys.size()));
    for (int32 Id=0; Id<Limit; ++Id)
        if (PC.IsInputKeyDown(Keys[Id]) || PC.WasInputKeyJustPressed(Keys[Id])) return WeaponButtons(Id);
    return 0;
}

void ABfFirstPersonPawn::Tick(float Dt)
{
    Super::Tick(Dt);
    auto* PC = Cast<APlayerController>(GetController());
    auto* D = Director.Get();
    // 只有本机控制的 Pawn 才采样这台机器的键鼠。先处理大厅和菜单，再检查导演和帧间隔，
    // 这样在还没有可用模拟数据时，界面也能响应。
    if (!PC || !PC->IsLocalController()) return;
    Overlays->UpdateLobby(*PC);
    if (PC->WasInputKeyJustPressed(EKeys::Escape)) SetMenuOpen(!IsMenuOpen());
    if (D && PC->WasInputKeyJustPressed(EKeys::F5)) D->ReloadCore();
    if (PC->GetHUD() != AppliedHUD.Get()) ApplyUserSettings();
    if (!D || Dt <= 0.f) return;
    const auto& F = D->GetFrame();
    Overlays->SetMatchOver(F.has_hud && F.hud.match_over, *PC);
    // HUD 快照携带当前受控角色的槽号，切换小队成员时要跟随它变化；还没取到 HUD 时，才读取导演配置的初始槽号。
    const int32 Slot = F.has_hud ? F.hud.local_slot_id : D->LocalSlot;
    if (Slot < 0 || Slot >= SIM_MAX_PLAYERS) return;
    // 本地菜单会暂停模拟。画面还在刷新时，不能把暂停前的最后一次特效反复播放。
    const auto Update = Deployment->UpdateDeployment(Dt, Slot, F);
    if (Update.bRoundBoundary)
    {
        GadgetInput = {};
        bHoldingBreath = false;
    }
    if (Update.bResetPlayer)
    {
        bAdsLatched = bCrouchLatched = false;
        WheelTarget = INDEX_NONE;
    }
    ViewModel->ApplyDeployment(Update);
    const int32 Gun = F.has_hud ? F.hud.weapon : D->GetAssignedWeapon();
    ViewModel->ShowWeapon(Gun);
    const auto Look = SampleInput(*PC, *D, Dt, Slot, Gun);
    if (!F.player_count && !F.has_hud) return;

    // 先更新普通视角，再让部署镜头平滑地接管它。角色位置始终跟随核心的脚底坐标。
    ViewModel->UpdateVisuals(Dt, Slot, Update.bFreshFrame, Look, *PC, *D);
    Deployment->AnimateDeployCamera(Dt, Yaw, D->GetBankBounds());
}

FBfFirstPersonLook ABfFirstPersonPawn::SampleInput(APlayerController& PC, ABfRenderDirectorActor& D,
                                                   float Dt, int32 Slot, int32 Gun)
{
    const auto& F = D.GetFrame();
    const auto DeployPhase = GetDeployPhase();
    const bool bMenuOpen = IsMenuOpen();
    const bool bScoped = ViewModel->HasScope();
    const bool bAlive = F.health[Slot] != 0;
    const bool bReload = F.has_hud && F.hud.reload_ticks > 0;
    // IsInputKeyDown 取得此刻是否按住，用于 W、Shift 这类可以持续的输入。HUD 的 F9 用 WasInputKeyJustPressed，按住只应切换面板一次。
    const bool bGameplayInput = bAlive && DeployPhase == EBfDeployPhase::Alive && !bMenuOpen && !Overlays->IsMatchOver() &&
        !Deployment->IsRedeployPending() && InputEnabled() && PC.InputEnabled() && !PC.IsMoveInputIgnored();
    const auto Down = [&PC, bGameplayInput](const FKey& Key) { return bGameplayInput && PC.IsInputKeyDown(Key); };
    // 右键控制本地瞄准画面。Aim 在 0 到 1 之间逐渐变化，用于平滑视野和灵敏度；键盘移动和动作另行打包。
    // HUD 比 Pawn 晚绘制，按下 V 的当帧，轮盘可能还没出现在屏幕上。
    // 因此从按键那一刻起就把鼠标留给轮盘，选项点击也要等到松开才解除拦截。
    const bool bRoseUsesMouse = bAlive && AppliedHUD.IsValid() &&
        (Down(EKeys::V) || AppliedHUD->IsCommoRoseOpen());
    const bool bPrimaryDown = Down(EKeys::LeftMouseButton);
    bSuppressFireUntilRelease = bPrimaryDown && (bRoseUsesMouse || bSuppressFireUntilRelease);
    // 切换模式只在按键由松开变成按下时翻转一次。离开战斗就取消，避免复活后仍在蹲伏或瞄准。
    if (!bGameplayInput || !UserSettings.bToggleAds || bReload) bAdsLatched = false;
    else if (!bRoseUsesMouse && PC.WasInputKeyJustPressed(EKeys::RightMouseButton)) bAdsLatched = !bAdsLatched;
    if (!bGameplayInput || !UserSettings.bToggleCrouch) bCrouchLatched = false;
    else if (PC.WasInputKeyJustPressed(EKeys::LeftControl)) bCrouchLatched = !bCrouchLatched;
    const bool bAds = !bRoseUsesMouse && !bReload &&
        (UserSettings.bToggleAds ? bAdsLatched : Down(EKeys::RightMouseButton));
    const float Aim = ViewModel->UpdateAim(Dt, bAds);
    float DX = 0.f, DY = 0.f;
    if (bGameplayInput && !bRoseUsesMouse && !PC.IsLookInputIgnored()) PC.GetInputMouseDelta(DX, DY);
    const float AdsScale = bScoped ? UserSettings.SniperAdsSensitivityScale : UserSettings.AdsSensitivityScale;
    const float Sens = UserSettings.MouseSensitivity * FMath::Lerp(1.f, AdsScale, Aim);
    Yaw = FRotator::NormalizeAxis(Yaw + DX * Sens);
    // 此工程的第一人称输入设置中，向上移动鼠标得到正 DY，与 UE 俯仰角的正方向一致。限制角度可以避免镜头一路翻过头顶。
    if (UserSettings.bInvertMouseY) DY = -DY;
    Pitch = FMath::Clamp(Pitch + DY * Sens, -86.f, 86.f);

    // 呼吸偏移每帧从原始鼠标角度重新计算，不会越瞄越偏。画面与提交方向使用同一组角度。
    const bool bSteady = bScoped && bAds && Down(EKeys::LeftShift);
    if (bSteady && !bHoldingBreath && D.GetFeedback()) D.GetFeedback()->HoldBreath();
    bHoldingBreath = bSteady;
    const auto Look = ViewModel->ApplyBreathing(Dt, bSteady, {Yaw, Pitch, DX, DY, bAds});
    // 持续带上手动模式，即使没有任何按键也要让核心知道归零后需要等人确认。
    uint16 Buttons = SIM_BTN_MANUAL_DEPLOY | Deployment->ConsumeDeployButtons(PC);
    if (Down(EKeys::SpaceBar)) Buttons |= SIM_BTN_JUMP;
    if (UserSettings.bToggleCrouch ? bCrouchLatched : Down(EKeys::LeftControl)) Buttons |= SIM_BTN_CROUCH;
    if (bPrimaryDown && !bSuppressFireUntilRelease) Buttons |= SIM_BTN_FIRE_PRIMARY;
    // G 和左键占不同的位。短按跨过一个模拟步后释放，按住则交给核心识别上升沿。
    const auto Gadget = GadgetInput.Sample(F.local_pred_tick, Slot, GetGadgetId(),
        bGameplayInput && !bRoseUsesMouse && !(Buttons & SIM_BTN_DEPLOY_CONFIRM),
        PC.IsInputKeyDown(EKeys::G), PC.WasInputKeyJustPressed(EKeys::G));
    if (Gadget.bSend) Buttons |= SIM_BTN_FIRE_EXPLOSIVE;
    if (Gadget.bPlay && D.GetFeedback())
    {
        const auto& Feet = F.camera_position;
        D.GetFeedback()->UseGadget(GetGadgetId(), Slot, F.local_pred_tick,
            FVector(Feet[0], Feet[1], Feet[2]) + FVector(0, 0, ViewModel->GetEyeHeight()),
            FRotator(Look.Pitch, Look.Yaw, 0).Vector());
    }
    if (Down(EKeys::R)) Buttons |= SIM_BTN_RELOAD;
    if (Down(EKeys::LeftShift) && !bAds) Buttons |= SIM_BTN_SPRINT;
    if (Down(EKeys::C)) Buttons |= SIM_BTN_SLIDE;
    if (Down(EKeys::Q) && CanTakeOverSquad()) Buttons |= SIM_BTN_SQUAD_SWAP;
    if (bGameplayInput && !bRoseUsesMouse && !(Buttons & SIM_BTN_DEPLOY_CONFIRM))
    {
        // 核心按键里有五位可放装备编号。数字键优先，向下滚动到下一项，向上回到上一项。
        const int32 Count = FMath::Min(32, D.GetWeaponCount());
        const uint16 Number = ReadWeaponButtons(PC, Count);
        if (Number || WheelTarget >= Count || WheelTarget == Gun || F.local_pred_tick - WheelTick > 30)
            WheelTarget = INDEX_NONE;
        const int32 Direction = int32(PC.WasInputKeyJustPressed(EKeys::MouseScrollDown)) -
                                int32(PC.WasInputKeyJustPressed(EKeys::MouseScrollUp));
        if (!Number && Direction && Count > 1)
        {
            const int32 Current = WheelTarget == INDEX_NONE ? Gun : WheelTarget;
            WheelTarget = (Current + Direction + Count) % Count;
            WheelTick = F.local_pred_tick;
        }
        Buttons |= Number ? Number : WeaponButtons(WheelTarget);
    }
    else WheelTarget = INDEX_NONE;
    // 两个移动轴用相反方向的按键值相减得到。SetLocalInput 把角度、轴值和按钮交给核心，由核心算出随后的位置。
    D.SetLocalInput(Look.Yaw, Look.Pitch, int(Down(EKeys::W))-int(Down(EKeys::S)),
                     int(Down(EKeys::D))-int(Down(EKeys::A)), Buttons);
    return Look;
}
