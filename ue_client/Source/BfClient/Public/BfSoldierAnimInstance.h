#pragma once

#include "CoreMinimal.h"
#include "Animation/AnimInstance.h"
#include "BfSoldierAnimInstance.generated.h"

// 动画实例为骨骼网格提供动作参数。蓝图可读姿态、动画编号和生命值，以便选择要播放的动画；这些字段由导演从核心帧填充。
// 每个士兵可以有自己的动画实例。蓝图是 UE 的可视化脚本，能读取下面标成 BlueprintReadOnly 的值，
// 例如根据姿态选择站立或蹲伏动画。动画的播放进度不会反过来修改模拟核心。
UCLASS(Blueprintable, BlueprintType)
class BFCLIENT_API UBfSoldierAnimInstance : public UAnimInstance
{
    GENERATED_BODY()
public:
    // 姿态与动作编号是一对不同的信息。同一姿态下也可以切换动作。
    UPROPERTY(BlueprintReadOnly, Category="Core Pose")
    int32 CoreStance = 0;
    UPROPERTY(BlueprintReadOnly, Category="Core Pose")
    int32 CoreAnimId = 0;
    UPROPERTY(BlueprintReadOnly, Category="Core Pose")
    int32 CoreHealth = 0;
    // 是否显示由导演传入，不能只看血量推断，未使用的角色槽位也需要隐藏。
    UPROPERTY(BlueprintReadOnly, Category="Core Pose")
    bool bCoreVisible = false;

    // 一次写入同一槽位的四项数据，避免分别读取多帧造成姿态和可见性不一致。已绑定的实例由导演在 Present 中更新。
    void SetCorePose(uint8 Stance, uint16 AnimId, uint8 Health, bool bVisible);
};
