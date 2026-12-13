#include "BfHarborLight.h"

#include "BfBattlefield.h"
#include "Components/DirectionalLightComponent.h"
#include "Components/ExponentialHeightFogComponent.h"
#include "Components/PostProcessComponent.h"
#include "Components/SkyLightComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/TextureCube.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"

bool BfBattlefield::BuildHarborLight(FBfBattlefieldBuilder& Scene, UMaterialInstanceDynamic* WaterMI)
{
    auto* HDR=LoadObject<UTextureCube>(nullptr,TEXT("/Game/Harbor/Maps/T_industrial_sunset_02.T_industrial_sunset_02"));
    auto* DomeMat=LoadObject<UMaterialInterface>(nullptr,TEXT("/Game/Harbor/M_Sky.M_Sky"));
    auto* DomeMesh=LoadObject<UStaticMesh>(nullptr,TEXT("/Engine/MapTemplates/Sky/SM_SkySphere.SM_SkySphere"));
    if(!HDR || !DomeMat || !DomeMesh) return false;
    constexpr float PanoramaGain=.64f;
    constexpr float SkyRotation=0.80f;
    auto* SkyMI=UMaterialInstanceDynamic::Create(DomeMat,&Scene.Owner);
    // 天空和水面采用相同的全景图旋转角度和亮度，让水里的倒影和远处天际线对得上。
    for (auto* Mat : {SkyMI,WaterMI}) {
        Mat->SetScalarParameterValue(TEXT("Rotation"),SkyRotation);
        Mat->SetScalarParameterValue(TEXT("Intensity"),PanoramaGain);
    }
    // 用大球包住场景来显示天空，关闭阴影和碰撞，避免这个球挡住阳光或角色。
    auto* Dome=Component<UStaticMeshComponent>(Scene.Owner,Scene.Root,TEXT("MaasHorizon"));
    Dome->SetStaticMesh(DomeMesh); Dome->SetMaterial(0,SkyMI);
    Dome->SetRelativeScale3D(FVector(1000)); Dome->SetCastShadow(false);
    NoPhysics(*Dome); Dome->RegisterComponent();
    // 平行光模拟从同一方向照来的夕阳，光线的角度决定地面上影子的方向。
    auto* Sun=Component<UDirectionalLightComponent>(Scene.Owner,Scene.Root,TEXT("BreakInTheStorm"));
    Sun->SetIntensity(4.2f); Sun->SetLightColor({1,.765f,.535f});
    Sun->SetCastShadows(true); Sun->SetDynamicShadowDistanceMovableLight(14800);
    Sun->SetDynamicShadowCascades(4); Sun->SetLightSourceAngle(1.7f);
    Sun->SetRelativeRotation(FRotator(-24,-169,0)); Sun->RegisterComponent();
    // 天光从全景图取色，给阳光照不到的地方补上偏冷的环境光。
    auto* Sky=Component<USkyLightComponent>(Scene.Owner,Scene.Root,TEXT("HarbourSkylight"));
    Sky->SourceType=SLS_SpecifiedCubemap; Sky->SetCubemap(HDR);
    // 材质用弧度旋转采样方向，天光用角度旋转贴图本身，因此要换算单位并反向旋转。
    Sky->SetSourceCubemapAngle(360.f-FMath::RadiansToDegrees(SkyRotation));
    Sky->SetLightColor({.67f,.80f,.97f}); Sky->SetIntensity(.78f); Sky->RegisterComponent();
    // 雾从离镜头一段距离的地方开始出现，让近处保持清晰，远处逐渐朦胧。
    auto* Mist=Component<UExponentialHeightFogComponent>(Scene.Owner,Scene.Root,TEXT("CanalMist"));
    Mist->SetFogDensity(.032f); Mist->SetFogHeightFalloff(.32f);
    Mist->SetStartDistance(870); Mist->SetFogMaxOpacity(.65f);
    Mist->SetFogInscatteringColor({.29f,.34f,.415f});
    Mist->SetDirectionalInscatteringColor({.81f,.58f,.34f});
    Mist->SetDirectionalInscatteringExponent(8.f); Mist->SetDirectionalInscatteringStartDistance(1500);
    Mist->SetVolumetricFog(true); Mist->SetVolumetricFogDistance(10300.f);
    Mist->SetVolumetricFogScatteringDistribution(.39f);
    Mist->SetVolumetricFogExtinctionScale(.34f); Mist->RegisterComponent();
    // 这组后期设置覆盖整个场景，统一调整亮部光晕、屏幕边缘的暗角和明暗区域的色调。
    auto* Post=Component<UPostProcessComponent>(Scene.Owner,Scene.Root,TEXT("CanalGrade"));
    Post->bUnbound=true; Post->Priority=3.f;
    auto& Grade=Post->Settings;
    Grade.bOverride_BloomIntensity=true; Grade.BloomIntensity=.215f;
    Grade.bOverride_BloomThreshold=true; Grade.BloomThreshold=1.45f;
    Grade.bOverride_VignetteIntensity=true; Grade.VignetteIntensity=.26f;
    Grade.bOverride_AmbientOcclusionIntensity=true; Grade.AmbientOcclusionIntensity=.84f;
    Grade.bOverride_AmbientOcclusionRadius=true; Grade.AmbientOcclusionRadius=112.f;
    Grade.bOverride_ScreenSpaceReflectionIntensity=true; Grade.ScreenSpaceReflectionIntensity=87.f;
    Grade.bOverride_ScreenSpaceReflectionQuality=true; Grade.ScreenSpaceReflectionQuality=72.f;
    Grade.bOverride_ColorSaturation=true; Grade.ColorSaturation=FVector4(1.,1.,1.,.94);
    Grade.bOverride_ColorContrast=true; Grade.ColorContrast=FVector4(1.,1.,1.,1.055);
    Grade.bOverride_ColorGainShadows=true; Grade.ColorGainShadows=FVector4(.88,.975,1.09,1.);
    Grade.bOverride_ColorGainHighlights=true; Grade.ColorGainHighlights=FVector4(1.04,1.,.935,1.);
    Post->RegisterComponent();
    return true;
}
