#pragma once

#include "BfUserSettings.h"

// 战斗画布和设置页使用不同的绘图工具，这里只计算两者共用的尺寸和颜色。
// 所有长度均为逻辑像素，最后绘制时再根据各自的画面大小缩放。
struct FBfCrosshair
{
    float Gap;     // 中心到短线起点
    float Arm;     // 每条短线的长度
    float Width;   // 不含深色轮廓的线宽
    float DotSize; // 中心点的边长，0 表示不绘制
    FLinearColor Color;

    // 菜单省略后三个参数，预览静止、未开镜的准星。游戏里移动和开火会推开四条短线。
    explicit FBfCrosshair(const FBfUserSettings* Settings, bool bAds = false, float Move = 0.f, float Bloom = 0.f)
    {
        const int32 Style = Settings ? Settings->CrosshairStyle : 0;
        const float Scale = Settings ? Settings->CrosshairThickness : 1.f;
        const float BaseGap = bAds ? 1.8f : 4.5f + 8.f * Move;
        Gap = (Style == 1 ? .65f : 1.f) * BaseGap + (bAds ? 4.f : 10.f) * Bloom;
        Arm = (bAds ? 2.6f : 6.8f) * (Style == 0 ? 1.f : .6f);
        Width = 1.9f * Scale;
        DotSize = Style == 2 ? 3.f * Scale : 0.f;
        Color = Settings ? Settings->GetCrosshairColor() : FBfUserSettings::CrosshairColors[0];
    }
};
