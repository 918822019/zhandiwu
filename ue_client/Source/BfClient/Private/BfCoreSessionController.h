#pragma once

#include "CoreMinimal.h"
#include "BfShellCoreBridge.h"
#include "Templates/Function.h"
#include "Templates/UniquePtr.h"

class APlayerController;
class ABfFirstPersonPawn;

// 一个控制器只管理一场对局。切换地图时先试开新的核心，场景搭好之后才替换旧核心。
class FBfCoreSessionController final
{
public:
    // 用引用就能读到蓝图的最新设置，也能把服务器确认的槽号写回导演。
    // 回调只在开局、切图或重开时同步执行。控制器不保存任何场景组件。
    struct FBindings
    {
        const FString& CoreDllPath;
        FString& MapPath;
        int32& LocalSlot;
        TFunction<bool(const TArray<uint8>&)> BuildBattlefield;
        TFunction<void()> ResetPresentation;
    };

    explicit FBfCoreSessionController(FBindings InBindings) : Bindings(MoveTemp(InBindings)) {}
    bool Initialize(bool bStartLocalMatch);
    void Shutdown() { Core.Reset(); }
    bool SwitchLocalMap(const FString& MapId);
    bool RestartLocalMatch();
    bool ReloadCore();

    void QueueSnapshot(const SimWorldSnapshot& Snapshot);
    bool AttachCoreNetwork(const SimClientNetHooks& Hooks);
    bool ConnectCoreUdp(const FString& Host, uint16 Port, uint64 Token);
    bool ConnectUdpAndReinit(const FString& Host, uint16 Port, uint64 Token, int32 AssignedSlot);
    bool ConnectWithLobbyTicket(const FString& Host, int32 Port, const FString& ConnectTokenHex,
                                const FString& MapCrc64Hex, int32 SlotId, int32 AssignedWeapon,
                                const FString& ModeId, int32 GadgetId);
    FString GetConnectionLabel() const;
    bool IsLocalSession() const { return bLocalSession; }

    // 暂停时仍要刷新音量。没有新帧时则跳过显示，避免把上一帧的事件再播一遍。
    enum class ETickResult : uint8 { NoFrame, Paused, Ready };
    ETickResult TickAndBatchFrame(float DeltaSeconds, const APlayerController* PC,
                                  const ABfFirstPersonPawn* Pawn, bool bReadLocalInput, float MouseSensitivity);
    void SetLocalInput(float YawDegrees, float PitchDegrees, float Forward, float Right, int32 Buttons);
    const SimInputCmd& GetInput() const { return Input; }
    const bf::shell::BfFrame& GetFrame() const { return Batcher.Frame(); }

    // 显示层直接读会话缓存，不需要每帧跨 DLL 查询，也不会拿到已卸载的 DLL 内的地址。
    const FString& GetCurrentMapId() const { return CurrentMapId; }
    const SimMapInfo& GetMapInfo() const { return MapInfo; }
    const FString& GetCurrentModeId() const { return CurrentModeId; }
    int32 GetWeaponCount() const { return WeaponCount; }
    bool GetWeaponInfo(int32 Id, SimWeaponInfo& Out) const;
    int32 GetAssignedWeapon() const { return AssignedWeaponId; }
    int32 GetAssignedGadget() const { return bLocalSession ? 2 : AssignedGadgetId; }
    uint64 GetCoreGeneration() const { return CoreGeneration; }
    double GetLastReloadMs() const { return LastReloadMs; }
    float GetMaxExplosiveStepCm() const { return MaxExplosiveStepCm; }
    bool IsExplosive(int32 Id) const;

private:
    TUniquePtr<bf::shell::BfShellCoreBridge> OpenCore(int32 Slot, const TArray<uint8>& Bytes, const FString& Path) const;
    void UseNewCore(TUniquePtr<bf::shell::BfShellCoreBridge> Candidate, int32 Slot);
    void CacheCoreInfo();
    void ResetRound(int32 Slot);
    bool ReplaceBattlefield(const FString& MapId, const FString& Path, TArray<uint8>&& Bytes);
    bool RebuildLocalMatch();
    void SetUdpEndpoint(const FString& Host, uint16 Port);
    void UpdateUdpAck(const bf::shell::BfFrame& Frame);
    void ReadInput(const APlayerController& Controller, float MouseSensitivity);

    FBindings Bindings;
    TUniquePtr<bf::shell::BfShellCoreBridge> Core;
    TArray<uint8> MapBytes;
    FString CurrentMapId, CurrentModeId;
    SimMapInfo MapInfo{};
    int32 WeaponCount = 0;
    TArray<SimWeaponInfo> WeaponInfo;
    float MaxExplosiveStepCm = 0.f;
    uint64 CoreGeneration = 0;
    double LastReloadMs = 0.0;

    // 发出连接请求后先等待确认。只有新确认号到达才算收到了服务器的回复。
    enum class EConnection : uint8 { Offline, Local, LocalRestart, External, Waiting, Connected, TimedOut };
    EConnection Connection = EConnection::Offline;
    FString UdpEndpoint;
    int32 AssignedWeaponId = 0, AssignedGadgetId = 0;
    bool bLocalSession = false;
    uint32 LastUdpAck = 0;
    double LastUdpAckTime = 0.0;
    bool bWarnedUdpSilence = false;

    // 快照和渲染帧的存储随会话一次分配，每帧只改写其中的内容。
    bf::shell::BfRenderFrameBatcher Batcher;
    SimWorldSnapshot PendingSnapshot{};
    SimInputCmd Input{};
    bool bHasSnapshot = false;
    bool bHadLocalPawn = false;
    float Yaw = 0, Pitch = 0;
};
