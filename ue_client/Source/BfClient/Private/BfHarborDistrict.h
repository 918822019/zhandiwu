#pragma once

struct FBfBattlefieldBuilder;
struct FBfHarborPalette;

namespace BfBattlefield
{
    // 在已经画好的河岸和桥面周围补上街巷、房屋、码头与天际线。
    void BuildHarborDistrict(FBfBattlefieldBuilder& Scene, FBfHarborPalette& Palette);
}
