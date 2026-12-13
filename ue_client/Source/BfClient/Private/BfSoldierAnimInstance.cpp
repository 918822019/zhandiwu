#include "BfSoldierAnimInstance.h"

// 只有通过导演 BindSoldierAnimation 绑定到槽位的实例会收到这些值。动画蓝图可以据此切换动作，无须再向核心查询。
void UBfSoldierAnimInstance::SetCorePose(uint8 Stance, uint16 AnimId, uint8 Health, bool bVisible)
{
    // 槽位相当于角色在本帧数组里的座号。这里拷贝四个值，下一帧复用数组时动画仍能读到本次数据。
    CoreStance = Stance;
    CoreAnimId = AnimId;
    CoreHealth = Health;
    bCoreVisible = bVisible;
}
