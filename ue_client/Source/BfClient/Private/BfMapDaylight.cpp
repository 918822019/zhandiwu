// ============================================================================
// 文件导读：训练场主题地图（港口靶场 / 船坞货场 / 战壕前哨）的晴朗白天光照搭建
// ----------------------------------------------------------------------------
// 小白理解：依次创建大气天空、海岸太阳平行光、晴天天光环境贴图、远景雾效和后处理调色，
//   保证训练场及灰盒地图的靶纸、地面标线与暗部掩体都清晰可辨。
// ============================================================================
#include "BfMapDaylight.h"

#include "BfBattlefield.h"
#include "Components/DirectionalLightComponent.h"
#include "Components/ExponentialHeightFogComponent.h"
#include "Components/PostProcessComponent.h"
#include "Components/SkyAtmosphereComponent.h"
#include "Components/SkyLightComponent.h"
#include "Engine/TextureCube.h"

void BfBattlefield::BuildDaylight(FBfBattlefieldBuilder& Scene, bool bTraining)
{
    // 1. 大气天空组件：训练场模式下微调瑞利/米氏散射，让天顶偏蓝、地平线柔和过渡。
    auto* Atmosphere = Component<USkyAtmosphereComponent>(Scene.Owner, Scene.Root, TEXT("DaySky"));
    if (bTraining) {
        // 瑞利散射让天顶偏蓝，低空的气溶胶把地平线柔化成浅灰蓝，避免分层天空贴片感。
        Atmosphere->SetRayleighScatteringScale(.038f);
        Atmosphere->SetMieScatteringScale(.0033f);
        Atmosphere->SetMieAnisotropy(.79f);
        Atmosphere->SetSkyAndAerialPerspectiveLuminanceFactor({.89f, .97f, 1.05f});
    }
    Atmosphere->RegisterComponent();

    // 2. 平行光（太阳）：开启 4 级级联动态阴影，覆盖 135 米内全部掩体与建筑投影。
    auto* Sun = Component<UDirectionalLightComponent>(Scene.Owner, Scene.Root, TEXT("CoastalSun"));
    Sun->SetAtmosphereSunLight(true);
    Sun->SetRelativeRotation(FRotator(-42., -122., 0.));
    Sun->SetLightColor({1.f, .94f, .82f});
    Sun->SetIntensity(5.8f);
    Sun->SetLightSourceAngle(1.3f);
    Sun->SetDynamicShadowDistanceMovableLight(13500.f);
    Sun->SetDynamicShadowCascades(4);
    Sun->RegisterComponent();

    // 3. 天光补光：优先用晴天 HDR 立方体贴图照亮阴影背光面。
    auto* Sky = Component<USkyLightComponent>(Scene.Owner, Scene.Root, TEXT("DaySkylight"));
    if (auto* Clouds = LoadObject<UTextureCube>(nullptr,
        TEXT("/Game/Harbor/Maps/T_kloofendal_48d_partly_cloudy_puresky.T_kloofendal_48d_partly_cloudy_puresky"))) {
        Sky->SourceType = SLS_SpecifiedCubemap;
        Sky->SetCubemap(Clouds);
    }
    Sky->SetLightColor({.74f, .87f, 1.f});
    Sky->SetIntensity(.7f);
    Sky->RegisterComponent();

    // 4. 远景高度雾：从 26 米外才开始柔化地平线，保留近处水泥地面和标线的清晰对比。
    auto* Mist = Component<UExponentialHeightFogComponent>(Scene.Owner, Scene.Root, TEXT("CoastalHaze"));
    Mist->SetStartDistance(2600.f);
    Mist->SetFogDensity(.018f);
    Mist->SetFogInscatteringColor({.52f, .73f, .89f});
    Mist->RegisterComponent();

    if (!bTraining) return;
    // 5. 训练场后处理调色：阴影略偏冷、高光保留日光暖色，限制泛光阈值以免白靶纸过曝。
    auto* Post = Component<UPostProcessComponent>(Scene.Owner, Scene.Root, TEXT("RangeDaylightGrade"));
    Post->bUnbound = true;
    Post->Priority = 3.f;
    auto& Grade = Post->Settings;
    Grade.bOverride_ColorGainShadows = true;
    Grade.ColorGainShadows = FVector4(.91, .987, 1.085, 1.);
    Grade.bOverride_ColorGainHighlights = true;
    Grade.ColorGainHighlights = FVector4(1.026, 1.005, .97, 1.);
    Grade.bOverride_ColorSaturation = true;
    Grade.ColorSaturation = FVector4(1., 1., 1., .952);
    Grade.bOverride_ColorContrast = true;
    Grade.ColorContrast = FVector4(1., 1., 1., 1.05);
    Grade.bOverride_BloomThreshold = true;
    Grade.BloomThreshold = 1.65f;
    Grade.bOverride_BloomIntensity = true;
    Grade.BloomIntensity = .205f;
    Grade.bOverride_VignetteIntensity = true;
    Grade.VignetteIntensity = .14f;
    Grade.bOverride_AmbientOcclusionIntensity = true;
    Grade.AmbientOcclusionIntensity = .8f;
    Grade.bOverride_AmbientOcclusionRadius = true;
    Grade.AmbientOcclusionRadius = 86.f;
    Post->RegisterComponent();
}
