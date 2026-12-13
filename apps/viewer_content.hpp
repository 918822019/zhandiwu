#pragma once

// 大厅与本机界面共用一份目录。中文、英文来自 JSON，真正能选哪些装备由核心读到的二进制包决定。
#include "room_control.hpp"
#include "sim_ffi.h"
#include "bf_format/swep_format.hpp"
#include <bit>
#include <raylib.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <optional>
#include <utility>

namespace viewer_ui {

// 按键 1 对应编号 0。单独换装时编号分成低两位和高三位，确认部署时高三位要留给出生点。
// 放不下的编号必须分开传，否则第 5 件装备会被当成第 1 件。
inline constexpr std::uint16_t WeaponButtons(unsigned id, bool deploying = false) {
    if (id >= 32 || (deploying && id >= 4)) return 0;
    return SIM_BTN_SELECT_WEAPON | ((id & 3u) << 9) | (((id >> 2) & 7u) << SIM_BTN_WEAPON_HIGH_SHIFT);
}

// 本地清单和大厅回复都含有嵌套数组。只按当前层的字段名读取，例如地图名不会混入旗点名。
namespace lobby_json {
// 只移动读取位置来跳过空白，不复制或改写原文。
inline void Trim(std::string_view& input) {
    input.remove_prefix(std::min(input.size(), input.find_first_not_of(" \t\r\n")));
}

// 从输入中取出一个完整的 JSON 值。数括号层数并记录是否在引号里，才能分清列表分隔符与文字里的逗号。
inline std::string_view TakeValue(std::string_view& input) {
    Trim(input);
    const auto start = input;
    unsigned depth = 0;
    bool quoted = false;
    while (!input.empty()) {
        const char c = input.front();
        if (!quoted && !depth && (c == ',' || c == '}' || c == ']')) break;
        input.remove_prefix(1);
        if (quoted && c == '\\' && !input.empty()) {
            input.remove_prefix(1);
        } else if (c == '"') {
            quoted = !quoted;
            if (!quoted && !depth) break;
        } else if (!quoted) {
            if (c == '[' || c == '{') ++depth;
            if ((c == ']' || c == '}') && --depth == 0) break;
        }
    }
    if (quoted || depth || start.size() == input.size()) throw std::runtime_error("Malformed JSON response");
    auto value = start.substr(0, start.size() - input.size());
    return value.substr(0, value.find_last_not_of(" \t\r\n") + 1);
}

// 跳过空白后试读一个标点。只有标点匹配才前移，供解析器识别对象和数组的边界。
inline bool Consume(std::string_view& input, char c) {
    Trim(input);
    if (input.empty() || input.front() != c) return false;
    input.remove_prefix(1);
    return true;
}

// 逐对读取指定对象的键和值。整个嵌套对象算一个值，这样内层的同名键不会被当作当前层的字段。返回的视图借用原响应字节。
inline std::string_view FindMember(std::string_view object, std::string_view key) {
    if (Consume(object, '{')) {
        do {
            if (Consume(object, '}')) break;
            const auto name = TakeValue(object);
            if (!Consume(object, ':')) break;
            const auto value = TakeValue(object);
            if (name.size() == key.size() + 2 && name.substr(1, key.size()) == key) return value;
        } while (Consume(object, ','));
    }
    return {};
}

// 旧平台可能没有新增字段。必填字段缺失时报错，可选字段则由调用方提供默认值。
inline std::string_view Member(std::string_view object, std::string_view key) {
    const auto value = FindMember(object, key);
    if (value.empty()) throw std::runtime_error("Missing JSON field: " + std::string(key));
    return value;
}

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

// 烘焙器直接写 UTF-8。带引号或反斜杠的显示文字要先还原，不能把转义符画到屏幕上。
inline std::string ReadText(std::string_view value) {
    if (value.size() < 2 || value.front() != '"' || value.back() != '"')
        throw std::runtime_error("Invalid catalog string");
    std::string text;
    for (std::size_t i = 1; i + 1 < value.size(); ++i) {
        if (value[i] == '\\') {
            if (++i + 1 >= value.size()) throw std::runtime_error("Incomplete catalog escape");
            // 平台会把昵称里的 &、<、> 写成 Unicode 转义，显示时还原为原字符。
            if (value[i] == 'u' && i + 5 < value.size()) {
                const auto code = room::Number<unsigned>(value.substr(i+1,4),16);
                if (code < 32 || code > 126) throw std::runtime_error("Unsupported catalog escape");
                text += static_cast<char>(code);
                i += 4;
                continue;
            }
            if (value[i] != '\\' && value[i] != '"' && value[i] != '/')
                throw std::runtime_error("Unsupported catalog escape");
        }
        if (static_cast<unsigned char>(value[i]) < 32) throw std::runtime_error("Invalid catalog text");
        text += value[i];
    }
    return text;
}

inline std::string Text(std::string_view row, std::string_view key) {
    return ReadText(Member(row, key));
}

inline std::string OptionalText(std::string_view row, std::string_view key, std::string fallback = {}) {
    const auto value = FindMember(row, key);
    return value.empty() || value == "null" ? std::move(fallback) : ReadText(value);
}
} // namespace lobby_json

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

namespace lobby_json {
// 本地清单和网络目录共用解析代码。先读完整份，再替换可用目录，读到一半出错仍能使用默认值。
inline std::vector<ViewerMode> Modes(std::string_view json) {
    std::vector<ViewerMode> result;
    ForEachRow(Member(json, "modes"), [&](std::string_view row) {
        const auto number = [&](const char* key) { return room::Number<unsigned>(Member(row, key)); };
        const auto radius = Member(row, "capture_radius_m");
        float meters{};
        const auto end = radius.data()+radius.size();
        const auto parsed = std::from_chars(radius.data(), end, meters);
        const auto friendly = Member(row, "friendly_fire");
        const auto id = Text(row, "id");
        if (id.empty() || std::any_of(result.begin(), result.end(), [&](const auto& mode) { return mode.id == id; }) ||
            parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(meters) || meters <= 0 ||
            (friendly != "true" && friendly != "false"))
            throw std::runtime_error("Invalid mode entry");
        result.push_back({id, Text(row, "name_en"), Text(row, "name_zh"), number("starting_tickets"),
                          number("respawn_ticks"), number("redeploy_ticks"), number("bleed_interval_ticks"),
                          number("squad_size"), meters, friendly == "true"});
    });
    if (result.empty()) throw std::runtime_error("Empty mode catalog");
    return result;
}

// 每种颜色有三个 0 到 255 的分量。透明度由界面决定，目录中不用填。
inline Color Rgb(std::string_view row, const char* key) {
    std::array<unsigned char,3> rgb{};
    std::size_t i = 0;
    ForEachRow(Member(row, key), [&](std::string_view channel) {
        rgb.at(i++) = room::Number<unsigned char>(channel);
    });
    if (i != rgb.size()) throw std::runtime_error("Invalid faction color");
    return {rgb[0], rgb[1], rgb[2], 255};
}

inline ViewerFactions Factions(std::string_view json) {
    ViewerFactions result{};
    ForEachRow(Member(json, "factions"), [&](std::string_view row) {
        auto& team = result.at(room::Number<unsigned>(Member(row, "team_id")));
        if (!team.slug.empty()) throw std::runtime_error("Duplicate faction");
        team = {Text(row, "slug"), Text(row, "name_en"), Text(row, "name_zh"),
                Rgb(row, "accent_rgb"), Rgb(row, "signal_rgb"), Rgb(row, "uniform_rgb")};
    });
    for (const auto& team : result)
        if (team.slug.empty()) throw std::runtime_error("Missing faction");
    return result;
}

inline ViewerItems Items(std::string_view json, bool perks) {
    ViewerItems result{};
    ForEachRow(Member(json, perks ? "perks" : "gadgets"), [&](std::string_view row) {
        const auto i = room::Number<unsigned>(Member(row, perks ? "bit" : "id"));
        auto& item = result.at(i);
        const unsigned value = perks ? 1u << i : i;
        if (!item.slug.empty() || (perks && room::Number<unsigned>(Member(row, "mask")) != value))
            throw std::runtime_error("Invalid loadout entry");
        item = {value, Text(row, "slug"), Text(row, "name_en"), Text(row, "name_zh")};
    });
    for (const auto& item : result)
        if (item.slug.empty()) throw std::runtime_error("Missing loadout item");
    return result;
}
} // namespace lobby_json

// 只允许读成品目录内的相对路径。大厅只能指定地图编号和校验值，不能指定本机文件。
inline std::string CatalogPath(const std::filesystem::path& root, std::string_view relative) {
    if (relative.empty()) return {};
    const std::filesystem::path path(relative);
    if (path.has_root_path() || std::find(path.begin(), path.end(), "..") != path.end())
        throw std::runtime_error("Invalid catalog path");
    return (root / path).string();
}

inline std::string CatalogJson(const std::filesystem::path& file, std::string_view format) {
    const auto bytes = room::ReadBytes(file.string());
    std::string json(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (json.starts_with("\xef\xbb\xbf")) json.erase(0, 3);
    if (lobby_json::Text(json, "format") != format) throw std::runtime_error("Invalid catalog format");
    return json;
}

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
    void SetMode(std::string_view id) {
        for (const auto& mode : modes) {
            if (mode.id == id) {
                current_mode = mode;
                return;
            }
        }
    }

    // 旧战绩或房间列表可能用文件名、地图编号或显示名称。这里只比较名字，不读取平台指定的路径。
    const ViewerMap* FindMap(std::string_view id) const {
        auto stem = id.substr(id.find_last_of("/\\") + 1);
        if (stem.ends_with(".simmap")) stem.remove_suffix(7);
        for (const auto& map : maps)
            if (map.map_id == stem || map.name_en == id || map.name_zh == id) return &map;
        return nullptr;
    }
    const char* MapName(const std::string& id, bool zh) const {
        if (const auto* map = FindMap(id)) return map->Name(zh);
        return id.empty() ? "--" : id.c_str();
    }
    const char* ModeName(const std::string& id, bool zh) const {
        for (const auto& mode : modes)
            if (mode.id == id) return mode.Name(zh);
        return id.empty() ? "--" : id.c_str();
    }

    std::size_t MapIndex(std::string_view id) const {
        for (std::size_t i = 0; i < maps.size(); ++i)
            if (maps[i].map_id == id) return i;
        throw std::runtime_error("Unknown map id: " + std::string(id));
    }

    // 本地先找新版。手工选图找不到文件时仍把路径交给读取器报错，不能悄悄进入其他地图。
    std::string LocalPath(std::size_t index) const {
        const auto& map = maps.at(index);
        if (!std::filesystem::is_regular_file(map.smap_v2_path) && !map.legacy_v1_path.empty())
            return map.legacy_v1_path;
        return map.smap_v2_path;
    }

    // 同一个地图编号可能有两版文件。票据里给出哪一版的 CRC，就只返回那一版。
    std::string TicketPath(std::uint64_t crc) const {
        for (const auto& map : maps) {
            if (crc && crc == map.crc64_v2) return map.smap_v2_path;
            if (crc && crc == map.crc64_v1) return map.legacy_v1_path;
        }
        return {};
    }

    // 启动和切图成功后才更新标题。用 --map 载入清单以外的地图时显示文件名。
    void SetCurrent(std::uint64_t crc, const std::string& path) {
        room_factions.reset();
        current_mode = modes.front();
        for (std::size_t i = 0; i < maps.size(); ++i) {
            const auto& map = maps[i];
            if ((crc && (crc == map.crc64_v1 || crc == map.crc64_v2)) ||
                (!map.crc64_v2 && path == map.smap_v2_path)) {
                current_index = i;
                SetMode(map.default_mode);
                return;
            }
        }
        current_index.reset();
        const auto name = std::filesystem::path(path).stem().string();
        custom_map = {"", path.empty() ? "Gatehouse" : name, path.empty() ? "门楼靶场" : name, "", ""};
    }

    void LoadMaps(const std::filesystem::path& root) {
        using namespace lobby_json;
        // 清单彼此独立，某一份失败只保留那一份的内置值。默认模式放在首位，方便未知地图使用。
        const auto load = [&](const char* file, const char* format, const auto& read) {
            try {
                if (std::filesystem::is_regular_file(root / file)) read(CatalogJson(root / file, format));
            } catch (const std::exception& e) {
                std::fprintf(stderr, "Viewer %s fallback: %s\n", file, e.what());
            }
        };
        load("modes_catalog.json", "MODES_CATALOG v1", [&](const auto& json) {
            auto list = Modes(json);
            const auto id = Text(json, "default_mode_id");
            const auto first = std::find_if(list.begin(), list.end(), [&](const auto& m) { return m.id == id; });
            if (first == list.end()) throw std::runtime_error("Unknown default mode");
            std::rotate(list.begin(), first, first+1);
            modes = std::move(list);
        });
        load("factions_catalog.json", "FACTIONS_CATALOG v1", [&](const auto& json) { factions = Factions(json); });
        load("gadgets_catalog.json", "GADGETS_CATALOG v1", [&](const auto& json) { gadgets = Items(json, false); });
        load("perks_catalog.json", "PERKS_CATALOG v1", [&](const auto& json) { perks = Items(json, true); });
        maps.clear();
        try {
            const auto json = CatalogJson(root / "maps_manifest.json", "MAPS_MANIFEST v1");
            ForEachRow(Member(json, "maps"), [&](std::string_view row) {
                const auto id = Text(row, "map_id");
                const auto v1 = Text(row, "crc64_v1"), v2 = Text(row, "crc64_v2");
                const auto old_path = CatalogPath(root, Text(row, "legacy_v1_path"));
                const auto new_path = CatalogPath(root, Text(row, "smap_v2_path"));
                if (id.empty() || new_path.empty() || v2.size() != 16 || v1.empty() != old_path.empty() ||
                    (!v1.empty() && v1.size() != 16) ||
                    std::any_of(maps.begin(), maps.end(), [&](const auto& m) { return m.map_id == id; }))
                    throw std::runtime_error("Invalid map entry");
                maps.push_back({id, Text(row, "name_en"), Text(row, "name_zh"), new_path, old_path,
                                room::Number<uint64_t>(v2, 16), v1.empty() ? 0 : room::Number<uint64_t>(v1, 16),
                                OptionalText(row, "default_mode", modes.front().id), OptionalText(row, "theme_id")});
            });
            default_index = MapIndex(Text(json, "default_map_id"));
        } catch (const std::exception& e) {
            // 老版本没有清单，仍可打开旧文件，也可按旧票据的校验值进房。
            std::fprintf(stderr, "Viewer map fallback: %s\n", e.what());
            maps = {{"rotterdam_greybox", "Rotterdam Harbor", "鹿特丹港区",
                     (root / "maps/rotterdam_greybox.simmap").string(), (root / "rotterdam_greybox.simmap").string(),
                     0, UINT64_C(0x1220a8a3b0313eac)}};
            default_index = 0;
        }
        current_index = default_index;
        current_mode = modes.front();
        SetMode(CurrentMap().default_mode);
    }

    // 窗口打开前先检查包的大小、CRC 和编号。这样 --weapon 的范围和首次显示的菜单都与核心一致。
    std::vector<std::byte> LoadWeapons(const std::filesystem::path& root, const std::string& explicit_path) {
        using namespace lobby_json;
        weapons.clear();
        std::string path = (root / "weapons.simwep").string();
        try {
            const auto json = CatalogJson(root / "weapons_catalog.json", "SWEP_CATALOG v1");
            ForEachRow(Member(json, "weapons"), [&](std::string_view row) {
                if (weapons.size() >= SIM_MAX_WEAPONS || room::Number<unsigned>(Member(row, "id")) != weapons.size())
                    throw std::runtime_error("Invalid weapon id");
                weapons.push_back({Text(row, "slug"), Text(row, "category"), Text(row, "name_en"), Text(row, "name_zh"),
                                   Text(row, "short_en"), Text(row, "short_zh"), Text(row, "summary_en"), Text(row, "summary_zh"),
                                   OptionalText(row, "audio_profile"), OptionalText(row, "visual_archetype")});
            });
            if (weapons.empty()) throw std::runtime_error("Empty weapon catalog");
            path = CatalogPath(root, Text(json, "binary_file"));
        } catch (const std::exception& e) {
            // 这里仅补回旧版名字。容量、换弹时间等数字仍从核心的默认目录读取。
            std::fprintf(stderr, "Viewer weapon fallback: %s\n", e.what());
            weapons = {
                {"assault_rifle", "rifle", "Assault Rifle", "突击步枪", "AR", "步枪", "", ""},
                {"bolt_sniper", "sniper", "Bolt-Action Sniper Rifle", "拉栓狙击枪", "SNIPER", "狙击", "", ""},
                {"submachine_gun", "smg", "Submachine Gun", "冲锋枪", "SMG", "冲锋枪", "", ""},
                {"rocket_launcher", "launcher", "Rocket Launcher", "火箭筒", "ROCKET", "火箭筒", "", ""}
            };
        }
        // 直接读取共享格式，先用旧版四项作为后备。文件通过全部校验后才使用新目录。
        bf_format::SwepPack catalog;
        std::span<const bf_format::SwepRecord> records = bf_format::kLegacyWeapons;
        std::vector<std::byte> bytes;
        if (!explicit_path.empty() || std::filesystem::is_regular_file(path)) {
            bytes = room::ReadBytes(explicit_path.empty() ? path : explicit_path);
            if (!bf_format::ParseSwep(bytes, catalog)) throw std::runtime_error("Invalid weapon pack");
            records = std::span(catalog.records).first(catalog.count);
        }

        // 默认只显示清单与核心都支持的条目。缺少清单时，即使磁盘还有新包，也沿用四个旧选项。
        // 手动指定的包可能比本机文案多，这时用包内标识补齐名字。
        weapons.resize(explicit_path.empty() ? std::min(weapons.size(), records.size()) : records.size());
        for (std::size_t i = 0; i < weapons.size(); ++i) {
            auto& entry = weapons[i];
            // 解码后的 64 字节记录与 C 接口字段逐一对应。只复制值，不借用文件里的指针。
            static_assert(offsetof(SimWeaponInfo, slug) == offsetof(bf_format::SwepRecord, slug));
            const auto info = std::bit_cast<SimWeaponInfo>(records[i]);
            if (entry.slug != info.slug)
                entry = {info.slug, "", info.slug, info.slug, info.slug, info.slug, "", ""};
            // 旧清单只写了装备标识，按原来的类型补齐视听表现。这里不改核心里的数值。
            if (entry.visual_archetype.empty()) entry.visual_archetype = entry.slug;
            if (entry.audio_profile.empty()) {
                if (entry.slug == "bolt_sniper") entry.audio_profile = "sniper_bolt";
                else if (entry.slug == "submachine_gun") entry.audio_profile = "smg_standard";
                else if (entry.slug == "rocket_launcher") entry.audio_profile = "launcher_rocket";
                else if (entry.slug == "lmg_support") entry.audio_profile = "lmg_support";
                else entry.audio_profile = "rifle_standard";
            }
            entry.info = info;
            if (entry.summary_en.empty() || entry.summary_zh.empty()) {
                entry.summary_en = std::to_string(info.rpm_display) + " RPM / " + std::to_string(info.damage) + " DMG";
                entry.summary_zh = "每分钟 " + std::to_string(info.rpm_display) + " 发 / 伤害 " + std::to_string(info.damage);
            }
        }
        return bytes;
    }
};

} // namespace viewer_ui
