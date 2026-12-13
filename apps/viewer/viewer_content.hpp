#pragma once

// 大厅与本机界面共用一份目录。中文、英文来自 JSON，真正能选哪些装备由核心读到的二进制包决定。
#include "room_control.hpp"
#include "sim_ffi.h"
#include <raylib.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace viewer_ui {

// 按键 1 对应编号 0。单独换装时编号分成低两位和高三位，确认部署时高三位要留给出生点。
// 放不下的编号必须分开传，否则第 5 件装备会被当成第 1 件。
inline constexpr std::uint16_t WeaponButtons(unsigned id, bool deploying = false) {
    if (id >= 32 || (deploying && id >= 4)) return 0;
    return SIM_BTN_SELECT_WEAPON | ((id & 3u) << 9) | (((id >> 2) & 7u) << SIM_BTN_WEAPON_HIGH_SHIFT);
}

struct ViewerWeapon {
    std::string slug, category, name_en, name_zh, short_en, short_zh, summary_en, summary_zh;
    std::string audio_profile{}, visual_archetype{};
    SimWeaponInfo info{};

    const char* Name(bool zh) const { return (zh ? name_zh : name_en).c_str(); }
    const char* Short(bool zh) const { return (zh ? short_zh : short_en).c_str(); }
    const char* Summary(bool zh) const { return (zh ? summary_zh : summary_en).c_str(); }
};

struct ViewerMap {
    std::string map_id, name_en, name_zh, smap_v2_path, legacy_v1_path;
    std::uint64_t crc64_v2{}, crc64_v1{};
    std::string default_mode = "conquest_standard", theme_id = "rotterdam_harbor";
    const char* Name(bool zh) const { return (zh ? name_zh : name_en).c_str(); }
};

// 时间统一保留为模拟步。画倒计时才除以每秒的步数，不会随窗口帧率变化。
struct ViewerMode {
    std::string id, name_en, name_zh;
    unsigned starting_tickets = 200, respawn_ticks = 180, redeploy_ticks = 60;
    unsigned bleed_interval_ticks = 60, squad_size = 4;
    float capture_radius_m = 6;
    bool friendly_fire = false;
    const char* Name(bool zh) const { return (zh ? name_zh : name_en).c_str(); }
};

struct ViewerFaction {
    std::string slug, name_en, name_zh;
    Color accent_rgb, signal_rgb, uniform_rgb;
    const char* Name(bool zh) const { return (zh ? name_zh : name_en).c_str(); }
};

struct ViewerItem {
    // 道具直接保存编号。技能可以多选，所以这里保存的是对应的位值，例如编号 2 对应 4。
    unsigned id;
    std::string slug, name_en, name_zh;
    const char* Name(bool zh) const { return (zh ? name_zh : name_en).c_str(); }
};

using ViewerFactions = std::array<ViewerFaction, 2>;
using ViewerItems = std::array<ViewerItem, 4>;

// 本地清单和大厅回复都含有嵌套数组。只按当前层的字段名读取，例如地图名不会混入旗点名。
namespace lobby_json {
void Trim(std::string_view& input);
std::string_view TakeValue(std::string_view& input);
bool Consume(std::string_view& input, char c);
std::string_view FindMember(std::string_view object, std::string_view key);
std::string_view Member(std::string_view object, std::string_view key);

// 房间列表与战绩都由一组 JSON 对象组成。每次取出一整行再读下一处逗号，空数组表示暂时没有记录。
template<class ReadRow>
inline void ForEachRow(std::string_view rows, ReadRow read) {
    if (rows == "null") return;
    if (!Consume(rows, '[')) throw std::runtime_error("Malformed JSON list");
    if (Consume(rows, ']')) return;
    do {
        read(TakeValue(rows));
    } while (Consume(rows, ','));
    if (!Consume(rows, ']')) throw std::runtime_error("Malformed JSON list");
}

std::string ReadText(std::string_view value);
std::string Text(std::string_view row, std::string_view key);
std::string OptionalText(std::string_view row, std::string_view key, std::string fallback = {});
std::vector<ViewerMode> Modes(std::string_view json);
Color Rgb(std::string_view row, const char* key);
ViewerFactions Factions(std::string_view json);
ViewerItems Items(std::string_view json, bool perks);
} // namespace lobby_json

std::string CatalogPath(const std::filesystem::path& root, std::string_view relative);
std::string CatalogJson(const std::filesystem::path& file, std::string_view format);

struct ViewerContent {
    std::vector<ViewerWeapon> weapons;
    std::vector<ViewerMap> maps;
    // 老版本没有道具、技能文件。编号和中英文名称与平台内置的四项一一对应。
    ViewerItems gadgets{{
        {0, "medkit", "Medkit", "医疗包"}, {1, "ammo_crate", "Ammo Crate", "弹药箱"},
        {2, "frag_grenade", "Frag Grenade", "破片手雷"}, {3, "smoke_grenade", "Smoke Grenade", "烟雾弹"}
    }};
    ViewerItems perks{{
        {1, "fast_reload", "Fast Reload", "快速换弹"}, {2, "flak_armor", "Flak Armor", "防爆护甲"},
        {4, "quick_regen", "Quick Regen", "快速恢复"}, {8, "sprint_boost", "Sprint Boost", "疾行突击"}
    }};
    std::vector<ViewerMode> modes{
        {"conquest_standard", "Standard Conquest", "标准征服"},
        {"conquest_blitz", "Blitz Conquest", "快速征服", 100, 120}
    };
    ViewerFactions factions{{
        {"blue", "Blue Team", "蓝方", {62,160,240,255}, {96,224,255,255}, {44,76,110,255}},
        {"red", "Red Team", "红方", {236,82,64,255}, {255,147,80,255}, {116,54,50,255}}
    }};
    // 入场时复制本局规则。稍后刷新大厅、切换平台或翻看别的地图，都不会改掉正在显示的倒计时和队色。
    ViewerMode current_mode = modes.front();
    std::optional<ViewerFactions> room_factions;
    std::size_t default_index = 0;
    std::optional<std::size_t> current_index;
    ViewerMap custom_map;

    const ViewerMap& CurrentMap() const {
        return current_index ? maps[*current_index] : custom_map;
    }
    const ViewerWeapon& Weapon(unsigned id) const {
        return weapons[id < weapons.size() ? id : 0];
    }
    const ViewerMode& CurrentMode() const { return current_mode; }
    const ViewerFaction& Faction(unsigned team) const {
        return (room_factions ? *room_factions : factions)[team == 1 ? 1 : 0];
    }

    void SetMode(std::string_view id);
    const ViewerMap* FindMap(std::string_view id) const;
    const char* MapName(const std::string& id, bool zh) const;
    const char* ModeName(const std::string& id, bool zh) const;
    std::size_t MapIndex(std::string_view id) const;
    std::string LocalPath(std::size_t index) const;
    std::string TicketPath(std::uint64_t crc) const;
    void SetCurrent(std::uint64_t crc, const std::string& path);
    void LoadMaps(const std::filesystem::path& root);
    std::vector<std::byte> LoadWeapons(const std::filesystem::path& root, const std::string& explicit_path);
};

} // namespace viewer_ui
