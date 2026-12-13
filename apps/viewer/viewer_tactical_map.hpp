#pragma once

// 战斗 HUD 调用这些入口。坐标换算、投影标记和部署列表的布局只在实现文件里处理。
#include "viewer_hud.hpp"

namespace viewer_ui {

const char* MatchName(const UiText& ui);
const char* FlagName(const bf_format::SmapData& map, unsigned i);
int RadarSize();
void DrawObjectives(const UiText& ui, const TacticalDisplay& d, const SimMatchHudState& h,
                    const SimRenderView& v, const ViewerTeams& teams, const bf_format::SmapData& map,
                    Camera3D camera, double now);
void DrawRadar(const UiText& ui, const TacticalDisplay& d, const SimMatchHudState& h, const SimRenderView& v,
               const bf_format::SmapData& map, const ViewerTeams& teams, float yaw, bool rotate, bool large,
               int hp, double now);
void DrawDeployment(const UiText& ui, TacticalDisplay& d, const SimMatchHudState& h, const SimRenderView& v,
                    const bf_format::SmapData& map, const ViewerTeams& teams, unsigned ticks, bool interactive, double now);

} // namespace viewer_ui
