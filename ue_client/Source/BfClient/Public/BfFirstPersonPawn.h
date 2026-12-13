#pragma once

// ============================================================================
// 文件导读：UE 本地玩家控制体 ABfFirstPersonPawn（第一人称玩家入口）
// ----------------------------------------------------------------------------
// 小白先看这里：玩家每帧的键鼠输入从这里采集并交给导演送入 bf_core.dll。
//   它同样把复杂逻辑拆给三个子控制器：
//   1. FBfFirstPersonViewModel  —— 第一人称相机、眼高、持枪双臂与开镜/后坐力表现
//   2. FBfDeployController      —— 阵亡复盘、战术部署选点与俯冲回场镜头流程
//   3. FBfViewportOverlayHost   —— Esc 主菜单与部署界面的挂载、显隐与鼠标焦点管理
// ============================================================================

#include "CoreMinimal.h"
#include "GameFramework/Pawn.h"
#include "InputCoreTypes.h"
#include "Templates/UniquePtr.h"
#include "BfUserSettings.h"
#include "BfGadgetInput.h"
#include "BfFirstPersonPawn.generated.h"

class ABfRenderDirectorActor;
class ABfTacticalHUD;
class APlayerController;
class FBfFirstPersonViewModel;
struct FBfFirstPersonLook;
class FBfDeployController;
class FBfViewportOverlayHost;
class UCameraComponent;
class UStaticMeshComponent;
class USceneComponent;

// 读这四个阶段就能跟上镜头：第一人称战斗、倒地回看、选点、俯冲回到第一人称。
enum class EBfDeployPhase : uint8 { Alive, Killcam, Overview, DeploySwoop };
// 卡片、地图和确认按钮共用这个判断，避免地图能点、列表却显示禁用。
enum class EBfSpawnStatus : uint8 { Available, Contested, Enemy, Neutral, Unavailable };

// 只在倒地时记一份数据。之后对方可能跑开、掉血或复活，复盘仍然显示当时的情况。
struct FBfKillerRecap
{
    bool bVoluntary = false, bFriendly = false;
    int32 KillerSlot = INDEX_NONE; // 没有击杀者时，不能拿这个值去查角色数组。
    uint8 HitZone = 0, KillerHealth = 0;
    float DistanceMeters = 0.f;
    FVector DeathPosition = FVector::ZeroVector;
    FVector KillerPosition = FVector::ZeroVector;
};

// Pawn 负责读取输入和设置。相机动画、部署流程和界面分别交给三个控制器。
UCLASS()
class BFCLIENT_API ABfFirstPersonPawn : public APawn
{
    GENERATED_BODY()
public:
    ABfFirstPersonPawn();
    ABfFirstPersonPawn(FVTableHelper& Helper);
    virtual ~ABfFirstPersonPawn() override;
    void BeginPlay() override;
    void PawnClientRestart() override;
    void UnPossessed() override;
    void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
    void Tick(float DeltaSeconds) override;
    void SetMenuOpen(bool bOpen);
    bool IsMenuOpen() const;
    ABfRenderDirectorActor* GetDirector() const;
    FBfUserSettings& GetUserSettings() { return UserSettings; }
    const FBfUserSettings& GetUserSettings() const { return UserSettings; }
    void ApplyUserSettings();
    bool SetChinese(bool bChinese);
    // 手持模型和 HUD 共用瞄准进度，准星扩散和移动幅度都在 0 到 1 之间。
    bool IsAiming() const;
    bool IsScopeReady() const;
    float GetCrosshairBloom() const;
    float GetMoveFraction() const;
    int32 GetGadgetId() const;
    float GetGadgetCooldownRemaining() const;
    float GetGadgetCooldownDuration() const;
    void PlayStreakCue(int32 Count);
    void PlayRadioCue(bool bOrder);

    // 界面只提交意愿。是否已经阵亡、何时能部署、是否成功换人都要等核心回包。
    bool CanVoluntarilyRedeploy() const;
    void RequestVoluntaryRedeploy();
    void SkipKillcamToOverview();
    void SelectDeploySpawnPoint(uint8 SpawnPointId);
    void SelectDeployWeapon(uint8 WeaponId);
    void RequestDeploy(uint8 SpawnPointId, uint8 WeaponId);
    void RequestSquadTakeover();
    bool HandleDeployKey(const FKey& Key, bool bRepeat);
    static uint16 WeaponButtons(int32 Id);
    static uint16 ReadWeaponButtons(const APlayerController& PC, int32 Count);
    bool IsWeaponModelVisible(int32 Id) const;
    EBfDeployPhase GetDeployPhase() const;
    const FBfKillerRecap& GetKillerRecap() const;
    uint8 GetSelectedSpawnPoint() const;
    uint8 GetSelectedDeployWeapon() const;
    EBfSpawnStatus GetSpawnStatus(uint8 SpawnPointId) const;
    FVector GetSpawnPosition(uint8 SpawnPointId) const;
    bool IsEnemyRevealed(int32 Slot) const;
    bool CanTakeOverSquad() const;
    bool CanDeploy() const;
    uint16 GetRespawnTicks() const;
    float GetDeployProgress() const;
    bool HasDeployFallback() const;

private:
    void DetachMenu();
    FBfFirstPersonLook SampleInput(APlayerController& PC, ABfRenderDirectorActor& D, float Dt, int32 Slot, int32 Gun);
    // 编辑器和试玩共用帧率及垂直同步设置，结束试玩时要还原。
    FBfUserSettings UserSettings;
    TOptional<float> EditorFrameRate;
    bool bEditorVSync = false;
    TWeakObjectPtr<ABfTacticalHUD> AppliedHUD;
    TWeakObjectPtr<ABfRenderDirectorActor> Director;
    bool bSuppressFireUntilRelease = false, bHoldingBreath = false;
    bool bAdsLatched = false, bCrouchLatched = false;
    FBfGadgetInput GadgetInput;
    float Yaw = 41.35f, Pitch = -1.f;
    // 滚轮只有按下的一瞬，模拟可能还没走到下一步。短暂保留选中的目标。
    int32 WheelTarget = INDEX_NONE;
    uint32 WheelTick = 0;

    // 组件由 Pawn 持有，普通 C++ 类只借用这些引用，垃圾回收时 UE 仍能找到组件。
    friend class FBfFirstPersonViewModel;
    UPROPERTY() TObjectPtr<UCameraComponent> Camera;
    UPROPERTY() TObjectPtr<USceneComponent> Weapon;
    UPROPERTY() TArray<TObjectPtr<UStaticMeshComponent>> Parts;
    UPROPERTY(Transient) TArray<TObjectPtr<UStaticMeshComponent>> ArmParts;
    UPROPERTY() TObjectPtr<UStaticMeshComponent> Flash;
    UPROPERTY() TObjectPtr<USceneComponent> Exchange;
    UPROPERTY() TObjectPtr<USceneComponent> WatchSweep;

    TUniquePtr<FBfFirstPersonViewModel> ViewModel;
    TUniquePtr<FBfViewportOverlayHost> Overlays;
    TUniquePtr<FBfDeployController> Deployment;
};
