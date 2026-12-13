#pragma once

#include "BfHudCanvas.h"
#include "sim_ffi_c_abi.h"

namespace BfHud
{
// 全图与小地图共用同一份敌人可见期限，也共用本帧选中的队伍指令。
void UpdateEnemyReveals(const BfFrame& F, int32 Local, double Now, double (&Until)[SIM_MAX_PLAYERS]);
void DrawMapAndHealth(const FOverlay& D,const ABfRenderDirectorActor& Director,const BfFrame& F,
                      int32 Local,float Yaw,bool bDamage,bool bRotate,int32 ZoomIndex,
                      const double (&EnemyRevealUntil)[SIM_MAX_PLAYERS],double Now, const FOrderMarker& Order);
void DrawFullMap(const FOverlay& D,const ABfRenderDirectorActor& Director,const BfFrame& F,
                 int32 Local,float Yaw,const double (&EnemyRevealUntil)[SIM_MAX_PLAYERS],double Now, const FOrderMarker& Order);
} // namespace BfHud
