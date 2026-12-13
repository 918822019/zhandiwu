#pragma once

// ============================================================================
// 文件导读：UE 战斗 HUD 绘图与轮盘指令模块接口（namespace BfHud）
// ----------------------------------------------------------------------------
// 小白理解：本头文件列出所有战斗中的屏幕 2D 叠加元素（命中/击杀反馈、狙击镜、
//   受击红框方向、世界空间队友/据点图标、占点横幅以及快捷无线电轮盘 CommoRose）。
//   注意：绘图函数只负责画画面，音效提示统一通过 FCombatCues 交回上层播放。
// ============================================================================

#include "BfHudCanvas.h"
#include "BfTacticalHUD.h"

namespace BfHud
{
using FBfCombatHudState = ABfTacticalHUD::FCombatState;

// 同一帧有多个击杀或多处据点易手时，只播一次对应音效；绘制函数本身不负责发声。
struct FCombatCues
{
    int32 Streak{};       // 本帧新触发的连杀数（>0 时播放连杀提示音）
    bool bFlagChanged{};  // 本帧是否有据点完成易手（播放占点音效）
};

// 下达快捷无线电指令（例如攻击/防守某据点），返回是否成功触发。
bool IssueCommoCommand(FBfCombatHudState& State, int32 Id, double Now, bool& bDefend);
// 查询当前仍然生效的小队指令标记（供世界空间与小地图高亮显示）。
FOrderMarker ActiveOrder(const FBfCombatHudState& State, double Now);
// 根据指令编号和攻防标志取得对应的中英文展示文案。
FHudLabel CommoLabel(int32 Id, bool bDefend);
// 根据最新一帧核心状态更新连杀、击杀播报与占点变化状态，返回需要触发的音效提示。
FCombatCues UpdateCombat(FBfCombatHudState& State, const BfFrame& F, int32 Local, double Now);
// 将玩家槽号转为展示名称（本机显示自己，其余显示队内呼号）。
const TCHAR* CombatName(uint8 Slot, int32 Local);
// 绘制屏幕中央命中标记、击杀提示与右上角击杀播报列表。
void DrawCombatFeedback(const FOverlay& D, const FBfCombatHudState& State, const BfFrame& F,
                        int32 Local, double Now);
// 绘制开镜准星或全屏狙击镜黑边与刻度线。
void DrawSight(const FOverlay& D, bool bSniper);
// 绘制低血量边缘暗红脉动与受击方向指示弧。
void DrawCombatMask(const FOverlay& D, const FBfCombatHudState& State, const BfFrame& F,
                    int32 Local, float Yaw, double Now);
// 将 3D 世界里的据点旗标、队友菱形与小队指令投影绘制到 2D 屏幕上。
void DrawWorldMarkers(const FOverlay& D, const BfFrame& F, int32 Local, APlayerController& PC, bool bAiming,
                      const FOrderMarker& Order);
// 在屏幕顶部绘制正在争夺的据点进度条与占领状态横幅。
void DrawCaptureBanner(const FOverlay& D, const ABfRenderDirectorActor& Director, const BfFrame& F,
                       int32 Local, FBfCombatHudState& State, double Now);
// 处理快捷指令轮盘（CommoRose）的按键开关与鼠标悬停选择。
void UpdateCommoRose(FBfCombatHudState& State, APlayerController& PC, ABfTacticalHUD& Hud,
                     bool bAllowed, const SimMatchHudState& Match);
// 绘制屏幕中央的快捷指令扇形轮盘。
void DrawCommoRose(const FOverlay& D, const FBfCombatHudState& State, const SimMatchHudState& Match);
} // namespace BfHud
