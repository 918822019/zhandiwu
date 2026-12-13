#pragma once

struct FBfBattlefieldBuilder;
class UMaterialInstanceDynamic;

namespace BfBattlefield
{
    // 天空和水面共享全景图的亮度和旋转角度，使倒影与远处景色对齐。
    bool BuildHarborLight(FBfBattlefieldBuilder& Scene, UMaterialInstanceDynamic* WaterMI);
}
