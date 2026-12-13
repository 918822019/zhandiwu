#pragma once

struct FBfBattlefieldBuilder;

namespace BfBattlefield
{
    // 靶场和普通灰盒共用日光，只有靶场启用专属的冷色校正。
    void BuildDaylight(FBfBattlefieldBuilder& Scene, bool bTraining);
}
