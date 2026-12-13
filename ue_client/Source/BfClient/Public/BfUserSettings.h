#pragma once

#include "CoreMinimal.h"

// 本机玩家偏好的普通 C++ 值类型。各成员的初始值也是首次启动时的默认配置；读写配置由下方的显式函数完成。
struct BFCLIENT_API FBfUserSettings
{
    // 基础转向灵敏度与瞄准倍率分开保存。ADS 表示进入瞄准视角，普通装备和狙击装备各有一项倍率。
    // UE DefaultInput.ini 已对 MouseX/MouseY 乘 0.07，0.55 对应约 0.0385°/count（800 DPI 约 30cm/360°）。
    static constexpr float MinMouseSensitivity = 0.05f;
    static constexpr float MaxMouseSensitivity = 2.00f;
    float MouseSensitivity = 0.55f;
    float AdsSensitivityScale = 0.75f;
    float SniperAdsSensitivityScale = 0.45f;
    // 关闭切换开关时，需要一直按住对应按键。松开按键就恢复站立或普通视角。
    bool bInvertMouseY = false;
    bool bToggleAds = false;
    bool bToggleCrouch = false;
    // FOV 是相机视野角度，单位为度。总音量和音效音量使用 0 到 1 的比例，HUD 缩放值 1 代表基准大小。
    float BaseFov = 90.0f;
    float MasterVolume = 1.0f;
    float SfxVolume = 1.0f;
    float AmbienceVolume = 0.85f;
    // 帧率直接存每秒帧数，0 表示不限。窗口模式与准星选项存从 0 开始的菜单序号。
    static constexpr int32 FrameRates[] = {0, 60, 120, 144, 240};
    int32 FrameRateLimit = 0;
    int32 WindowMode = 0;     // 无边框、窗口、全屏
    int32 CrosshairStyle = 0; // 经典、紧凑、十字点
    // 设置页和战斗画面共用这张色表。旧配置缺少新键时保留原来的白色和线宽。
    static const FLinearColor CrosshairColors[5];
    int32 CrosshairColorIndex = 0; // 白、冰蓝、荧光绿、琥珀、红
    FLinearColor GetCrosshairColor() const;
    // 粗细是倍率，1.0 表示原宽。给滑块和文件读写共用同一组上下限。
    static constexpr float MinCrosshairThickness = .5f;
    static constexpr float MaxCrosshairThickness = 2.5f;
    float CrosshairThickness = 1.f;
    bool bVSync = false;
    float HudScale = 1.0f;
    bool bMinimapRotateWithPlayer = false;
    bool bShowWorldMarkers = true;
    bool bShowTelemetry = false;
    bool bChinese = true;
    // ServerUrl 保存大厅 HTTP 地址，DirectEndpoint 保存直连对局的主机与端口。LastUsername 仅保存用户名。
    FString ServerUrl = TEXT("http://127.0.0.1:18080");
    FString DirectEndpoint = TEXT("127.0.0.1:27015");
    FString LastUsername = TEXT("player1");

    // Load 返回读出的副本，Save 将传入的值写回本地文件。要让调整影响当前画面或声音，调用方还需把这些值应用到相机、HUD 或音频对象。
    // 自动化测试传独立文件路径，日常游戏省略路径，使用玩家自己的设置文件。
    static FBfUserSettings Load(const FString& Path = FString());
    static bool Save(const FBfUserSettings& Settings, const FString& Path = FString());
    static bool SaveConnection(const FBfUserSettings& Settings, const FString& Path = FString());
    static bool SaveLanguage(bool bChinese);
    void ResetPreferences();
};
