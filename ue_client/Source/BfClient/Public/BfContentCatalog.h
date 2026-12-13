#pragma once

#include "CoreMinimal.h"

// 目录只保存界面和表现层用到的数据。真正扣除的弹药和换弹时间由核心决定。
struct BFCLIENT_API FBfWeaponEntry
{
    int32 Id = 0;
    FString Slug, VisualArchetype, AudioProfile;
    FString NameZh, NameEn, ShortZh, ShortEn, SummaryZh, SummaryEn;
    int32 Ammo = 0, ReloadTicks = 0;
    float MuzzleSpeedMps = 0.f;

    const TCHAR* Name() const;
    const TCHAR* ShortName() const;
};

struct BFCLIENT_API FBfMapEntry
{
    FString MapId, ThemeId, DefaultMode;
    FString NameZh, NameEn, DescriptionZh, DescriptionEn;
    // 同一地图可以有两个文件版本。校验值保留为字符串，避免大整数丢失精度。
    FString SmapV2Path, LegacyV1Path, Crc64V2, Crc64V1;

    const TCHAR* Name() const;
    const TCHAR* Description() const;
};

struct BFCLIENT_API FBfModeEntry
{
    FString Id, NameZh, NameEn;
    int32 StartingTickets = 200, BleedIntervalTicks = 60, RespawnTicks = 180, RedeployTicks = 60;
    int32 SquadSize = 4;
    float CaptureRadiusM = 6.f;
    bool bFriendlyFire = false;

    const TCHAR* Name() const;
};

struct BFCLIENT_API FBfFactionEntry
{
    int32 TeamId = 0, DefaultWeaponId = 0;
    FString Slug, NameZh, NameEn;
    FColor Uniform, Accent, Signal;
    TArray<FString> CallsignsZh, CallsignsEn;

    const TCHAR* Name() const;
    const TCHAR* Callsign(int32 SquadIndex) const;
};

// 道具只能选一件，Value 是它的编号。技能可以叠加，Value 是已经左移好的掩码。
struct BFCLIENT_API FBfLoadoutOption
{
    int32 Value;
    FString Slug, NameZh, NameEn, SummaryZh, SummaryEn;
};

// 数据只在第一次使用时读盘。返回的引用和指针在后续切图、切换语言时仍有效。
namespace BfContentCatalog
{
    BFCLIENT_API const TArray<FBfWeaponEntry>& GetWeapons();
    BFCLIENT_API const FBfWeaponEntry* FindWeapon(int32 Id);
    BFCLIENT_API int32 GetWeaponCount();
    BFCLIENT_API const TArray<FBfMapEntry>& GetMaps();
    BFCLIENT_API const FBfMapEntry* FindMap(const FString& MapId);
    BFCLIENT_API const FBfMapEntry* FindMapByCrc(const FString& CrcHex);
    BFCLIENT_API const FString& GetDefaultMapId();
    BFCLIENT_API const FBfMapEntry& MapOrDefault(const FString& MapId);
    BFCLIENT_API const TArray<FBfModeEntry>& GetModes();
    BFCLIENT_API const FBfModeEntry& GetMode(const FString& ModeId);
    BFCLIENT_API const TArray<FBfLoadoutOption>& GetGadgets();
    BFCLIENT_API const TArray<FBfLoadoutOption>& GetPerks();
    BFCLIENT_API const FBfFactionEntry& GetFaction(int32 TeamId);
    // 找不到时返回空串。只接受 cooked_sim_data 文件夹里的相对路径。
    BFCLIENT_API FString ResolveCookedFile(const FString& RelativePath);
}
