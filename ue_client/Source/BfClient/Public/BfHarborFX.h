#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "Sound/SoundWaveProcedural.h"
#include "BfHarborFX.generated.h"

namespace bf { namespace shell { struct BfFrame; } }
class UAudioComponent;
class ABfRenderDirectorActor;
struct FBfHarborScene;
struct FBfHarborMix;
struct FBfUserSettings;

// 只给特效用的本帧参数，由导演从输入、地图和装备目录整理。核心接口保持不变。
struct FBfHarborView
{
    // 只在游戏线程的这一帧查询靶板位置，不把指针送入音频队列。
    const ABfRenderDirectorActor* Director = nullptr;
    bool bHarbor = false;
    bool bFireHeld = false;
    bool bLocalExplosive = false;
    float MaxExplosiveStepCm = 0.f;

    // 快照里没有弹体类别，按一段弹迹的长度估计。长度为零的是闲置的实例。
    bool IsExplosiveTrail(float LengthCm) const { return LengthCm > 0.f && LengthCm <= MaxExplosiveStepCm; }
};

// 音频设备会不断索取下一小段声音。这个临时声波对象在 BfHarborAudio.cpp 中生成左右声道的采样值。
// 音频线程只读写混音器里的数据，避免关卡已结束时还去访问角色或模拟核心。
UCLASS(Transient)
class UBfHarborWave final : public USoundWaveProcedural
{
    GENERATED_BODY()
public:
    explicit UBfHarborWave(const FObjectInitializer& Init);
    virtual int32 GeneratePCMData(uint8* PCMData, const int32 SamplesNeeded) override;
    TSharedPtr<FBfHarborMix, ESPMode::ThreadSafe> Mix;
};

// 导演在构造时创建这个组件，每帧调用 Present，把画面事件和音量送到港区特效与混音器。
// UCLASS 让 UE 可以创建和跟踪这个对象，即使关卡资源里没有手工放置它也要保留。
UCLASS()
class BFCLIENT_API UBfHarborFX final : public UActorComponent
{
    GENERATED_BODY()
public:
    // 切图时销毁旧特效，下一帧按新主题重建。只有港区需要固定的火源和运河水声。
    void ResetBattlefield();
    // 音效和烟幕都在本地表现层完成，不向模拟写入命中或伤害。
    void UseGadget(int32 Id, int32 Slot, uint32 Tick, FVector Origin, FVector Direction);
    void HoldBreath();
    void PlayStreak(int32 Count);
    void PlayRadio(bool bOrder);
    // 本地菜单暂停模拟后，声音仍要跟随设置，短暂的枪口灯也要及时熄灭。
    void UpdatePaused(const FBfUserSettings& Settings);
    void Present(const bf::shell::BfFrame& Frame, const FBfUserSettings& Settings,
                 const TArray<FTransform>& Walls, const FBfHarborView& View);
    virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

private:
    // Transient 表示声音只随这次对局存在。EndPlay 停播并断开引用，下一局重新创建。
    UPROPERTY(Transient) TObjectPtr<UAudioComponent> Ambience;
    UPROPERTY(Transient) TObjectPtr<UBfHarborWave> Wave;
    TSharedPtr<FBfHarborScene> Scene;
};
