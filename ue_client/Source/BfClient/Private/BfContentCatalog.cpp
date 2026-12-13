#include "BfContentCatalog.h"

#include "BfLanguage.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "sim_ffi_c_abi.h"

// 只在真正显示文字时选择语言。打开菜单切换中英文后，已有的卡片也能立即更新。
const TCHAR* FBfWeaponEntry::Name() const { return BfLanguage::Text(*NameZh, *NameEn); }
const TCHAR* FBfWeaponEntry::ShortName() const { return BfLanguage::Text(*ShortZh, *ShortEn); }
const TCHAR* FBfMapEntry::Name() const { return BfLanguage::Text(*NameZh, *NameEn); }
const TCHAR* FBfMapEntry::Description() const { return BfLanguage::Text(*DescriptionZh, *DescriptionEn); }
const TCHAR* FBfModeEntry::Name() const { return BfLanguage::Text(*NameZh, *NameEn); }
const TCHAR* FBfFactionEntry::Name() const { return BfLanguage::Text(*NameZh, *NameEn); }

const TCHAR* FBfFactionEntry::Callsign(int32 SquadIndex) const
{
    // 小队比呼号多时从头循环。旧表没有呼号时交给界面显示小队编号。
    const auto& Names = BfLanguage::IsChinese() ? CallsignsZh : CallsignsEn;
    return SquadIndex >= 0 && !Names.IsEmpty() ? *Names[SquadIndex % Names.Num()] : TEXT("");
}

FString BfContentCatalog::ResolveCookedFile(const FString& RelativePath)
{
    if (RelativePath.IsEmpty() || !FPaths::IsRelative(RelativePath) || RelativePath.Contains(TEXT("..")))
        return {};

    // 优先找随游戏复制的文件。开发时某个文件还没复制，也可以直接读工程旁边的烘焙目录。
    for (const TCHAR* Folder : {TEXT("Binaries/Win64/cooked_sim_data"), TEXT("../cooked_sim_data")})
    {
        FString Path = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectDir(), Folder, RelativePath));
        if (FPaths::FileExists(Path)) return Path;
    }
    return {};
}

namespace
{
using FJsonRows = TArray<TSharedPtr<FJsonValue>>;

// 所有目录都先核对版本，再逐行读取。文件缺失、内容截断或字段不全时，调用者换回整张备用表。
template <typename ReadRow>
bool ReadTable(const TCHAR* File, const TCHAR* Format, const TCHAR* Key, ReadRow Read,
               const TCHAR* DefaultKey = nullptr, FString* DefaultId = nullptr)
{
    const FString Path = BfContentCatalog::ResolveCookedFile(File);
    FString Source, Version;
    TSharedPtr<FJsonObject> Json;
    const FJsonRows* Rows = nullptr;
    if (Path.IsEmpty() || !FFileHelper::LoadFileToString(Source, *Path) ||
        !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Source), Json) || !Json ||
        !Json->TryGetStringField(TEXT("format"), Version) || Version != Format ||
        !Json->TryGetArrayField(Key, Rows) || Rows->IsEmpty())
        return false;
    if (DefaultId && !Json->TryGetStringField(DefaultKey, *DefaultId)) return false;

    for (const auto& Row : *Rows)
    {
        const TSharedPtr<FJsonObject>* Object = nullptr;
        if (!Row || !Row->TryGetObject(Object) || !Object || !*Object || !Read(**Object)) return false;
    }
    return true;
}

bool ReadRgb(const FJsonObject& Row, const TCHAR* Key, FColor& Out)
{
    const FJsonRows* Rgb = nullptr;
    if (!Row.TryGetArrayField(Key, Rgb) || Rgb->Num() != 3) return false;
    Out.A = 255;
    return (*Rgb)[0]->TryGetNumber(Out.R) && (*Rgb)[1]->TryGetNumber(Out.G) && (*Rgb)[2]->TryGetNumber(Out.B);
}

// 四个编号的含义由平台和客户端共同约定。先在副本里核对编号、掩码和名称，
// 少一项、重复或错位就整表保留内置值，避免把界面的选择保存成另一种道具或技能。
void ReadOptions(bool bPerks, TArray<FBfLoadoutOption>& Defaults)
{
    auto Options = Defaults;
    int32 Seen = 0;
    const bool bValid = ReadTable(bPerks ? TEXT("perks_catalog.json") : TEXT("gadgets_catalog.json"),
        bPerks ? TEXT("PERKS_CATALOG v1") : TEXT("GADGETS_CATALOG v1"),
        bPerks ? TEXT("perks") : TEXT("gadgets"), [&](const FJsonObject& Row) {
            int32 Index = 0, Mask = 0;
            if (!Row.TryGetNumberField(bPerks ? TEXT("bit") : TEXT("id"), Index)
                || !Options.IsValidIndex(Index) || (Seen & (1 << Index)) != 0)
                return false;
            FBfLoadoutOption& Item = Options[Index];
            if (bPerks && Row.HasField(TEXT("mask"))
                && (!Row.TryGetNumberField(TEXT("mask"), Mask) || Mask != Item.Value))
                return false;
            Seen |= 1 << Index;
            FString Slug;
            Row.TryGetStringField(TEXT("summary_zh"), Item.SummaryZh);
            Row.TryGetStringField(TEXT("summary_en"), Item.SummaryEn);
            return Row.TryGetStringField(TEXT("slug"), Slug) && Slug == Item.Slug
                && Row.TryGetStringField(TEXT("name_zh"), Item.NameZh) && !Item.NameZh.IsEmpty()
                && Row.TryGetStringField(TEXT("name_en"), Item.NameEn) && !Item.NameEn.IsEmpty();
        });
    if (bValid && Seen == (1 << Options.Num()) - 1)
        Defaults = MoveTemp(Options);
}

struct FCatalog
{
    TArray<FBfWeaponEntry> Weapons;
    TArray<FBfMapEntry> Maps;
    TArray<FBfModeEntry> Modes;
    TArray<FBfLoadoutOption> Gadgets = {
        {0, TEXT("medkit"), TEXT("医疗包"), TEXT("Medkit"), {}, {}},
        {1, TEXT("ammo_crate"), TEXT("弹药箱"), TEXT("Ammo Crate"), {}, {}},
        {2, TEXT("frag_grenade"), TEXT("破片手雷"), TEXT("Frag Grenade"), {}, {}},
        {3, TEXT("smoke_grenade"), TEXT("烟雾弹"), TEXT("Smoke Grenade"), {}, {}}
    };
    TArray<FBfLoadoutOption> Perks = {
        {1, TEXT("fast_reload"), TEXT("快速换弹"), TEXT("Fast Reload"), {}, {}},
        {2, TEXT("flak_armor"), TEXT("防爆护甲"), TEXT("Flak Armor"), {}, {}},
        {4, TEXT("quick_regen"), TEXT("快速恢复"), TEXT("Quick Regen"), {}, {}},
        {8, TEXT("sprint_boost"), TEXT("疾行突击"), TEXT("Sprint Boost"), {}, {}}
    };
    FBfFactionEntry Factions[2];
    int32 DefaultMap = 0, DefaultMode = 0;

    FCatalog()
    {
        ReadOptions(false, Gadgets);
        ReadOptions(true, Perks);
        if (!ReadTable(TEXT("weapons_catalog.json"), TEXT("SWEP_CATALOG v1"), TEXT("weapons"),
            [this](const FJsonObject& Row) { return ReadWeapon(Row); }))
        {
            // 旧版只有四项。顺序和原核心的编号相同，缺少清单也能正常选取。
            Weapons = {
                {0, TEXT("assault_rifle"), TEXT("assault_rifle"), TEXT("rifle_standard"),
                 TEXT("突击步枪"), TEXT("Assault Rifle"), TEXT("步枪"), TEXT("AR"),
                 TEXT("每分钟 600 发 / 伤害 34"), TEXT("600 RPM / 34 DMG"), 30, 120, 650.f},
                {1, TEXT("bolt_sniper"), TEXT("bolt_sniper"), TEXT("sniper_bolt"),
                 TEXT("拉栓狙击枪"), TEXT("Bolt-Action Sniper Rifle"), TEXT("狙击"), TEXT("SNIPER"),
                 TEXT("每分钟 50 发 / 伤害 80"), TEXT("50 RPM / 80 DMG"), 5, 150, 880.f},
                {2, TEXT("submachine_gun"), TEXT("submachine_gun"), TEXT("smg_standard"),
                 TEXT("冲锋枪"), TEXT("Submachine Gun"), TEXT("冲锋枪"), TEXT("SMG"),
                 TEXT("每分钟 800 发 / 伤害 25"), TEXT("800 RPM / 25 DMG"), 32, 105, 420.f},
                {3, TEXT("rocket_launcher"), TEXT("rocket_launcher"), TEXT("launcher_rocket"),
                 TEXT("火箭筒"), TEXT("Rocket Launcher"), TEXT("火箭筒"), TEXT("ROCKET"),
                 TEXT("每分钟 80 发 / 伤害 60"), TEXT("80 RPM / 60 DMG"), 4, 180, 85.f}
            };
        }

        FString MapId;
        const bool bMaps = ReadTable(TEXT("maps_manifest.json"), TEXT("MAPS_MANIFEST v1"), TEXT("maps"),
            [this](const FJsonObject& Row) { return ReadMap(Row); }, TEXT("default_map_id"), &MapId);
        DefaultMap = Maps.IndexOfByPredicate([&](const auto& Map) { return Map.MapId == MapId; });
        if (!bMaps || DefaultMap == INDEX_NONE)
        {
            // 兼容只有旧地图的安装目录。没有 v2 清单时不猜测新版地图的校验值。
            Maps = {{TEXT("rotterdam_greybox"), TEXT("rotterdam_harbor"), TEXT("conquest_standard"),
                     TEXT("鹿特丹港区"), TEXT("Rotterdam Harbor"), TEXT("占领运河两岸的据点。"),
                     TEXT("Capture the objectives along the canal."), TEXT(""), TEXT("rotterdam_greybox.simmap"),
                     TEXT(""), TEXT("1220a8a3b0313eac")}};
            DefaultMap = 0;
        }

        FString ModeId;
        const bool bModes = ReadTable(TEXT("modes_catalog.json"), TEXT("MODES_CATALOG v1"), TEXT("modes"),
            [this](const FJsonObject& Row) { return ReadMode(Row); }, TEXT("default_mode_id"), &ModeId);
        DefaultMode = Modes.IndexOfByPredicate([&](const auto& Mode) { return Mode.Id == ModeId; });
        if (!bModes || DefaultMode == INDEX_NONE)
        {
            Modes = {{TEXT("conquest_standard"), TEXT("标准征服"), TEXT("Standard Conquest")}};
            DefaultMode = 0;
        }
        if (!ReadTable(TEXT("factions_catalog.json"), TEXT("FACTIONS_CATALOG v1"), TEXT("factions"),
            [this](const FJsonObject& Row) { return ReadFaction(Row); }) ||
            Factions[0].Slug.IsEmpty() || Factions[1].Slug.IsEmpty())
        {
            Factions[0] = {0, 0, TEXT("blue"), TEXT("蓝方"), TEXT("Blue Team"),
                           FColor(44,76,110), FColor(62,160,240), FColor(96,224,255),
                           {TEXT("灯塔")}, {TEXT("Beacon")}};
            Factions[1] = {1, 0, TEXT("red"), TEXT("红方"), TEXT("Red Team"),
                           FColor(116,54,50), FColor(236,82,64), FColor(255,147,80),
                           {TEXT("晨曦")}, {TEXT("Dawn")}};
        }
    }

    bool ReadWeapon(const FJsonObject& Row)
    {
        // 编号必须从零连续排列。这样按键和核心给出的编号可以直接用作数组下标。
        const int32 Index = Weapons.Num();
        FBfWeaponEntry& W = Weapons.AddDefaulted_GetRef();
        return Index < SIM_MAX_WEAPONS && Row.TryGetNumberField(TEXT("id"), W.Id) && W.Id == Index
            && Row.TryGetStringField(TEXT("slug"), W.Slug)
            && Row.TryGetStringField(TEXT("visual_archetype"), W.VisualArchetype)
            && Row.TryGetStringField(TEXT("audio_profile"), W.AudioProfile)
            && Row.TryGetStringField(TEXT("name_zh"), W.NameZh) && !W.NameZh.IsEmpty()
            && Row.TryGetStringField(TEXT("name_en"), W.NameEn) && !W.NameEn.IsEmpty()
            && Row.TryGetStringField(TEXT("short_zh"), W.ShortZh)
            && Row.TryGetStringField(TEXT("short_en"), W.ShortEn)
            && Row.TryGetStringField(TEXT("summary_zh"), W.SummaryZh)
            && Row.TryGetStringField(TEXT("summary_en"), W.SummaryEn)
            && Row.TryGetNumberField(TEXT("ammo"), W.Ammo) && W.Ammo > 0 && W.Ammo <= 250
            && Row.TryGetNumberField(TEXT("reload_ticks"), W.ReloadTicks) && W.ReloadTicks > 0
            && Row.TryGetNumberField(TEXT("muzzle_speed_mps"), W.MuzzleSpeedMps) && W.MuzzleSpeedMps > 0.f;
    }

    bool ReadMap(const FJsonObject& Row)
    {
        FBfMapEntry& M = Maps.AddDefaulted_GetRef();
        return Row.TryGetStringField(TEXT("map_id"), M.MapId) && !M.MapId.IsEmpty()
            && Row.TryGetStringField(TEXT("theme_id"), M.ThemeId)
            && Row.TryGetStringField(TEXT("default_mode"), M.DefaultMode)
            && Row.TryGetStringField(TEXT("name_zh"), M.NameZh) && !M.NameZh.IsEmpty()
            && Row.TryGetStringField(TEXT("name_en"), M.NameEn) && !M.NameEn.IsEmpty()
            && Row.TryGetStringField(TEXT("description_zh"), M.DescriptionZh)
            && Row.TryGetStringField(TEXT("description_en"), M.DescriptionEn)
            && Row.TryGetStringField(TEXT("smap_v2_path"), M.SmapV2Path) && !M.SmapV2Path.IsEmpty()
            && Row.TryGetStringField(TEXT("legacy_v1_path"), M.LegacyV1Path)
            && Row.TryGetStringField(TEXT("crc64_v2"), M.Crc64V2) && M.Crc64V2.Len() == 16
            && Row.TryGetStringField(TEXT("crc64_v1"), M.Crc64V1);
    }

    bool ReadMode(const FJsonObject& Row)
    {
        FBfModeEntry& M = Modes.AddDefaulted_GetRef();
        return Row.TryGetStringField(TEXT("id"), M.Id)
            && Row.TryGetStringField(TEXT("name_zh"), M.NameZh)
            && Row.TryGetStringField(TEXT("name_en"), M.NameEn)
            && Row.TryGetNumberField(TEXT("starting_tickets"), M.StartingTickets) && M.StartingTickets > 0
            && Row.TryGetNumberField(TEXT("capture_radius_m"), M.CaptureRadiusM)
            && Row.TryGetNumberField(TEXT("bleed_interval_ticks"), M.BleedIntervalTicks)
            && Row.TryGetNumberField(TEXT("respawn_ticks"), M.RespawnTicks) && M.RespawnTicks > 0
            && Row.TryGetNumberField(TEXT("redeploy_ticks"), M.RedeployTicks) && M.RedeployTicks > 0
            && Row.TryGetNumberField(TEXT("squad_size"), M.SquadSize) && M.SquadSize > 0
            && Row.TryGetBoolField(TEXT("friendly_fire"), M.bFriendlyFire);
    }

    bool ReadFaction(const FJsonObject& Row)
    {
        // 按队号入表，不依赖文件里先写哪一队。
        int32 Team = 0;
        if (!Row.TryGetNumberField(TEXT("team_id"), Team) || Team < 0 || Team > 1) return false;
        FBfFactionEntry& F = Factions[Team];
        F.TeamId = Team;
        return F.Slug.IsEmpty() && Row.TryGetStringField(TEXT("slug"), F.Slug)
            && Row.TryGetStringField(TEXT("name_zh"), F.NameZh)
            && Row.TryGetStringField(TEXT("name_en"), F.NameEn)
            && ReadRgb(Row, TEXT("uniform_rgb"), F.Uniform)
            && ReadRgb(Row, TEXT("accent_rgb"), F.Accent)
            && ReadRgb(Row, TEXT("signal_rgb"), F.Signal)
            && Row.TryGetStringArrayField(TEXT("squad_callsigns_zh"), F.CallsignsZh)
            && Row.TryGetStringArrayField(TEXT("squad_callsigns_en"), F.CallsignsEn)
            && Row.TryGetNumberField(TEXT("default_weapon_id"), F.DefaultWeaponId);
    }
};

const FCatalog& Catalog()
{
    static const FCatalog Data;
    return Data;
}
}

namespace BfContentCatalog
{
const TArray<FBfWeaponEntry>& GetWeapons() { return Catalog().Weapons; }
int32 GetWeaponCount() { return GetWeapons().Num(); }
const FBfWeaponEntry* FindWeapon(int32 Id)
{
    return GetWeapons().IsValidIndex(Id) ? &GetWeapons()[Id] : nullptr;
}

const TArray<FBfMapEntry>& GetMaps() { return Catalog().Maps; }
const FString& GetDefaultMapId() { return GetMaps()[Catalog().DefaultMap].MapId; }
const FBfMapEntry* FindMap(const FString& MapId)
{
    return GetMaps().FindByPredicate([&](const FBfMapEntry& M) { return M.MapId == MapId; });
}

const FBfMapEntry* FindMapByCrc(const FString& CrcHex)
{
    // 没有旧版文件的地图用空串占位，空票据绝不能误匹配到它。
    if (CrcHex.Len() != 16) return nullptr;
    return GetMaps().FindByPredicate([&](const FBfMapEntry& M) {
        return M.Crc64V2.Equals(CrcHex, ESearchCase::IgnoreCase) || M.Crc64V1.Equals(CrcHex, ESearchCase::IgnoreCase);
    });
}

const FBfMapEntry& MapOrDefault(const FString& MapId)
{
    const FBfMapEntry* Entry = FindMap(MapId);
    return Entry ? *Entry : GetMaps()[Catalog().DefaultMap];
}

const TArray<FBfLoadoutOption>& GetGadgets() { return Catalog().Gadgets; }
const TArray<FBfLoadoutOption>& GetPerks() { return Catalog().Perks; }
const TArray<FBfModeEntry>& GetModes() { return Catalog().Modes; }

const FBfModeEntry& GetMode(const FString& ModeId)
{
    const auto& Modes = Catalog().Modes;
    const auto* Entry = Modes.FindByPredicate([&](const FBfModeEntry& M) { return M.Id == ModeId; });
    return Entry ? *Entry : Modes[Catalog().DefaultMode];
}

const FBfFactionEntry& GetFaction(int32 TeamId)
{
    return Catalog().Factions[TeamId == 1 ? 1 : 0];
}
}
