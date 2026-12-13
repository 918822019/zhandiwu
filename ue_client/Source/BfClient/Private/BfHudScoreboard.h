#pragma once

#include "BfHudCanvas.h"

namespace BfHud
{
// 战时计分板和结算页读取同一份帧数据，不在界面内重复累加分数。
void DrawScoreboard(const FOverlay& D, const BfFrame& F, int32 Local);
void DrawResults(const FOverlay& D, const BfFrame& F, int32 Local);
} // namespace BfHud
