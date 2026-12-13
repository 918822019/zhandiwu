#pragma once

#include "CoreMinimal.h"
#include "GameFramework/HUD.h"
#include "sim_ffi_c_abi.h"
#include "BfTacticalHUD.generated.h"

class ABfRenderDirectorActor;

// HUD 是本机玩家看到的屏幕覆盖层。DrawHUD 使用当前帧已有的数据画分数、小地图、生命值和装备栏。
// 界面只能读取这些数据，不能替核心修改分数或判定命中。
UCLASS()
class BFCLIENT_API ABfTacticalHUD : public AHUD
{
    GENERATED_BODY()
public:
    virtual void DrawHUD() override;
    // 测试通过这个只读接口观察 F9 的结果，面板是否展开由 DrawHUD 在本机处理，与网络无关。
    bool IsTelemetryVisible() const { return bShowTelemetry; }
    void SetMenuOpen(bool bOpen);
    // 读取 HUD 记录的菜单状态，反映本机界面是否应隐藏普通对局覆盖层。
    bool IsMenuOpen() const { return bMenuOpen; }
    void SetMinimapRotate(bool bRotate);
    void SetHudScale(float Scale);
    void SetShowTelemetry(bool bShow);
    void SetShowWorldMarkers(bool bShow);
    void ShowCommoToast(const FString& Message);
    void ShowCommoToast(int32 CommandIndex);
    // 落地后复用通讯提示的显示位置。部署地图也复用原小地图的敌人显示期限。
    void ShowDeployToast(uint8 SpawnPointId, bool bTakeover);
    bool IsEnemyRevealed(int32 Slot) const;
    FString GetLatestKillText() const;
    // 返回是否展开双方计分板，供其他本机界面协调互斥显示。
    bool IsScoreboardOpen() const { return bScoreboardOpen; }
    // 提供全屏地图的开关状态；左下角常驻的小地图由单独的绘制路径负责。
    bool IsFullMapOpen() const { return bFullMapOpen; }
    bool IsCommoRoseOpen() const { return Combat.RoseOpen; }

    struct FCombatState
    {
        struct FKill { double Until{}; uint8 Shooter{}, Target{}; bool Headshot{}; };
        struct FScore { double Until{}; const TCHAR* Chinese{}; const TCHAR* English{}; };
        FKill Kills[5]{};
        FScore Scores[5]{};
        int32 NextKill{}, NextScore{}, Damage{}, LastLocal{INDEX_NONE};
        uint32 LastCaptures{};
        int32 BannerFlag{INDEX_NONE};
        float BannerProgress{};
        double BannerTime{};
        bool DamageHeadshot{}, HitHeadshot{}, RoseOpen{};
        FVector2D RoseCursor{0, -1}, AttackerXY{};
        int32 RoseSector{};
        double DamageTextUntil{}, DirectionUntil{}, HitUntil{};

        // 四杀以上用同一枚徽章。只保留最近四次击杀的时刻，就能判断任意连续六秒内的最高档。
        double KillTimes[4]{}, StreakUntil{};
        int32 RecentKills{};

        // 第一帧只记基线。每个据点独立计时，同一帧多点易手也不会互相覆盖。
        struct FObjective
        {
            uint8 Owner{}, PreviousOwner{};
            double ReportUntil{};
        };
        FObjective Objectives[SIM_MAX_FLAGS]{};
        int32 ObjectiveCount{};
        int32 OrderFlag{INDEX_NONE};
        double OrderUntil{};
    };

private:
    TWeakObjectPtr<ABfRenderDirectorActor> Director;
    bool bShowTelemetry = false;
    bool bMenuOpen{}, bScoreboardOpen{}, bFullMapOpen{}, bMinimapRotate{};
    bool bShowWorldMarkers = true;
    float HudScale = 1.f;
    int32 MinimapZoomIndex{};
    double EnemyRevealUntil[SIM_MAX_PLAYERS]{};
    double NetworkWindowStart = -1, LossWarningUntil = -1, RollbackWarningUntil = -1;
    uint32 WindowDrops{};
    uint64 WindowRollbacks{};
    FCombatState Combat{};
    FString CommoToast;
    int32 ToastCommand = INDEX_NONE;
    bool bToastDefend{}; // 保留发令时的攻守语义，避免据点易手后提示突然改口。
    double ToastUntil{};
    uint64 LastRenderSequence{}, LastCoreGeneration{};
    uint32 LastPredTick{};
    // 本局时钟读模拟步数，进入结算后保留最后一秒的值。
    uint32 MatchSeconds{};
    bool bPreviouslyMatchOver{};
    uint64 LastDrawFrame = MAX_uint64;
};

