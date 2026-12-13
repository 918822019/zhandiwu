#pragma once

// Frostbite 风格的公共画笔。这里只有 Raylib 的颜色与屏幕坐标，完全不需要知道对局规则。
#include "viewer_content.hpp"
#include <raylib.h>

namespace viewer_ui {

namespace frost {
// 与 UE 端 BfSlateStyle 一样用冰蓝强调操作、琥珀提示等待。最后一个数是透明度，255 表示完全不透光。
inline constexpr Color blue{43,182,255,255}, amber{245,166,35,255}, red{232,69,60,255};
inline constexpr Color white{244,248,251,255}, muted{180,197,202,255}, dim{129,153,166,255};
inline constexpr Color glass{22,39,52,228}, raised{40,76,98,240}, inset{12,25,36,233};
inline constexpr Color edge{204,231,248,62}, track{117,149,169,105}, selection{39,108,151,255};

void GlassCard(Rectangle r, Color fill = glass, Color border = edge, float radius = 7.f);
void AccentEdge(Rectangle r, Color tint, bool top = false);
void Pill(Rectangle r, bool selected, bool hover = false, bool enabled = true, Color accent = blue);
void Progress(Rectangle r, float fraction, Color tint);
} // namespace frost

// 战术标记比菜单边框更亮，叠在灰色建筑上也能区分友方、敌方和同小队成员。
inline constexpr Color hud_panel = frost::glass;
inline constexpr Color hud_ally{96,197,255,255}, hud_enemy{255,109,97,255}, hud_squad{154,237,133,255};

// 把字体和语言一起传给绘制函数。默认 DrawText 只认识内置字形，中文必须用同一份 Font 来测宽和绘制。
struct UiText {
    Font font;
    bool chinese;
    // 菜单和战斗画面借用同一份内容，切图时只需要更新一次。
    const ViewerContent& content;

    const char* label(const char* en, const char* zh) const { return chinese ? zh : en; }
    float width(const char* text, float size) const;
    void draw(const char* text, float x, float y, float size, Color tint = frost::white) const;
    void center(const char* text, Vector2 at, float size, Color tint = frost::white) const;
    void fit(const char* text, Rectangle box, float size, Color tint = frost::white) const;
};

} // namespace viewer_ui
