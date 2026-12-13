#pragma once

struct FBfBattlefieldBuilder;

namespace BfBattlefield
{
    // 返回 false 表示港区需要的资源未就绪，调用方可以恢复上一张地图。
    bool BuildRotterdam(FBfBattlefieldBuilder& Scene);
}
