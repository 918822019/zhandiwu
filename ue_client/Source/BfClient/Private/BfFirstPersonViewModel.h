#pragma once

// ============================================================================
// 文件导读：UE 第一人称视角与持枪双臂表现控制器（FBfFirstPersonViewModel）
// ----------------------------------------------------------------------------
// 小白理解：负责把模拟核心算出的“脚底坐标”加上眼高与呼吸/奔跑/后坐力偏移，
//   驱动第一人称相机、武器模型切换、瞄准开镜（ADS）与程序化双臂骨架姿态。
// ============================================================================

#include "CoreMinimal.h"

class ABfFirstPersonPawn;
class ABfRenderDirectorActor;
class APlayerController;
class USceneComponent;
struct FBfDeployUpdate;
namespace bf::shell { struct BfFrame; }

// 本帧视角采样结果：Yaw/Pitch 包含呼吸偏移，画面渲染与提交给核心的朝向必须完全一致。
struct FBfFirstPersonLook
{
    float Yaw, Pitch;
    float DX, DY;
    bool bAds;
};

// 由 ABfFirstPersonPawn 持有的第一人称表现子控制器。
class FBfFirstPersonViewModel final
{
public:
    explicit FBfFirstPersonViewModel(ABfFirstPersonPawn& InPawn) : Pawn(InPawn) {}

    void BuildViewModel();                                          // 搭建第一人称双臂关节与各把主武器零件模型
    void ShowWeapon(int32 Id);                                      // 按目录武器编号切换当前显示的武器外观
    void ApplyDeployment(const FBfDeployUpdate& Update);            // 根据存活/复盘/部署俯冲阶段显示或隐藏武器模型
    float UpdateAim(float Dt, bool bAds);                           // 平滑推进开镜进度（0=腰射，1=完全开镜）
    FBfFirstPersonLook ApplyBreathing(float Dt, bool bSteady, FBfFirstPersonLook Look); // 叠加开镜呼吸晃动（按住屏息可减弱）
    void UpdateVisuals(float Dt, int32 Slot, bool bFreshFrame, const FBfFirstPersonLook& Look,
                       APlayerController& PC, const ABfRenderDirectorActor& Director); // 每帧汇总核心位置、眼高、后坐力与枪口火光

    bool IsWeaponModelVisible(int32 Id) const;                      // 指定武器外观当前是否可见
    bool HasScope() const;                                          // 当前手持武器是否带高倍镜（如狙击枪）
    float GetEyeHeight() const { return Eye; }                      // 当前平滑后的眼睛高度（单位：厘米）
    bool IsAiming() const { return Aim > 0.5f; }                    // 是否处于开镜状态
    bool IsScopeReady() const { return Aim > 0.85f; }               // 狙击镜画面是否已完全展开
    float GetCrosshairBloom() const { return Bloom; }               // 当前准星扩散程度（移动/开火增大）
    float GetMoveFraction() const { return Movement; }              // 当前水平移动速度占比（驱动脚步起伏）

private:
    void PoseArms(float ReloadPhase, bool bVisible);                // 根据武器和换弹进度摆好双臂各关节位置
    void UpdateMovement(float Dt, const FVector& Feet, const bf::shell::BfFrame& F,
                        const FBfFirstPersonLook& Look, bool bAlive);
    void UpdateEffects(float Dt, const FVector& Feet, const bf::shell::BfFrame& F,
                       int32 Slot, bool bPlayEvents, float KickScale);

    // Pawn 保存网格组件的强引用。下面的关节也通过 AddInstanceComponent 登记在 Pawn 上。
    ABfFirstPersonPawn& Pawn;
    TArray<int32> PartStarts; // 外观 i 对应的零件范围为第 i 个起点到下一个起点之前。
    int32 ShownModel = 0;     // 外观序号与目录里的装备编号可以不同。
    struct FViewArm
    {
        USceneComponent* Shoulder{};
        USceneComponent* Elbow{};
        USceneComponent* Wrist{};
        USceneComponent* Fingers{};
    };
    FViewArm Arms[2]{};
    float Sprint = 0.f, Tuck = 0.f, Equip = 0.f, VerticalLag = 0.f;
    bool bArmsHidden = false;
    FVector PreviousFeet = FVector::ZeroVector;
    bool bHasFeet = false;
    float Eye = 162.f;
    float BreathWeight = 0.f, BreathPhase = 0.f;
    float Aim = 0.f, Movement = 0.f, Phase = 0.f, Kick = 0.f, FlashTime = 0.f, Lowering = 0.f;
    float Bloom = 0.f, Flinch = 0.f, Tremor = 0.f;
    FVector2D Sway = FVector2D::ZeroVector;
    int32 ShownWeapon = INDEX_NONE;
};
