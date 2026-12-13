#pragma once

struct FBfBattlefieldBuilder;

namespace BfBattlefield
{
    // 按实际地坪和外墙尺寸布景，让矩形货场和正方形靶场使用同一套画法。
    bool BuildTrainingRange(FBfBattlefieldBuilder& Scene);
}
