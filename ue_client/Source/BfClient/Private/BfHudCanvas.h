#pragma once

#include "CoreMinimal.h"
#include "BfLanguage.h"
#include "Containers/StringView.h"
#include "Misc/CString.h"

class AHUD;
class UCanvas;
class ABfRenderDirectorActor;
namespace bf::shell { struct BfFrame; }

namespace BfHud
{
using bf::shell::BfFrame;

// 队员代号、装备和指令等常量表保留两种文字，绘制时才选择当前语言。
struct FHudPhrase
{
    const TCHAR* Chinese;
    const TCHAR* English;

    const TCHAR* Get() const
    {
        return BfLanguage::Text(Chinese, English);
    }
};

// 画布在这次调用里就会读完标签。把临时字符放在栈上，下一帧无需维护一批字符串对象。
struct FHudLabel
{
    TCHAR Buffer[128]{};

    template <size_t N, typename... T>
    // 格式化票数等短标签时，把结果限制在对象自带的固定长度字符数组中，供本次画布调用立即读取。
    explicit FHudLabel(const TCHAR (&Format)[N], T... Args)
    {
        FCString::Snprintf(Buffer, UE_ARRAY_COUNT(Buffer), Format, Args...);
    }

    // 把现有缓冲区作为只读字符串视图传给 Text。视图借用当前标签的内存，不能比这个标签对象活得更久。
    operator FStringView() const
    {
        return FStringView(Buffer);
    }
};

// 保留两个格式串的数组类型，让 FCString::Snprintf 仍能检查参数，且只格式化当前语言。
template <size_t Z, size_t E, typename... T>
FHudLabel HudFormat(const TCHAR (&Chinese)[Z], const TCHAR (&English)[E], T... Args)
{
    return BfLanguage::IsChinese() ? FHudLabel(Chinese, Args...) : FHudLabel(English, Args...);
}

inline const FLinearColor GlassDark(.012f, .029f, .043f, .83f);
inline const FLinearColor IceBlue(.15f, .67f, 1.f, 1.f);
inline const FLinearColor FrostBorder(.78f, .89f, .96f, .20f);
inline const FLinearColor Amber(1.f, .65f, .126f, 1.f);
inline const FLinearColor Crimson(1.f, .204f, .144f, 1.f);
inline const FLinearColor Squad(.41f, .92f, .28f, 1.f);
inline const FLinearColor Ink(.012f, .023f, .033f, .80f);
inline const FLinearColor White(.94f, .97f, 1.f, 1);
inline const FLinearColor Dim(.62f, .72f, .78f, 1);
inline const FLinearColor Grid(.48f, .64f, .72f, .30f);
// Rotterdam 自动化测试直接从屏幕截图读取这两种颜色，不能跟普通界面色一起调整。
inline const FLinearColor Blue(.10f, .61f, .95f, 1);
inline const FLinearColor Red(.97f, .17f, .14f, 1);

// 左下小地图与右下装备栏共用边距。底部按键提示也从这些尺寸计算两侧要留出的空间。
constexpr float SideMargin = 26.f;
constexpr float BottomMargin = 24.f;
constexpr float MinimapSize = 188.f;
constexpr float KitWidth = 224.f;

FLinearColor Team(uint8 Owner);
bool OnRoster(const BfFrame& F, int32 Slot);
FHudLabel SquadName(int32 Slot);
FLinearColor Opacity(FLinearColor C, float A);
FHudLabel FlagName(int32 Index);

enum class EAccentEdge
{
    None,
    Left,
    Top,
    Right
};

// 屏幕坐标原点在左上角，X 向右、Y 向下。先在统一的逻辑尺寸中排版，再乘缩放值 S，窗口变大时文字和图标一起变大。
// FOverlay 把常用画法集中在一起。W、H 表示能排下多少个逻辑单位，S 表示一个单位占多少像素。
struct FOverlay
{
    AHUD& Hud;
    UCanvas& Surface;
    float S, W, H, ViewportScale;

    // 以 1000 × 740 为布局参考，根据窗口宽高取较小的缩放比例，宽屏或窄屏都能保留整套 HUD 的可用空间。
    FOverlay(AHUD& InHUD, UCanvas& C, float Scale = 1.f);

    float ConquestBottom() const
    {
        return 99.f * ViewportScale / S;
    }

    // 逻辑坐标乘 S 后才交给画布。以白色纹理为底，再叠上指定颜色和透明度，得到纯色三角形。
    void Triangle(FVector2D A, FVector2D B, FVector2D C, FLinearColor Color) const
    {
        ShadedTriangle(A, B, C, Color, Color, Color);
    }

    // 将三个顶点的逻辑坐标乘以 HUD 缩放系数，再把各自的颜色交给 Canvas。三角形内部的颜色与透明度会在顶点间平滑过渡，因此同一函数也能画渐变阴影。
    void ShadedTriangle(FVector2D A, FVector2D B, FVector2D C, FLinearColor CA, FLinearColor CB,
                        FLinearColor CC) const;

    // 为悬浮文字绘一片渐变暗底。把矩形划为 4 × 4 格，每格两个三角形，在顶点设不同透明度，由渲染器平滑混合。
    void Wash(float X, float Y, float Width, float Height, bool Corner) const;

    // 进度条长度为零时跳过绘制，避免显示一点残余颜色。
    void Box(float X, float Y, float Width, float Height, FLinearColor Color) const;

    // 用垂直于线段的方向 N 向两侧扩展，再用两个三角形填成矩形。固定最小半宽可以让细线在小窗口里仍然可见。
    void Line(float X, float Y, float U, float V, FLinearColor Color, float Thickness = 1.f) const;

    // 先按目标像素尺寸选字重和测量文字，再据实测宽度对齐。Align 为 1 时右对齐、为 0 时居中，其余值从 X 向右画。
    void Text(FStringView T, float X, float Y, float Size, FLinearColor Color, int32 Align = -1,
              const TCHAR* Typeface = TEXT("Regular"), float MaxWidth = 0.f) const;

    // 按从大到小的顺序画三层菱形，露出的外圈与内圈形成边框。顶部旗点栏用它区分旗点与其状态颜色。
    void Diamond(float X, float Y, float R, FLinearColor C, float Alpha = 1.f) const;

    // 先叠半透明深色底，再用四条细边和一条可选的强调色区分层次。只需画矩形，
    // 不必在每帧取回场景图像做模糊。短暂播报可以把底色、边框和文字一起淡出。
    void GlassPanel(float X, float Y, float Width, float Height, FLinearColor AccentColor,
                    EAccentEdge AccentEdge = EAccentEdge::None, FLinearColor Fill = GlassDark,
                    FLinearColor Border = FrostBorder) const;

    void FeatherStripRight(float RightX, float Y, float Width, float Height, FLinearColor AccentColor,
                           float Alpha) const;

    void VectorHeadshotIcon(float CX, float CY, float R, FLinearColor Color) const;

    void VectorSkullIcon(float CX, float CY, float R, FLinearColor Color) const;
};

void DrawHealthBar(const FOverlay& D, float X, float CenterY, float Width, FLinearColor Start, FLinearColor End);

// 只带进本帧需要的指令信息。大小地图和场景共用同一个脉动相位，换地图时也不会创建额外的场景对象。
struct FOrderMarker
{
    int32 Flag;
    float Pulse;

    void Draw(const FOverlay& D, FVector2D P, float Radius, float Alpha = 1.f) const;
};
} // namespace BfHud
