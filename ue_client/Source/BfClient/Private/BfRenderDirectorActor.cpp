#include "BfRenderDirectorActor.h"
#include "BfBattlefield.h"
#include "BfCoreSessionController.h"
#include "BfFirstPersonPawn.h"
#include "BfHarborFX.h"
#include "BfSoldierFigurePool.h"
#include "BfUserSettings.h"
#include "Camera/CameraComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/SceneComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "Kismet/GameplayStatics.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "NiagaraFunctionLibrary.h"
#include "NiagaraSystem.h"
#include "Sound/SoundBase.h"

namespace {
// 把跨 DLL 的三个 float 拷贝成 UE 的 FVector，所有权仍清楚分隔，UE 侧无需持有核心内存中的指针。
FVector AsVector(const std::array<float, 3>& P) { return FVector(P[0], P[1], P[2]); }

// 场景组件可以挂接、移动、绘制。批量网格在这里关闭 UE 网络复制、碰撞和导航，避免显示用几何参与另一套游戏判定。
void Configure(UInstancedStaticMeshComponent& Component, USceneComponent* Root)
{
    Component.SetupAttachment(Root);
    Component.SetMobility(EComponentMobility::Movable);
    Component.SetIsReplicated(false);
    Component.SetCollisionEnabled(ECollisionEnabled::NoCollision);
    Component.SetGenerateOverlapEvents(false);
    Component.SetCanEverAffectNavigation(false);
}
}

// 引擎通过构造函数建立每个导演都有的根组件、可选相机和实例网格，并允许它参与 Tick；地图和 DLL 要等 BeginPlay 才加载。
ABfRenderDirectorActor::ABfRenderDirectorActor()
{
    bReplicates = false;
    SetReplicateMovement(false);
    PrimaryActorTick.bCanEverTick = true;
    RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
    ShellCamera = CreateDefaultSubobject<UCameraComponent>(TEXT("ShellCamera"));
    ShellCamera->SetupAttachment(RootComponent);
    ShellCamera->bUsePawnControlRotation = false;
    Tracers = CreateDefaultSubobject<UInstancedStaticMeshComponent>(TEXT("Tracers"));
    Configure(*Tracers, RootComponent);
    HarborFX = CreateDefaultSubobject<UBfHarborFX>(TEXT("HarborFX"));

    // 构造时就准备好空会话，开局前 HUD 也能安全查询。加载 DLL 和搭场景要等到 BeginPlay。
    Battlefield = MakeUnique<FBfBattlefieldController>(*this);
    Session = MakeUnique<FBfCoreSessionController>(FBfCoreSessionController::FBindings{
        CoreDllPath, MapPath, LocalSlot,
        [this](const TArray<uint8>& Map) { return Battlefield->BuildBattlefield(Map); },
        [this]() {
            SoldierPool->ResetPresentation();
            Battlefield->ResetPresentation();
        }
    });
}

// 在这里引入了三个控制器的完整定义，UE 的辅助构造函数和析构函数才知道怎样释放它们。
DEFINE_VTABLE_PTR_HELPER_CTOR(ABfRenderDirectorActor)
ABfRenderDirectorActor::~ABfRenderDirectorActor() = default;

void ABfRenderDirectorActor::BeginPlay()
{
    Super::BeginPlay();
    // 导演只负责本机画面。即使蓝图打开了网络复制，开局时也要把它关掉。
    SetReplicates(false);
    bReplicates = false;
    SetReplicateMovement(false);
    // 和原来的动画槽一样，进入关卡后才允许绑定。先建好士兵池，开局回调就能安全地清理旧姿态。
    if (!SoldierPool)
        SoldierPool = MakeUnique<FBfSoldierFigurePool>(*this, FigurePaint, FadeSurface);
    if (!Session->Initialize(bStartLocalMatch)) {
        SetActorTickEnabled(false);
        return;
    }
    if (!Debris) {
        Debris = LoadObject<UNiagaraSystem>(nullptr, TEXT("/Game/Harbor/NS_MasonryBurst.NS_MasonryBurst"));
    }
    UE_LOG(LogTemp, Display, TEXT("Harbor collapse FX: %s"), *GetNameSafe(Debris.Get()));
    Battlefield->InitializeTracers();
}

// 离开关卡或结束编辑器试玩时，EndPlay 关闭运行实例并卸载 DLL，下一个世界重新建立自己的核心。
void ABfRenderDirectorActor::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
    Session->Shutdown();
    Super::EndPlay(EndPlayReason);
}

void ABfRenderDirectorActor::Tick(float DeltaSeconds)
{
    Super::Tick(DeltaSeconds);
    const APlayerController* PC = GetWorld()->GetFirstPlayerController();
    const APawn* ControlledPawn = PC ? PC->GetPawn() : nullptr;
    const auto* Pawn = Cast<ABfFirstPersonPawn>(ControlledPawn);
    const auto Result = Session->TickAndBatchFrame(DeltaSeconds, PC, Pawn, bReadLocalInput, MouseSensitivity);
    if (Result == FBfCoreSessionController::ETickResult::NoFrame) return;

    // 暂停时可以继续调音量。只有新画面才刷新士兵、旗点和特效。
    static const FBfUserSettings Defaults;
    const auto& Settings = Pawn ? Pawn->GetUserSettings() : Defaults;
    if (Result == FBfCoreSessionController::ETickResult::Paused) {
        if (HarborFX) HarborFX->UpdatePaused(Settings);
        return;
    }
    Present(GetFrame(), Settings);
}

void ABfRenderDirectorActor::Present(const bf::shell::BfFrame& Frame, const FBfUserSettings& Settings)
{
    const auto& Input = Session->GetInput();
    // 只有打开该选项，玩家控制器的 ViewTarget 才会切到导演。默认关卡保留第一人称 Pawn 作为观察目标，它自己按姿态叠加眼高。
    if (bDriveLocalCamera) {
        constexpr float DegreesPerUnit = 360.0f / 65536.0f;
        ShellCamera->SetWorldLocationAndRotation(AsVector(Frame.camera_position),
            FRotator(static_cast<float>(Input.pitch_q16) * DegreesPerUnit,
                    static_cast<float>(Input.yaw_q16) * DegreesPerUnit, 0));
        if (APlayerController* PC = GetWorld()->GetFirstPlayerController()) {
            if (PC->GetViewTarget() != this) PC->SetViewTarget(this);
        }
    }

    FBfHarborView View;
    View.Director = this;
    View.bHarbor = GetCurrentThemeId() == TEXT("rotterdam_harbor");
    View.bFireHeld = (Input.button_mask & SIM_BTN_FIRE_PRIMARY) != 0;
    View.MaxExplosiveStepCm = Session->GetMaxExplosiveStepCm();
    View.bLocalExplosive = Frame.has_hud && Session->IsExplosive(Frame.hud.weapon);

    // 场景和士兵各读一次同一帧。士兵挂在导演根节点下，切图清场时可以继续复用。
    Battlefield->UpdateTracers(Frame, View);
    SoldierPool->UpdateFigures(Frame, LocalSlot, {CubeMesh.Get(), CylinderMesh.Get(), SphereMesh.Get(), SurfaceMaterial.Get()});
    Battlefield->UpdateBattlefield(Frame);
    if (HarborFX) HarborFX->Present(Frame, Settings, AuthoredWallTransforms, View);
    Battlefield->PresentDebrisAndFlags(Frame);

    // 关卡另配的短音效也服从音效滑块。风声和水声只在程序化混音器里产生。
    const float Volume = Settings.MasterVolume * Settings.SfxVolume;
    for (uint32 I = 0; I < Frame.fx_count; ++I) {
        const SimFxEvent& Event = Frame.fx[I];
        const FVector Position(Event.pos[0], Event.pos[1], Event.pos[2]);
        UNiagaraSystem* Visual = nullptr;
        USoundBase* Sound = nullptr;
        // 核心事件只有类型、位置等数据。这里把事件映射为 UE 的 Niagara 粒子系统和音效，只有关卡配置了相应资源才实际播放。
        switch (Event.fx_type) {
        case SIM_FX_MUZZLE_FLASH: Visual = MuzzleFlash; Sound = MuzzleSound; break;
        case SIM_FX_IMPACT_WORLD: Visual = Impact; Sound = ImpactSound; break;
        case SIM_FX_IMPACT_PLAYER:
        case SIM_FX_PLAYER_KILL:
            Visual = Impact; Sound = Event.hit_zone == 1 ? HeadshotSound : ImpactSound; break;
        case SIM_FX_BUILDING_BREAK: Sound = ExplosionSound; break;
        default: break;
        }
        if (Visual) UNiagaraFunctionLibrary::SpawnSystemAttached(Visual, BattlefieldRoot, NAME_None, Position,
            FRotator::ZeroRotator, EAttachLocation::KeepWorldPosition, true);
        if (Sound && Volume > 0.f) UGameplayStatics::PlaySoundAtLocation(this, Sound, Position, Volume);
    }
}

// 外部仍通过导演访问会话。返回的引用直接指向控制器里的缓存，查询时不会复制整帧数据。
const bf::shell::BfFrame& ABfRenderDirectorActor::GetFrame() const { return Session->GetFrame(); }
const FString& ABfRenderDirectorActor::GetCurrentMapId() const { return Session->GetCurrentMapId(); }
const FString& ABfRenderDirectorActor::GetCurrentModeId() const { return Session->GetCurrentModeId(); }
const SimMapInfo& ABfRenderDirectorActor::GetMapInfo() const { return Session->GetMapInfo(); }
bool ABfRenderDirectorActor::IsLocalSession() const { return Session->IsLocalSession(); }
int32 ABfRenderDirectorActor::GetWeaponCount() const { return Session->GetWeaponCount(); }
int32 ABfRenderDirectorActor::GetAssignedWeapon() const { return Session->GetAssignedWeapon(); }
int32 ABfRenderDirectorActor::GetAssignedGadget() const { return Session->GetAssignedGadget(); }
uint64 ABfRenderDirectorActor::GetCoreGeneration() const { return Session->GetCoreGeneration(); }
double ABfRenderDirectorActor::GetLastReloadMs() const { return Session->GetLastReloadMs(); }
FString ABfRenderDirectorActor::GetConnectionLabel() const { return Session->GetConnectionLabel(); }

bool ABfRenderDirectorActor::GetWeaponInfo(int32 Id, SimWeaponInfo& Out) const
{
    return Session->GetWeaponInfo(Id, Out);
}

bool ABfRenderDirectorActor::SwitchLocalMap(const FString& MapId) { return Session->SwitchLocalMap(MapId); }
bool ABfRenderDirectorActor::RestartLocalMatch() { return Session->RestartLocalMatch(); }
bool ABfRenderDirectorActor::ReloadCore() { return Session->ReloadCore(); }

void ABfRenderDirectorActor::SetLocalInput(float YawDegrees, float PitchDegrees,
                                           float Forward, float Right, int32 Buttons)
{
    Session->SetLocalInput(YawDegrees, PitchDegrees, Forward, Right, Buttons);
}

void ABfRenderDirectorActor::QueueSnapshot(const SimWorldSnapshot& Snapshot)
{
    Session->QueueSnapshot(Snapshot);
}

bool ABfRenderDirectorActor::AttachCoreNetwork(const SimClientNetHooks& Hooks)
{
    return Session->AttachCoreNetwork(Hooks);
}

bool ABfRenderDirectorActor::ConnectCoreUdp(const FString& Host, uint16 Port, uint64 Token)
{
    return Session->ConnectCoreUdp(Host, Port, Token);
}

bool ABfRenderDirectorActor::ConnectUdpAndReinit(const FString& Host, uint16 Port, uint64 Token, int32 AssignedSlot)
{
    return Session->ConnectUdpAndReinit(Host, Port, Token, AssignedSlot);
}

bool ABfRenderDirectorActor::ConnectWithLobbyTicket(const FString& Host, int32 Port,
    const FString& ConnectTokenHex, const FString& MapCrc64Hex, int32 SlotId, int32 AssignedWeapon,
    const FString& ModeId, int32 GadgetId)
{
    return Session->ConnectWithLobbyTicket(Host, Port, ConnectTokenHex, MapCrc64Hex, SlotId,
                                           AssignedWeapon, ModeId, GadgetId);
}

// 地图控制器保管轮廓，士兵池按槽号保管动画实例的弱引用。
const FString& ABfRenderDirectorActor::GetCurrentThemeId() const { return Battlefield->GetCurrentThemeId(); }
const TArray<FBox2D>& ABfRenderDirectorActor::GetMapFootprints() const { return Battlefield->GetMapFootprints(); }
const TArray<FBox2D>& ABfRenderDirectorActor::GetBankBounds() const { return Battlefield->GetBankBounds(); }
const TArray<FBox2D>& ABfRenderDirectorActor::GetBridgeBounds() const { return Battlefield->GetBridgeBounds(); }
int32 ABfRenderDirectorActor::GetCoverFootprintCount() const { return Battlefield->GetCoverFootprintCount(); }
UBfHarborFX* ABfRenderDirectorActor::GetFeedback() const { return HarborFX.Get(); }

bool ABfRenderDirectorActor::IsRangeMetalImpact(const FVector& WorldPosition) const
{
    return Battlefield->IsRangeMetalImpact(WorldPosition);
}

void ABfRenderDirectorActor::BindSoldierAnimation(int32 Slot, UBfSoldierAnimInstance* Instance)
{
    if (SoldierPool) SoldierPool->BindSoldierAnimation(Slot, Instance);
}
