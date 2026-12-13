#pragma once

// ============================================================================
// 文件导读：UE 客户端总调度演员 ABfRenderDirectorActor（渲染导演）
// ----------------------------------------------------------------------------
// 小白先看这里：UE 关卡只直接和“渲染导演”打交道，它把工作拆给三个子控制器：
//   1. FBfCoreSessionController —— 负责调用 bf_core.dll、切图、联机入房与每帧取数据
//   2. FBfSoldierFigurePool     —— 负责管理场上最多 64 名士兵的模型与动作姿态
//   3. FBfBattlefieldController —— 负责搭建地图布景并随战况更新可破坏墙体与旗点
// ============================================================================

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Templates/UniquePtr.h"
#include "BfShellCoreBridge.h"
#include "BfRenderDirectorActor.generated.h"

class FBfBattlefieldController;
class FBfCoreSessionController;
class FBfSoldierFigurePool;
class UInstancedStaticMeshComponent;
class UCameraComponent;
class UStaticMesh;
class UMaterialInterface;
class UMaterialInstanceDynamic;
class UNiagaraSystem;
class USoundBase;
class UBfSoldierAnimInstance;
class UBfHarborFX;
struct FBfUserSettings;

// 关卡、蓝图和 HUD 只和导演打交道。导演把会话、地图和士兵的工作分别交给三个控制器。
UCLASS(Blueprintable)
class BFCLIENT_API ABfRenderDirectorActor : public AActor
{
    GENERATED_BODY()
public:
    ABfRenderDirectorActor();
    ABfRenderDirectorActor(FVTableHelper& Helper);
    virtual ~ABfRenderDirectorActor() override;
    virtual void Tick(float DeltaSeconds) override;
    virtual void BeginPlay() override;
    virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Presentation")
    TObjectPtr<UInstancedStaticMeshComponent> Tracers;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Presentation")
    TObjectPtr<UCameraComponent> ShellCamera;
    UPROPERTY(EditAnywhere, Category="Presentation")
    bool bDriveLocalCamera = false;

    // 每栋建筑最多有 64 块墙。用建筑编号乘以 64 再加上块号，就能找到原来的世界坐标。
    UPROPERTY(EditAnywhere, Category="Presentation")
    TArray<FTransform> AuthoredWallTransforms;
    // 网格沿自身的 X 轴延伸，这里填未缩放时的长度，单位是厘米。
    UPROPERTY(EditAnywhere, Category="Presentation", meta=(ClampMin="0.001"))
    float TracerMeshLengthCm = 100.0f;
    UPROPERTY(EditAnywhere, Category="Core")
    FString CoreDllPath = TEXT("Binaries/Win64/bf_core.dll");
    UPROPERTY(EditAnywhere, Category="Core")
    // 留空时按目录选择默认地图。关卡也可以指定相对工程的旧版地图路径。
    FString MapPath;
    UPROPERTY(EditAnywhere, Category="Core", meta=(ClampMin="0", ClampMax="63"))
    int32 LocalSlot = 0;
    UPROPERTY(EditAnywhere, Category="Core")
    bool bReadLocalInput = false;
    UPROPERTY(EditAnywhere, Category="Core")
    bool bStartLocalMatch = true;
    UPROPERTY(EditAnywhere, Category="Core")
    float MouseSensitivity = 0.55f;

    UPROPERTY(EditAnywhere, Category="Local FX")
    TObjectPtr<UNiagaraSystem> MuzzleFlash;
    UPROPERTY(EditAnywhere, Category="Local FX")
    TObjectPtr<UNiagaraSystem> Impact;
    UPROPERTY(EditAnywhere, Category="Local FX")
    TObjectPtr<UNiagaraSystem> Debris;
    UPROPERTY(EditAnywhere, Category="Local FX")
    TObjectPtr<USoundBase> MuzzleSound;
    UPROPERTY(EditAnywhere, Category="Local FX")
    TObjectPtr<USoundBase> ImpactSound;
    UPROPERTY(EditAnywhere, Category="Local FX")
    TObjectPtr<USoundBase> HeadshotSound;
    UPROPERTY(EditAnywhere, Category="Local FX")
    TObjectPtr<USoundBase> ExplosionSound; // USoundBase also accepts MetaSound assets.

    // 这些函数在 UE 游戏线程调用，该线程负责逐帧更新场景对象。宿主如在其他线程收到网络数据，应先切回这里再提交快照。
    // 这一帧的数据归会话所有，下一次成功更新会改写它。
    const bf::shell::BfFrame& GetFrame() const;
    // 小地图用两岸和桥面的范围画底图。障碍轮廓先排普通掩体，之后按建筑编号排列。
    const TArray<FBox2D>& GetMapFootprints() const;
    const TArray<FBox2D>& GetBankBounds() const;
    const TArray<FBox2D>& GetBridgeBounds() const;
    int32 GetCoverFootprintCount() const;

    void QueueSnapshot(const SimWorldSnapshot& Snapshot);
    bool AttachCoreNetwork(const SimClientNetHooks& Hooks);
    // 需要跨热重载保留网络连接时，由宿主用 AttachCoreNetwork 提供收发回调。
    bool ConnectCoreUdp(const FString& Host, uint16 Port, uint64 Token);
    bool ConnectUdpAndReinit(const FString& Host, uint16 Port, uint64 Token, int32 AssignedSlot);
    bool ConnectWithLobbyTicket(const FString& Host, int32 Port, const FString& ConnectTokenHex,
                                const FString& MapCrc64Hex, int32 SlotId, int32 AssignedWeapon,
                                const FString& ModeId = FString(), int32 GadgetId = 0);
    bool RestartLocalMatch();
    // 只有新地图和新对局都准备好，才让界面看到新的编号。
    bool SwitchLocalMap(const FString& MapId);
    const FString& GetCurrentMapId() const;
    const FString& GetCurrentThemeId() const;
    // 地图和模式只在换局时更新。旧版核心没有地图查询接口，届时各字段为零。
    const SimMapInfo& GetMapInfo() const;
    const FString& GetCurrentModeId() const;
    bool IsLocalSession() const;
    int32 GetWeaponCount() const;
    bool GetWeaponInfo(int32 Id, SimWeaponInfo& Out) const;
    // 本导演切换或成功重载核心时更新代号，界面可用来判断看到的还是不是之前的实例。
    uint64 GetCoreGeneration() const;
    // 返回最近一次重载尝试所耗的毫秒数，成功与否由 ReloadCore 的返回值区分。
    double GetLastReloadMs() const;
    // 取得可向玩家显示的连接阶段，例如本地对局、等待 UDP 确认或已经收到确认。
    FString GetConnectionLabel() const;
    // 返回接收大厅票据后缓存的装备编号，切换核心时会先将该记录重置为零。
    int32 GetAssignedWeapon() const;
    // 本地开局按约定携带破片手雷，联机装备则随大厅票据一起确认。
    int32 GetAssignedGadget() const;
    UBfHarborFX* GetFeedback() const;
    // 特效只查询装饰物附近的范围，实际碰撞位置仍由核心提供，单位为厘米。
    bool IsRangeMetalImpact(const FVector& WorldPosition) const;
    UFUNCTION(BlueprintCallable, Category="Core")
    // BlueprintCallable 让关卡蓝图可像调用节点那样发出请求，实际热重载仍通过 C++ 桥接对象执行。
    bool ReloadCore();
    UFUNCTION(BlueprintCallable, Category="Core")
    void SetLocalInput(float YawDegrees, float PitchDegrees, float Forward, float Right, int32 Buttons);
    UFUNCTION(BlueprintCallable, Category="Presentation")
    void BindSoldierAnimation(int32 Slot, UBfSoldierAnimInstance* Instance);

private:
    friend class FBfBattlefieldController;
    void Present(const bf::shell::BfFrame& Frame, const FBfUserSettings& Settings);

    // 普通 C++ 控制器不会被 UE 扫描。共享资源和临时替换下来的原材质必须让导演持有。
    UPROPERTY() TObjectPtr<USceneComponent> BattlefieldRoot;
    UPROPERTY() TObjectPtr<UStaticMesh> CubeMesh;
    UPROPERTY() TObjectPtr<UStaticMesh> SphereMesh;
    UPROPERTY() TObjectPtr<UStaticMesh> CylinderMesh;
    UPROPERTY() TObjectPtr<UMaterialInterface> SurfaceMaterial;
    UPROPERTY() TObjectPtr<UMaterialInterface> BeamMaterial;
    UPROPERTY(Transient) TArray<TObjectPtr<UMaterialInstanceDynamic>> FigurePaint;
    UPROPERTY(Transient) TObjectPtr<UMaterialInterface> FadeSurface;
    UPROPERTY() TObjectPtr<UBfHarborFX> HarborFX;

    TUniquePtr<FBfBattlefieldController> Battlefield;
    TUniquePtr<FBfSoldierFigurePool> SoldierPool;
    TUniquePtr<FBfCoreSessionController> Session;
};
