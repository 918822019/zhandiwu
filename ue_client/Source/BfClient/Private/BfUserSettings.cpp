#include "BfUserSettings.h"

#include "Algo/Find.h"
#include "HAL/FileManager.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Paths.h"

// 这里给的是 UE 线性颜色。菜单预览与 HUD 都直接使用，避免重复做颜色空间转换。
const FLinearColor FBfUserSettings::CrosshairColors[] = {
    {.94f, .97f, 1.f}, {.10f, .74f, 1.f}, {.20f, 1.f, .03f}, {1.f, .50f, .02f}, {1.f, .05f, .05f}
};

namespace
{
constexpr TCHAR Section[] = TEXT("Player");

// 旧版本或手动修改过的配置可能有未知色号。统一退回白色，读取色表时不会越界。
int32 ValidColorIndex(int32 Index)
{
    return Index >= 0 && Index < UE_ARRAY_COUNT(FBfUserSettings::CrosshairColors) ? Index : 0;
}

// 配置统一写在当前 UE 工程 Saved/Config/BfUserSettings.ini 的 [Player] 段。上下文取自引擎的工程保存目录，因此不依赖启动时的工作目录。
FString SettingsPath()
{
    return FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("Config/BfUserSettings.ini"));
}

// 一条记录给出配置键、它对应的结构体成员以及有效区间。Member 是指向成员的指针，Settings.*Slider.Member 取的是当前 Settings 对象的那一个字段。
struct FFloatSetting
{
    const TCHAR* Key;
    float FBfUserSettings::* Member;
    float Min, Max;
};

constexpr FFloatSetting Sliders[] = {
    {TEXT("MouseSensitivity"), &FBfUserSettings::MouseSensitivity,
        FBfUserSettings::MinMouseSensitivity, FBfUserSettings::MaxMouseSensitivity},
    {TEXT("AdsSensitivityScale"), &FBfUserSettings::AdsSensitivityScale, 0.f, 1.f},
    {TEXT("SniperAdsSensitivityScale"), &FBfUserSettings::SniperAdsSensitivityScale, 0.f, 1.f},
    {TEXT("BaseFov"), &FBfUserSettings::BaseFov, 65.f, 115.f},
    {TEXT("MasterVolume"), &FBfUserSettings::MasterVolume, 0.f, 1.f},
    {TEXT("SfxVolume"), &FBfUserSettings::SfxVolume, 0.f, 1.f},
    {TEXT("AmbienceVolume"), &FBfUserSettings::AmbienceVolume, 0.f, 1.f},
    {TEXT("CrosshairThickness"), &FBfUserSettings::CrosshairThickness,
        FBfUserSettings::MinCrosshairThickness, FBfUserSettings::MaxCrosshairThickness},
    {TEXT("HudScale"), &FBfUserSettings::HudScale, 0.75f, 1.35f}
};

// 登录和直连只记住这三项。密码和登录令牌不进入本地设置文件。
void WriteConnection(FConfigFile& File, const FBfUserSettings& Settings)
{
    File.SetString(Section, TEXT("ServerUrl"), *Settings.ServerUrl);
    File.SetString(Section, TEXT("DirectEndpoint"), *Settings.DirectEndpoint);
    File.SetString(Section, TEXT("LastUsername"), *Settings.LastUsername);
}
}

FLinearColor FBfUserSettings::GetCrosshairColor() const
{
    return CrosshairColors[ValidColorIndex(CrosshairColorIndex)];
}

// 只重置操作和表现偏好，保留当前语言、账号及已经填好的服务器地址。
void FBfUserSettings::ResetPreferences()
{
    FBfUserSettings Defaults;
    Defaults.ServerUrl = ServerUrl;
    Defaults.DirectEndpoint = DirectEndpoint;
    Defaults.LastUsername = LastUsername;
    Defaults.bChinese = bChinese;
    *this = MoveTemp(Defaults);
}

// 先构造带默认值的对象，再用文件中的有效设置逐项覆盖。文件缺失、没有某个数值键或数值文本无效时，该数值仍保持默认值。
FBfUserSettings FBfUserSettings::Load(const FString& Path)
{
    FBfUserSettings Settings;
    FConfigFile File;
    File.Read(Path.IsEmpty() ? SettingsPath() : Path);
    for (const FFloatSetting& Slider : Sliders)
    {
        FString Value;
        if (File.GetString(Section, Slider.Key, Value) && Value.IsNumeric())
        {
            const float Number = FCString::Atof(*Value);
            // 可解析但超出范围的数字会限制在滑块端点。例如文件里 BaseFov 写成 200，读回的是 115；非有限值直接跳过。
            if (FMath::IsFinite(Number))
                Settings.*Slider.Member = FMath::Clamp(Number, Slider.Min, Slider.Max);
        }
    }
    // 文件也可能由玩家手动编辑，未知的菜单编号和帧率回到默认值。
    int32 Value = 0;
    if (File.GetInt(Section, TEXT("FrameRateLimit"), Value) && Algo::Find(FrameRates, Value))
        Settings.FrameRateLimit = Value;
    if (File.GetInt(Section, TEXT("WindowMode"), Value) && Value >= 0 && Value < 3)
        Settings.WindowMode = Value;
    if (File.GetInt(Section, TEXT("CrosshairStyle"), Value) && Value >= 0 && Value < 3)
        Settings.CrosshairStyle = Value;
    if (File.GetInt(Section, TEXT("CrosshairColorIndex"), Value))
        Settings.CrosshairColorIndex = ValidColorIndex(Value);
    File.GetBool(Section, TEXT("VSync"), Settings.bVSync);
    File.GetBool(Section, TEXT("InvertMouseY"), Settings.bInvertMouseY);
    File.GetBool(Section, TEXT("ToggleAds"), Settings.bToggleAds);
    File.GetBool(Section, TEXT("ToggleCrouch"), Settings.bToggleCrouch);
    File.GetBool(Section, TEXT("MinimapRotateWithPlayer"), Settings.bMinimapRotateWithPlayer);
    File.GetBool(Section, TEXT("ShowWorldMarkers"), Settings.bShowWorldMarkers);
    File.GetBool(Section, TEXT("ShowTelemetry"), Settings.bShowTelemetry);
    FString Language;
    if (File.GetString(Section, TEXT("Language"), Language))
        Settings.bChinese = !Language.Equals(TEXT("en"), ESearchCase::IgnoreCase);
    File.GetString(Section, TEXT("ServerUrl"), Settings.ServerUrl);
    File.GetString(Section, TEXT("DirectEndpoint"), Settings.DirectEndpoint);
    File.GetString(Section, TEXT("LastUsername"), Settings.LastUsername);
    return Settings;
}

// 传入当前设置的只读引用。先确保目录存在，再按完整的已知字段集构造一个新的配置文件；建目录失败会返回 false。
bool FBfUserSettings::Save(const FBfUserSettings& Settings, const FString& OverridePath)
{
    const FString Path = OverridePath.IsEmpty() ? SettingsPath() : OverridePath;
    if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true)) return false;
    FConfigFile File;
    for (const FFloatSetting& Slider : Sliders)
        File.SetFloat(Section, Slider.Key, FMath::Clamp(Settings.*Slider.Member, Slider.Min, Slider.Max));
    // 以十进制字符串写入，读取时由配置文件的 GetInt 还原整数。
    File.SetString(Section, TEXT("FrameRateLimit"), *FString::FromInt(Settings.FrameRateLimit));
    File.SetString(Section, TEXT("WindowMode"), *FString::FromInt(Settings.WindowMode));
    File.SetString(Section, TEXT("CrosshairStyle"), *FString::FromInt(Settings.CrosshairStyle));
    File.SetString(Section, TEXT("CrosshairColorIndex"), *FString::FromInt(ValidColorIndex(Settings.CrosshairColorIndex)));
    File.SetBool(Section, TEXT("VSync"), Settings.bVSync);
    File.SetBool(Section, TEXT("InvertMouseY"), Settings.bInvertMouseY);
    File.SetBool(Section, TEXT("ToggleAds"), Settings.bToggleAds);
    File.SetBool(Section, TEXT("ToggleCrouch"), Settings.bToggleCrouch);
    File.SetBool(Section, TEXT("MinimapRotateWithPlayer"), Settings.bMinimapRotateWithPlayer);
    File.SetBool(Section, TEXT("ShowWorldMarkers"), Settings.bShowWorldMarkers);
    File.SetBool(Section, TEXT("ShowTelemetry"), Settings.bShowTelemetry);
    File.SetString(Section, TEXT("Language"), Settings.bChinese ? TEXT("zh-Hans") : TEXT("en"));
    WriteConnection(File, Settings);
    // 把配置真正写到磁盘，并把写入结果返回给调用方。本函数不建立联机连接，也没有在这里调用任何渲染或音量接口。
    return File.Write(Path, false);
}

// 自动保存联机信息时从磁盘读取其他设置，以免顺带保存还在预览的滑块值。
bool FBfUserSettings::SaveConnection(const FBfUserSettings& Settings, const FString& OverridePath)
{
    const FString Path = OverridePath.IsEmpty() ? SettingsPath() : OverridePath;
    if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true)) return false;
    FConfigFile File;
    File.Read(Path);
    WriteConnection(File, Settings);
    return File.Write(Path, false);
}

// 语言切换立即生效，也只修改这一项。
bool FBfUserSettings::SaveLanguage(bool bChinese)
{
    const FString Path = SettingsPath();
    if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true)) return false;
    FConfigFile File;
    File.Read(Path);
    File.SetString(Section, TEXT("Language"), bChinese ? TEXT("zh-Hans") : TEXT("en"));
    return File.Write(Path, false);
}
