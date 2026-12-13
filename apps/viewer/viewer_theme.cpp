#include "viewer_theme.hpp"

#include <algorithm>

namespace viewer_ui {
namespace frost {

// 用半透明深底压暗后方场景，再叠一圈薄亮边来模拟磨砂感。圆角参数是短边的比例，换算后不同尺寸的卡片圆角一致。
void GlassCard(Rectangle r, Color fill, Color border, float radius) {
    if (r.width <= 0 || r.height <= 0) return;
    const float roundness = std::clamp(2 * radius / std::min(r.width, r.height), 0.f, 1.f);
    DrawRectangleRounded(r, roundness, 6, fill);
    DrawRectangleRoundedLines(r, roundness, 6, border);
}

// 强调线贴着卡片内侧，留出两端的圆角。横线标出标题，竖线标出阵营或当前选项。
void AccentEdge(Rectangle r, Color tint, bool top) {
    Rectangle stripe = top ? Rectangle{r.x + 8, r.y + 1, r.width - 16, 3}
                           : Rectangle{r.x + 1, r.y + 6, 3, r.height - 12};
    if (stripe.width > 0 && stripe.height > 0) DrawRectangleRounded(stripe, 1, 4, tint);
}

// 胶囊只负责外观。鼠标是否按下由菜单判断，这样武器栏等纯展示控件也能复用。
void Pill(Rectangle r, bool selected, bool hover, bool enabled, Color accent) {
    const Color fill = !enabled ? inset : selected ? accent : hover ? raised : glass;
    const Color border = enabled && (selected || hover) ? accent : edge;
    GlassCard(r, fill, border, r.height * .5f);
}

// 比例 0 是空槽，1 是满槽。限制范围，避免进度跑出底槽，空槽时也不画宽度为零的圆角矩形。
void Progress(Rectangle r, float fraction, Color tint) {
    DrawRectangleRounded(r, 1, 4, track);
    r.width *= std::clamp(fraction, 0.f, 1.f);
    if (r.width > 0) DrawRectangleRounded(r, 1, 4, tint);
}

} // namespace frost

float UiText::width(const char* text, float size) const {
    return MeasureTextEx(font, text, size, 0).x;
}

void UiText::draw(const char* text, float x, float y, float size, Color tint) const {
    DrawTextEx(font, text, {x, y}, size, 0, tint);
}

void UiText::center(const char* text, Vector2 at, float size, Color tint) const {
    draw(text, at.x - width(text, size) / 2, at.y - size / 2, size, tint);
}

// 短标签按可用宽度缩小，长账号或服务器消息另用菜单裁剪区，不把 UTF-8 文本从中间切开。
void UiText::fit(const char* text, Rectangle box, float size, Color tint) const {
    const float scale = std::min(1.f, box.width / std::max(1.f, width(text, size)));
    center(text, {box.x + box.width * .5f, box.y + box.height * .5f}, size * scale, tint);
}

} // namespace viewer_ui
