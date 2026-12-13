#pragma once

#include "BfHudCanvas.h"

class ABfFirstPersonPawn;

namespace BfHud
{
// 采样网络计数与绘制装备分开，即使暂时隐藏装备栏也不会漏掉连接异常。
void UpdateNetworkWarnings(const BfFrame& F, double Now, double& WindowStart, uint32& WindowDrops,
                           uint64& WindowRollbacks, double& LossUntil, double& RollbackUntil);
void DrawShortcutHints(const FOverlay& D);
void DrawKit(const FOverlay& D, const ABfRenderDirectorActor& Director, const BfFrame& F, int32 Local,
             bool bPacketLoss, bool bRollingBack, bool bShowTelemetry, const ABfFirstPersonPawn* Pawn);
} // namespace BfHud
