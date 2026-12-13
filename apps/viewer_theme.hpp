#pragma once

// Frostbite 风格的公共画笔。这里只有 Raylib 的颜色与屏幕坐标，完全不需要知道对局规则。
#include "viewer_content.hpp"
#include <raylib.h>
#include <algorithm>

namespace viewer_ui {

namespace frost {
// 与 UE 端 BfSlateStyle 一样用冰蓝强调操作、琥珀提示等待。最后一个数是透明度，255 表示完全不透光。
inline constexpr Color blue{43,182,255,255}, amber{245,166,35,255}, red{232,69,60,255};
inline constexpr Color white{244,248,251,255}, muted{180,197,202,255}, dim{129,153,166,255};
inline constexpr Color glass{22,39,52,228}, raised{40,76,98,240}, inset{12,25,36,233};
inline constexpr Color edge{204,231,248,62}, track{117,149,169,105}, selection{39,108,151,255};

// 用半透明深底压暗后方场景，再叠一圈薄亮边来模拟磨砂感。圆角参数是短边的比例，换算后不同尺寸的卡片圆角一致。
inline void GlassCard(Rectangle r, Color fill=glass, Color border=edge, float radius=7.f) {
    if (r.width<=0 || r.height<=0) return;
    const float roundness=std::clamp(2*radius/std::min(r.width,r.height),0.f,1.f);
    DrawRectangleRounded(r,roundness,6,fill);
    DrawRectangleRoundedLines(r,roundness,6,border);
}

// 强调线贴着卡片内侧，留出两端的圆角。横线标出标题，竖线标出阵营或当前选项。
inline void AccentEdge(Rectangle r, Color tint, bool top=false) {
    Rectangle stripe = top ? Rectangle{r.x+8,r.y+1,r.width-16,3}
                           : Rectangle{r.x+1,r.y+6,3,r.height-12};
    if (stripe.width>0 && stripe.height>0) DrawRectangleRounded(stripe,1,4,tint);
}

// 胶囊只负责外观。鼠标是否按下由菜单判断，这样武器栏等纯展示控件也能复用。
inline void Pill(Rectangle r, bool selected, bool hover=false, bool enabled=true, Color accent=blue) {
    const Color fill = !enabled ? inset : selected ? accent : hover ? raised : glass;
    const Color border = enabled && (selected || hover) ? accent : edge;
    GlassCard(r,fill,border,r.height*.5f);
}

// 比例 0 是空槽，1 是满槽。限制范围，避免进度跑出底槽，空槽时也不画宽度为零的圆角矩形。
inline void Progress(Rectangle r, float fraction, Color tint) {
    DrawRectangleRounded(r,1,4,track);
    r.width*=std::clamp(fraction,0.f,1.f);
    if (r.width>0) DrawRectangleRounded(r,1,4,tint);
}
} // namespace frost

// 战术标记比菜单边框更亮，叠在灰色建筑上也能区分友方、敌方和同小队成员。
inline constexpr Color hud_panel=frost::glass;
inline constexpr Color hud_ally{96,197,255,255}, hud_enemy{255,109,97,255}, hud_squad{154,237,133,255};

// 把字体和语言一起传给绘制函数。默认 DrawText 只认识内置字形，中文必须用同一份 Font 来测宽和绘制。
struct UiText {
    Font font;
    bool chinese;
    // 菜单和战斗画面借用同一份内容，切图时只需要更新一次。
    const ViewerContent& content;

    const char* label(const char* en, const char* zh) const { return chinese ? zh : en; }

    float width(const char* text, float size) const {
        return MeasureTextEx(font,text,size,0).x;
    }

    void draw(const char* text, float x, float y, float size, Color tint=frost::white) const {
        DrawTextEx(font,text,{x,y},size,0,tint);
    }

    void center(const char* text, Vector2 at, float size, Color tint=frost::white) const {
        draw(text,at.x-width(text,size)/2,at.y-size/2,size,tint);
    }

    // 短标签按可用宽度缩小，长账号或服务器消息另用菜单裁剪区，不把 UTF-8 文本从中间切开。
    void fit(const char* text, Rectangle box, float size, Color tint=frost::white) const {
        const float scale=std::min(1.f,box.width/std::max(1.f,width(text,size)));
        center(text,{box.x+box.width*.5f,box.y+box.height*.5f},size*scale,tint);
    }
};

} // namespace viewer_ui
