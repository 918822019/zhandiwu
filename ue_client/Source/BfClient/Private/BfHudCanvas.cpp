#include "BfHudCanvas.h"
#include "BfContentCatalog.h"
#include "BfShellCoreBridge.h"
#include "GameFramework/HUD.h"
#include "Engine/Canvas.h"
#include "CanvasItem.h"
#include "BatchedElements.h"
#include "CanvasTypes.h"
#include "GlobalRenderResources.h"
#include "Fonts/FontMeasure.h"
#include "Framework/Application/SlateApplication.h"
#include "Rendering/SlateRenderer.h"

namespace BfHud
{
// 阵营强调色用于标记与计分板。票数条仍然单独使用上面的蓝、红两色。
FLinearColor Team(uint8 Owner)
{
    return Owner > 1 ? Dim : FLinearColor::FromSRGBColor(BfContentCatalog::GetFaction(Owner).Accent);
}

// 阵亡时角色会被暂时隐藏，本局战绩仍保留。小队栏和计分板都用同一条规则判断空位。
bool OnRoster(const BfFrame& F, int32 Slot)
{
    const SimSlotStats& Stats = F.hud.stats[Slot];
    return Slot == F.hud.local_slot_id || F.soldiers[Slot].scale[0] != 0 ||
           Stats.kills || Stats.deaths || Stats.headshots || Stats.captures || Stats.buildings_broken;
}

// 每八个连续槽号由双方各四人组成。目录给每支小队一个呼号，队内再用 1～4 区分成员。
FHudLabel SquadName(int32 Slot)
{
    const TCHAR* Name = BfContentCatalog::GetFaction(Slot % 2).Callsign(Slot / 8);
    return *Name ? FHudLabel(TEXT("%s"), Name) : FHudLabel(TEXT("%02d"), Slot / 8 + 1);
}

// 复制颜色并调整透明度，闪烁和淡出效果因此无需更改共享色板。
FLinearColor Opacity(FLinearColor C, float A)
{
    C.A *= A;
    return C;
}

// 将从零开始的旗点索引转为显示名。0 对应 A，1 对应 B，与场景里的旗标字母一致。
FHudLabel FlagName(int32 Index)
{
    return FHudLabel(TEXT("%c"), 'A' + Index);
}

// 把画布、字体和批量绘制的引擎头文件留在这一处。其他面板只关心逻辑坐标与颜色。
FOverlay::FOverlay(AHUD& InHUD, UCanvas& C, float Scale) : Hud(InHUD), Surface(C)
{
    ViewportScale = FMath::Max(.05f, FMath::Min(float(C.ClipX) / 1000.f, float(C.ClipY) / 740.f));
    S = Scale * ViewportScale;
    W = C.ClipX / S;
    H = C.ClipY / S;
}

// 同一个图形只向画布查一次批次。下标只在这次绘制中使用，绝不把引擎的临时指针保存到下一帧。
class FHudTriangles
{
public:
    explicit FHudTriangles(const FOverlay& D)
        : Batch(D.Surface.Canvas->GetBatchedElements(FCanvas::ET_Triangle, nullptr, GWhiteTexture, SE_BLEND_Translucent)),
          HitProxy(D.Surface.Canvas->GetHitProxyId()), Scale(D.S) {}

    int32 Vertex(FVector2D P, FLinearColor Color) const
    {
        // 画布存的是单精度屏幕坐标，缩放后只转换一次，直接交给对应的引擎接口。
        const FVector4f Pixel(float(P.X * Scale), float(P.Y * Scale), 0.f, 1.f);
        return Batch->AddVertexf(Pixel, FVector2f::ZeroVector, Color, HitProxy);
    }

    void Triangle(int32 A, int32 B, int32 C) const
    {
        Batch->AddTriangle(A, B, C, GWhiteTexture, SE_BLEND_Translucent);
    }

    // 两个三角形共用对角线的两个端点，每次只需要写四个顶点。
    void Quad(int32 A, int32 B, int32 C, int32 D) const
    {
        Triangle(A, B, C);
        Triangle(A, C, D);
    }

    void Solid(FVector2D A, FVector2D B, FVector2D C, FVector2D D, FLinearColor Color) const
    {
        const int32 I = Vertex(A, Color), J = Vertex(B, Color);
        const int32 K = Vertex(C, Color), L = Vertex(D, Color);
        Quad(I, J, K, L);
    }

private:
    FBatchedElements* Batch;
    FHitProxyId HitProxy;
    float Scale;
};

void FOverlay::ShadedTriangle(FVector2D A, FVector2D B, FVector2D C, FLinearColor CA, FLinearColor CB,
                              FLinearColor CC) const
{
    const FHudTriangles Mesh(*this);
    const int32 I = Mesh.Vertex(A, CA), J = Mesh.Vertex(B, CB), K = Mesh.Vertex(C, CC);
    Mesh.Triangle(I, J, K);
}

void FOverlay::Wash(float X, float Y, float Width, float Height, bool Corner) const
{
    constexpr float Steps[] = {0.f, .24f, .50f, .76f, 1.f};
    auto OpacityAt = [&](float U, float V)
    {
        if (Corner)
        {
            return .58f * FMath::SmoothStep(0.f, .59f, U) * FMath::SmoothStep(0.f, .27f, V);
        }
        return .52f * (1.f - FMath::SmoothStep(.38f, 1.f, FMath::Abs(2 * U - 1))) *
               (1.f - FMath::SmoothStep(.25f, 1.f, V));
    };
    auto Pos = [&](float U, float V)
    {
        return FVector2D(X + Width * U, Y + Height * V);
    };
    auto Shade = [&](float U, float V)
    {
        return FLinearColor(.012f, .023f, .033f, OpacityAt(U, V));
    };
    // 四行四列的格子只有五行五列交点。先算 25 次颜色再连成原来的 32 个三角形，省去 71 次重复计算。
    const FHudTriangles Mesh(*this);
    constexpr int32 Count = UE_ARRAY_COUNT(Steps);
    int32 Vertices[Count][Count];
    for (int32 J = 0; J < Count; ++J)
    {
        for (int32 I = 0; I < Count; ++I)
        {
            const float U = Steps[I], V = Steps[J];
            Vertices[J][I] = Mesh.Vertex(Pos(U, V), Shade(U, V));
        }
    }
    for (int32 J = 1; J < Count; ++J)
    {
        for (int32 I = 1; I < Count; ++I)
        {
            Mesh.Quad(Vertices[J - 1][I - 1], Vertices[J - 1][I], Vertices[J][I], Vertices[J][I - 1]);
        }
    }
}

void FOverlay::Box(float X, float Y, float Width, float Height, FLinearColor Color) const
{
    if (Width > 0 && Height > 0)
    {
        Hud.DrawRect(Color, X * S, Y * S, Width * S, Height * S);
    }
}

void FOverlay::Line(float X, float Y, float U, float V, FLinearColor Color, float Thickness) const
{
    const FVector2D A(X, Y), B(U, V);
    const FVector2D N = FVector2D(Y - V, U - X).GetSafeNormal() * FMath::Max(.5f / S, .5f * Thickness);
    FHudTriangles(*this).Solid(A - N, B - N, B + N, A + N, Color);
}

void FOverlay::Text(FStringView T, float X, float Y, float Size, FLinearColor Color, int32 Align,
          const TCHAR* Typeface, float MaxWidth) const
{
    // 菜单和 HUD 共享中英文字体，用同一个字形集测量与绘制，保持混排行的对齐。
    const int32 FontSize = FMath::Max(7, FMath::RoundToInt(Size * S * 0.72f));
    const FSlateFontInfo Face = BfLanguage::Font(Typeface, FontSize);
    FCanvasTextStringViewItem Item(FVector2D::ZeroVector, FStringView(T), Face, Color);
    Item.Scale = FVector2D(1.f, 1.f);
    float Shift = 0.f;
    if (Align >= 0 || MaxWidth > 0.f)
    {
        const FVector2D Run = FSlateApplication::Get().GetRenderer()->GetFontMeasureService()->Measure(T, Face);
        // 中文和英文的实际宽度不同。超出给定宽度才同比缩小，避免文字跑进旁边的格子。
        const float Fit = MaxWidth > 0.f && Run.X > MaxWidth * S ? (MaxWidth * S) / float(Run.X) : 1.f;
        Item.Scale = FVector2D(Fit);
        Y += .5f * Size * (1.f - Fit);
        if (Align >= 0)
        {
            Shift = float(Run.X) * Fit * (Align == 1 ? 1.f : .5f);
        }
    }
    Item.Position = FVector2D(FMath::RoundToFloat(X * S - Shift), FMath::RoundToFloat(Y * S));
    Item.EnableShadow(FLinearColor(.003f, .007f, .012f, .95f * Color.A), FVector2D(0.f, FMath::Max(1.f, S)));
    Item.bOutlined = false;

    Surface.DrawItem(Item);
}

void FOverlay::Diamond(float X, float Y, float R, FLinearColor C, float Alpha) const
{
    const FHudTriangles Mesh(*this);
    auto Fill = [&](float R0, FLinearColor FillColor)
    {
        const FVector2D T(X, Y - R0), Side(X + R0, Y), B(X, Y + R0), L(X - R0, Y);
        Mesh.Solid(T, Side, B, L, FillColor);
    };
    Fill(R + 1.f, Opacity(GlassDark, Alpha));
    Fill(R, Opacity(C, Alpha));
    Fill(R - 1.2f, Opacity(GlassDark, Alpha));
}

void FOverlay::GlassPanel(float X, float Y, float Width, float Height, FLinearColor AccentColor,
                EAccentEdge AccentEdge, FLinearColor Fill,
                FLinearColor Border) const
{
    const float Stroke = FMath::Max(1.f, 1.f / S);
    Box(X, Y, Width, Height, Fill);
    Box(X, Y, Width, Stroke, Border);
    Box(X, Y + Height - Stroke, Width, Stroke, Border);
    Box(X, Y + Stroke, Stroke, Height - 2 * Stroke, Border);
    Box(X + Width - Stroke, Y + Stroke, Stroke, Height - 2 * Stroke, Border);
    switch (AccentEdge)
    {
    case EAccentEdge::Left:
        Box(X, Y, 2, Height, AccentColor);
        break;
    case EAccentEdge::Top:
        Box(X, Y, Width, 2, AccentColor);
        break;
    case EAccentEdge::Right:
        Box(X + Width - 2, Y, 2, Height, AccentColor);
        break;
    case EAccentEdge::None:
        break;
    }
}

void FOverlay::FeatherStripRight(float RightX, float Y, float Width, float Height, FLinearColor AccentColor,
                       float Alpha) const
{
    // 翻越、网络等短提示靠右排列。左侧的空白从透明过渡到深色，文字下方保持深色。
    const float Start = RightX - Width;
    const float Fade = FMath::Min(40.f, Width * .18f);
    const FVector2D LT(Start, Y), RT(Start + Fade, Y), RB(Start + Fade, Y + Height), LB(Start, Y + Height);
    const FLinearColor Edge = Opacity(GlassDark, .87f * Alpha), Clear = Opacity(Edge, 0.f);
    ShadedTriangle(LT, RT, RB, Clear, Edge, Edge);
    ShadedTriangle(LT, RB, LB, Clear, Edge, Clear);
    Box(Start + Fade, Y, Width - Fade, Height, Edge);
    if (AccentColor.A > 0.f)
    {
        Box(RightX - 2, Y, 2, Height, Opacity(AccentColor, Alpha));
    }
}

void FOverlay::VectorHeadshotIcon(float CX, float CY, float R, FLinearColor Color) const
{
    constexpr int32 Segments = 20;
    FVector2D Prev(CX + .72f * R, CY);
    for (int32 I = 1; I <= Segments; ++I)
    {
        float Sin, Cos;
        FMath::SinCos(&Sin, &Cos, 2.f * PI * I / Segments);
        const FVector2D Next(CX + .72f * R * Cos, CY + .72f * R * Sin);
        Line(Prev.X, Prev.Y, Next.X, Next.Y, Color);
        Prev = Next;
    }
    for (float Sign : {-1.f, 1.f})
    {
        Line(CX + Sign * R, CY, CX + Sign * .37f * R, CY, Color);
        Line(CX, CY + Sign * R, CX, CY + Sign * .37f * R, Color);
    }
}

void FOverlay::VectorSkullIcon(float CX, float CY, float R, FLinearColor Color) const
{
    // 连起这些点得到外轮廓，再用两条短线表示眼睛。放大 HUD 时图标也会一起放大。
    const FVector2D Outline[] = {{-.5, -.92}, {.5, -.92},  {.88, -.52}, {.88, .16},  {.46, .45},
                                 {.46, .86},  {-.46, .86}, {-.46, .45}, {-.88, .16}, {-.88, -.52}};
    const FVector2D Center(CX, CY);
    for (int32 I = 0; I < UE_ARRAY_COUNT(Outline); ++I)
    {
        const FVector2D A = Center + R * Outline[I];
        const FVector2D B = Center + R * Outline[(I + 1) % UE_ARRAY_COUNT(Outline)];
        Line(A.X, A.Y, B.X, B.Y, Color);
    }
    for (float Sign : {-1.f, 1.f})
    {
        Line(CX + Sign * .49f * R, CY - .15f * R, CX + Sign * .23f * R, CY, Color, 1.5f);
    }
}

// 生命条的中间用矩形，两端用半圆。余量很小时把圆角半径缩到宽度的一半，避免两端越界。
void DrawHealthBar(const FOverlay& D,float X,float CenterY,float Width,FLinearColor Start,FLinearColor End)
{
    if (Width<=0.f) return;
    const float Radius=FMath::Min(2.5f,Width*.5f);
    const FVector2D L(X+Radius,CenterY),R(X+Width-Radius,CenterY),Down(0,Radius);
    D.ShadedTriangle(L-Down,R-Down,R+Down,Start,End,End);
    D.ShadedTriangle(L-Down,R+Down,L+Down,Start,End,Start);
    for (int32 Side=0; Side<2; ++Side)
    {
        const FVector2D Center=Side ? R : L;
        const FLinearColor Color=Side ? End : Start;
        const FVector2D Out(Side ? Radius : -Radius,0);
        const FVector2D Arc[]={-Down,(Out-Down)*.7071,Out,(Out+Down)*.7071,Down};
        for (int32 I=1; I<UE_ARRAY_COUNT(Arc); ++I)
            D.Triangle(Center,Center+Arc[I-1],Center+Arc[I],Color);
    }
}


// 沿旗点原有菱形外缘再画四条短线。绿框留空，旗点自身的归属色和字母始终可见。
void FOrderMarker::Draw(const FOverlay& D, FVector2D P, float Radius, float Alpha) const
{
    const double R = Radius + 3. + 3. * Pulse;
    const FLinearColor Green = Opacity(Squad, Alpha * (.65f + .35f * Pulse));
    for (int32 I : {-1, 1})
    {
        for (int32 J : {-1, 1})
        {
            D.Line(P.X, P.Y + I * R, P.X + J * R, P.Y, Opacity(Ink, Alpha), 3.6f);
            D.Line(P.X, P.Y + I * R, P.X + J * R, P.Y, Green, 1.8f);
        }
    }
}
} // namespace BfHud
