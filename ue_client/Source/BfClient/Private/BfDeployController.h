#pragma once

#include "CoreMinimal.h"
#include "BfFirstPersonPawn.h"
#include <array>

class FBfViewportOverlayHost;
namespace bf::shell { struct BfFrame; }

// 一帧最多发生一次倒地、复活或落地。用这个小结果通知输入和动画清理各自的旧状态。
struct FBfDeployUpdate
{
    enum class EChange : uint8 { None, Downed, Respawned, Landed };
    EChange Change = EChange::None;
    bool bFreshFrame = false;
    bool bRoundBoundary = false;
    bool bResetPlayer = false;
};

class FBfDeployController final
{
public:
    FBfDeployController(ABfFirstPersonPawn& InPawn, const TObjectPtr<UCameraComponent>& InCamera,
                        const TWeakObjectPtr<ABfTacticalHUD>& InHUD, FBfViewportOverlayHost& InOverlays);

    FBfDeployUpdate UpdateDeployment(float Dt, int32 Slot, const bf::shell::BfFrame& F);
    void AnimateDeployCamera(float Dt, float Yaw, const TArray<FBox2D>& Banks);
    void CancelDeployment();
    uint16 ConsumeDeployButtons(const APlayerController& PC);
    bool IsRedeployPending() const { return PendingRequest == ERequest::Redeploy; }

    // 战斗时的数字键和部署时的数字键必须指向相同的目录项。
    static const std::array<FKey, 9>& WeaponKeys();
    bool CanVoluntarilyRedeploy() const;
    void RequestVoluntaryRedeploy();
    void SkipKillcamToOverview();
    void SelectDeploySpawnPoint(uint8 SpawnPointId);
    void SelectDeployWeapon(uint8 WeaponId);
    void RequestDeploy(uint8 SpawnPointId, uint8 WeaponId);
    void RequestSquadTakeover();
    bool HandleDeployKey(const FKey& Key, bool bRepeat);

    EBfDeployPhase GetDeployPhase() const { return DeployPhase; }
    const FBfKillerRecap& GetKillerRecap() const { return KillerRecap; }
    uint8 GetSelectedSpawnPoint() const { return SelectedSpawn; }
    uint8 GetSelectedDeployWeapon() const { return SelectedWeapon; }
    EBfSpawnStatus GetSpawnStatus(uint8 SpawnPointId) const;
    FVector GetSpawnPosition(uint8 SpawnPointId) const;
    bool IsEnemyRevealed(int32 Slot) const;
    bool CanTakeOverSquad() const;
    bool CanDeploy() const;
    uint16 GetRespawnTicks() const;
    float GetDeployProgress() const;
    bool HasDeployFallback() const { return FallbackSeconds > 0.f; }

private:
    void EnterDeployPhase(EBfDeployPhase Next);
    void CaptureRecap(int32 Slot, const bf::shell::BfFrame& F);

    // 相机引用指向 Pawn 的 UPROPERTY。HUD 可能在局内更换，每次用弱引用确认它还存在。
    ABfFirstPersonPawn& Pawn;
    const TObjectPtr<UCameraComponent>& Camera;
    const TWeakObjectPtr<ABfTacticalHUD>& AppliedHUD;
    FBfViewportOverlayHost& Overlays;

    EBfDeployPhase DeployPhase = EBfDeployPhase::Alive;
    FBfKillerRecap KillerRecap;
    uint8 SelectedSpawn = 0, SelectedWeapon = 0;
    // 只暂存一次按键，核心会把它交给下一次 60 Hz 模拟。确认后短暂防止重复提交。
    enum class ERequest : uint8 { None, Redeploy, Weapon, Deploy, AwaitSelection, Takeover };
    ERequest PendingRequest = ERequest::None;
    uint32 SelectionTick = 0; // 高编号需要独占一个模拟步，记下发送时的步号。
    float ConfirmWait = 0.f, FallbackSeconds = 0.f;
    int32 LastSlot = INDEX_NONE;
    uint64 LastSequence = 0;
    bool bTookOver = false;
    // 核心没有单独发送大本营坐标，记住小队四个人各自开局时的位置，用于地图预览。
    TOptional<FVector> HomePositions[4];
    // 切换阶段时记住屏幕上实际的镜头。即使玩家提前跳过，也能从当前画面继续移动。
    float DeployTime = 0.f, StartFov = 90.f;
    FVector StartLocation = FVector::ZeroVector;
    FQuat StartRotation = FQuat::Identity;
    FVector OverviewFocus = FVector::ZeroVector;
};
