#include "content_packer.hpp"
#include "mini_json.hpp"
#include "simanim_writer.hpp"
#include "simmap_writer.hpp"
#include "bf_format/smap_format.hpp"
#include "bf_format/swep_format.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <set>
#include <sstream>

namespace bf::baker {
namespace {
using json::Value;
using Array = Value::Array;
using Object = Value::Object;
using Path = std::filesystem::path;
using Names = std::set<std::string>;

// 先检查源文件并在内存里排好全部输出。即使最后一张图有错误，也不会留下半套新清单。
struct Package {
    const PackOptions& options;
    std::map<Path, Bytes> files;
    std::ostringstream table;

    explicit Package(const PackOptions& settings) : options(settings) {
        if (options.stats)
            table << "map_id               size_m(XxYxZ)          static buildings flags zones spawns depth bytes\n";
    }

    void text(const Path& path, const std::string& s) {
        files.emplace(path, Bytes(s.begin(), s.end()));
    }

    void catalog(const Path& path, const Value& value) {
        text(path, json::Dump(value, options.minify_json));
    }

    void mapRow(const std::string& id, const Scene& scene, const MapV2Meta& meta, const BakedMapV2& baked) {
        if (!options.stats) return;
        const auto size = baked.summary.bounds.max - baked.summary.bounds.min;
        std::ostringstream dimensions;
        dimensions << std::fixed << std::setprecision(2) << size.x << 'x' << size.y << 'x' << size.z;
        table << std::left << std::setw(20) << id << ' ' << std::setw(21) << dimensions.str()
              << std::right << std::setw(8) << scene.statics.size() << std::setw(10) << scene.buildings.size()
              << std::setw(6) << scene.flags.size() << std::setw(6) << scene.spawns.size()
              << std::setw(7) << meta.local_spawns.size() << std::setw(6) << baked.summary.max_support_depth
              << ' ' << baked.bytes.size() << '\n';
    }
};

void Require(bool ok, const std::string& message) {
    if (!ok) throw std::invalid_argument(message);
}

std::string Hex64(std::uint64_t crc) {
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << crc;
    return out.str();
}

const std::string& Text(const Value& value, const char* field) {
    const auto& s = value.as<std::string>(field);
    Require(s.find_first_not_of(" \r\n\t") != std::string::npos && s.find('\0') == s.npos,
            std::string("empty or invalid ") + field);
    return s;
}

// 标识符也会用于拼接文件名。限制字符集，避免斜杠或 .. 把读写引到别的目录。
void CheckId(std::string_view s, const char* field, std::size_t limit = bf_format::kMaxIdLen) {
    constexpr auto allowed = "abcdefghijklmnopqrstuvwxyz0123456789_-";
    Require(!s.empty() && s.size() <= limit && s.find_first_not_of(allowed) == s.npos,
            std::string("invalid ") + field);
}

const std::string& Id(const Value& row, const char* field, std::size_t limit = bf_format::kMaxIdLen) {
    const auto& id = Text(row.at(field), field);
    CheckId(id, field, limit);
    return id;
}

// 整数先在宽类型中检查上下限，确保写进一两个字节时不会溢出。
int Integer(const Value& value, const char* field, int lo, int hi) {
    const auto n = value.as<std::int64_t>(field);
    Require(n >= lo && n <= hi, std::string("out of range: ") + field);
    return static_cast<int>(n);
}

float Real(const Value& value, const char* field, double lo, double hi) {
    const double n = value.number(field);
    Require(n >= lo && n <= hi, std::string("out of range: ") + field);
    const float f = static_cast<float>(n);
    Require(f != 0 || n == 0, std::string("too small for float: ") + field);
    return f;
}

// 武器和模式都按索引顺序加载。给错误加上文件名，便于区分同名字段来自哪一条。
template<class Check>
Array ReadRows(const Path& dir, const Value& index, const char* key, Check check) {
    Array rows;
    for (const auto& item : index.at(key).as<Array>(key)) {
        const auto& name = Text(item, key);
        Require(name.ends_with(".json"), "expected .json file: " + name);
        CheckId(name.substr(0, name.size() - 5), key);
        auto file = dir / name;
        auto row = json::Read(file);
        try {
            check(row, rows.size());
        } catch (const std::invalid_argument& e) {
            throw std::invalid_argument(file.string() + ": " + e.what());
        }
        rows.push_back(std::move(row));
    }
    Require(!rows.empty(), std::string("empty index: ") + key);
    return rows;
}

// 前四项和核心的默认目录一致，打包时还要核对第五项。这里只做比对，输出仍来自源文件。
constexpr bf_format::SwepRecord kFrozen[] = {
    bf_format::kLegacyWeapons[0], bf_format::kLegacyWeapons[1],
    bf_format::kLegacyWeapons[2], bf_format::kLegacyWeapons[3],
    {4, bf_format::kWeaponFlagAutomatic, 60, 30, 11, 105, 195, 8, 650, 0,
     720.0f, 0.07f, 2.0f, 0.75f, 0.0f, bf_format::SlugHash("lmg_support"), "lmg_support"}
};

void EncodeWeapon(Bytes& bytes, const Value& row, std::size_t index, Names& slugs) {
    const int id = Integer(row.at("id"), "id", 0, static_cast<int>(bf_format::kMaxWeapons) - 1);
    Require(static_cast<std::size_t>(id) == index, "id must equal index " + std::to_string(index));
    const auto& slug = Id(row, "slug", bf_format::kSwepSlugSize - 1);
    Require(slugs.insert(slug).second, "duplicate slug " + slug);
    for (auto key : {"name_zh", "name_en", "short_zh", "short_en", "summary_zh", "summary_en",
                     "category", "visual_archetype", "audio_profile"}) Text(row.at(key), key);

    // 这三个开关分别占最低的三位。例如自动连发的标志值是二进制 100，也就是十进制 4。
    const int flags = (row.at("explosive").as<bool>("explosive") ? bf_format::kWeaponFlagExplosive : 0) |
                      (row.at("can_breach").as<bool>("can_breach") ? bf_format::kWeaponFlagCanBreach : 0) |
                      (row.at("automatic").as<bool>("automatic") ? bf_format::kWeaponFlagAutomatic : 0);
    const int ammo = Integer(row.at("ammo"), "ammo", 1, 250);
    const int damage = Integer(row.at("damage"), "damage", 1, 255);
    const int interval = Integer(row.at("fire_interval_half_ticks"), "fire_interval_half_ticks", 2, 600);
    const int recoil = Integer(row.at("recoil_q16"), "recoil_q16", 0, 2048);
    const int reload = Integer(row.at("reload_ticks"), "reload_ticks", 1, 600);
    const int raise = Integer(row.at("raise_ticks"), "raise_ticks", 0, 60);
    const int rpm = Integer(row.at("rpm_display"), "rpm_display", 0, 65535);
    const float speed = Real(row.at("muzzle_speed_mps"), "muzzle_speed_mps", 1, 2000);
    const float drag = Real(row.at("drag"), "drag", 0, 2);
    const float head = Real(row.at("headshot_multiplier"), "headshot_multiplier", 1, 5);
    const float limb = Real(row.at("limb_multiplier"), "limb_multiplier", 0.1, 2);
    const float splash = Real(row.at("splash_radius_m"), "splash_radius_m", 0, 25);
    Require((flags & bf_format::kWeaponFlagExplosive) || splash == 0, "non-explosive entry has splash_radius_m");
    if (index < std::size(kFrozen)) {
        const auto& f = kFrozen[index];
        Require(slug == f.slug && flags == f.flags && ammo == f.ammo && damage == f.damage &&
                interval == f.fire_interval_half_ticks && recoil == f.recoil_q16 && reload == f.reload_ticks &&
                speed == f.muzzle_speed_mps && drag == f.drag && splash == f.splash_radius_m &&
                raise == f.raise_ticks && rpm == f.rpm_display && head == f.headshot_multiplier && limb == f.limb_multiplier,
                "incompatible frozen entry " + std::to_string(id));
    }

    // 逐字段写入，避免编译器在结构体成员之间自动补空隙。0..15 是整数，16..35 是五个浮点数。
    const auto start = bytes.size();
    for (int value : {id, flags, ammo, damage}) Put(bytes, value, 1);
    for (int value : {interval, recoil, reload, raise, rpm, 0}) Put(bytes, value, 2);
    for (float value : {speed, drag, head, limb, splash}) PutFloat(bytes, value);

    // FNV-1a 只计算实际字符。36..39 写哈希，40..63 写字符，剩余位置连同结束符全部填零。
    Put(bytes, bf_format::Fnv1a32(slug.data(), slug.size()), 4);
    bytes.insert(bytes.end(), slug.begin(), slug.end());
    bytes.resize(start + bf_format::kSwepRecordSize, 0);
}

int PackWeapons(const Path& dir, Package& package) {
    Bytes payload;
    Names slugs;
    const auto index = json::Read(dir / "index.json");
    const auto count = index.at("weapons").as<Array>("weapons").size();
    Require(count >= std::size(kFrozen) && count <= bf_format::kMaxWeapons, "expected 5..64 weapons");
    payload.reserve(count * bf_format::kSwepRecordSize);
    auto rows = ReadRows(dir, index, "weapons", [&](const Value& row, std::size_t i) {
        EncodeWeapon(payload, row, i, slugs);
    });
    auto bytes = Wrap(bf_format::kSwepMagic, static_cast<std::uint16_t>(count), payload, bf_format::kSwepVersionV1);
    package.catalog("weapons_catalog.json", Object{
        {"format", "SWEP_CATALOG v1"}, {"binary_file", "weapons.simwep"},
        {"crc64", Hex64(bf_format::ReadLittle(bytes, 8, 8))}, {"weapons", std::move(rows)}
    });
    package.files.emplace("weapons.simwep", std::move(bytes));
    return static_cast<int>(count);
}

// 先收集模式编号，后面每张地图的 default_mode 都必须能在这里找到。
Names PackModes(const Path& dir, Package& package) {
    Names ids;
    const auto index = json::Read(dir / "index.json");
    const auto& defaultId = Id(index, "default_mode_id");
    auto rows = ReadRows(dir, index, "modes", [&](const Value& row, std::size_t) {
        const auto& id = Id(row, "id");
        Require(ids.insert(id).second, "duplicate mode " + id);
        for (auto key : {"name_zh", "name_en"}) Text(row.at(key), key);
        for (auto key : {"starting_tickets", "bleed_interval_ticks", "respawn_ticks", "redeploy_ticks"})
            Integer(row.at(key), key, 1, 65535);
        Integer(row.at("squad_size"), "squad_size", 1, 64);
        Require(Real(row.at("capture_radius_m"), "capture_radius_m", 0, 100000) > 0,
                "capture_radius_m must be positive");
        row.at("friendly_fire").as<bool>("friendly_fire");
    });
    Require(ids.contains(defaultId), "unknown default_mode_id: " + defaultId);
    package.catalog("modes_catalog.json", Object{
        {"format", "MODES_CATALOG v1"}, {"default_mode_id", defaultId}, {"modes", std::move(rows)}
    });
    return ids;
}

void PackFactions(const Path& dir, int weaponCount, Package& package) {
    auto source = json::Read(dir / "factions.json");
    const auto& rows = source.at("factions").as<Array>("factions");
    Require(rows.size() == 2, "expected two factions");
    std::set<int> teams;
    Names slugs;
    for (const auto& row : rows) {
        const int team = Integer(row.at("team_id"), "team_id", 0, 1);
        Require(teams.insert(team).second, "duplicate team_id");
        Require(slugs.insert(Id(row, "slug")).second, "duplicate faction slug");
        for (auto key : {"name_zh", "name_en"}) Text(row.at(key), key);
        Integer(row.at("default_weapon_id"), "default_weapon_id", 0, weaponCount - 1);
        for (auto key : {"uniform_rgb", "accent_rgb", "signal_rgb"}) {
            const auto& rgb = row.at(key).as<Array>(key);
            Require(rgb.size() == 3, std::string("expected RGB triple: ") + key);
            for (const auto& channel : rgb) Integer(channel, key, 0, 255);
        }
        // 同一小队切换语言时沿用原下标，所以两列呼号必须一一对应。
        const auto& zh = row.at("squad_callsigns_zh").as<Array>("squad_callsigns_zh");
        const auto& en = row.at("squad_callsigns_en").as<Array>("squad_callsigns_en");
        Require(!zh.empty() && zh.size() == en.size(), "unmatched squad callsigns");
        for (const auto& s : zh) Text(s, "squad_callsigns_zh");
        for (const auto& s : en) Text(s, "squad_callsigns_en");
    }
    package.catalog("factions_catalog.json", Object{
        {"format", "FACTIONS_CATALOG v1"}, {"factions", rows}
    });
}

// 大厅在缺少清单时会使用相同的编号和名称。说明文字仍由内容作者填写。
struct LoadoutName {
    const char* slug;
    const char* zh;
    const char* en;
};
constexpr LoadoutName kGadgets[] = {
    {"medkit", "医疗包", "Medkit"}, {"ammo_crate", "弹药箱", "Ammo Crate"},
    {"frag_grenade", "破片手雷", "Frag Grenade"}, {"smoke_grenade", "烟雾弹", "Smoke Grenade"}
};
constexpr LoadoutName kPerks[] = {
    {"fast_reload", "快速换弹", "Fast Reload"}, {"flak_armor", "防爆护甲", "Flak Armor"},
    {"quick_regen", "快速恢复", "Quick Regen"}, {"sprint_boost", "疾行突击", "Sprint Boost"}
};

void PackLoadout(const Path& content, const std::string& key, const char* format,
                 std::span<const LoadoutName> expected, Package& package) {
    const auto dir = content / key;
    // 旧工程可以没有这个目录。一旦建立目录，缺文件或字段有误就必须报错。
    if (!std::filesystem::exists(dir)) return;
    const auto source = json::Read(dir / (key + ".json"));
    const auto& rows = source.at(key).as<Array>(key);
    Require(rows.size() == expected.size(), "wrong entry count in " + key);
    const bool perks = key == "perks";
    const char* field = perks ? "bit" : "id";
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        const auto& name = expected[i];
        const auto label = key + "[" + std::to_string(i) + "]";
        Require(row.at(field).as<std::int64_t>(field) == static_cast<std::int64_t>(i) &&
                Id(row, "slug") == name.slug, "invalid id or slug in " + label);
        // 技能可以同时选多个。第 2 位的掩码是 1 左移两位，值为 4。
        if (perks)
            Require(row.at("mask").as<std::int64_t>("mask") == (std::int64_t{1} << i), "invalid mask in " + label);
        Require(Text(row.at("name_zh"), "name_zh") == name.zh &&
                Text(row.at("name_en"), "name_en") == name.en, "invalid name in " + label);
        for (auto nameKey : {"summary_zh", "summary_en"}) Text(row.at(nameKey), nameKey);
    }
    package.catalog(key + "_catalog.json", Object{{"format", format}, {key, rows}});
}

// 旧文件只能读。先重算负载 CRC，再检查头部写的值，避免把损坏文件的校验值带进清单。
std::string LegacyCrc(const Path& out, const std::string& id, const std::string& name, const Bytes& v2) {
    const bool rotterdam = id == "rotterdam_greybox";
    Require(!rotterdam || name == "rotterdam_greybox.simmap", "incorrect Rotterdam legacy_v1_path");
    if (name.empty()) return {};
    Require(name.ends_with(".simmap"), "bad legacy_v1_path");
    CheckId(name.substr(0, name.size() - 7), "legacy_v1_path");
    const auto file = out / name;
    if (!std::filesystem::exists(file)) return {};
    std::ifstream in(file, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + file.string());
    Bytes legacy(std::istreambuf_iterator<char>{in}, {});
    bf_format::AssetHeader header;
    std::span<const std::byte> payload;
    Require(bf_format::ParseAndVerifyHeader(std::as_bytes(std::span(legacy)), bf_format::kSmapMagic, header, payload) &&
            header.version == bf_format::kSmapVersionV1 && header.field == 0 && payload.size() >= 4,
            "invalid SMAP v1 header or CRC: " + name);
    // 鹿特丹的新版本只能在碰撞数据后加内容，不能悄悄改掉旧几何。
    if (rotterdam) {
        const auto geometry = std::as_bytes(std::span(v2)).subspan(bf_format::kAssetHeaderSize);
        Require(payload.size() < geometry.size() && std::equal(payload.begin(), payload.end(), geometry.begin()),
                "Rotterdam geometry differs from SMAP v1");
    }
    return Hex64(header.crc64);
}

MapV2Meta ReadMeta(const Value& source, const Names& modes) {
    MapV2Meta meta{Id(source, "theme_id"), Id(source, "default_mode"), {}};
    Require(modes.contains(meta.default_mode), "unknown default_mode: " + meta.default_mode);
    for (const auto& item : source.at("local_spawns_sim_m").as<Array>("local_spawns_sim_m")) {
        int team = Integer(item.at("team"), "team", 0, 1);
        const auto& p = item.at("pos_sim_m").as<Array>("pos_sim_m");
        Require(p.size() == 3, "pos_sim_m needs XYZ");
        auto coord = [&](int i) {
            return Real(p[i], "pos_sim_m", -bf_format::kSmapCoordinateLimit, bf_format::kSmapCoordinateLimit);
        };
        meta.local_spawns.push_back({static_cast<unsigned>(team), {coord(0), coord(1), coord(2)}});
    }
    return meta;
}

// 在标记处画一条竖线。凸体的每个面都限制了这条线能穿过的高度区间。
// 返回值是相对脚底的高度，正数在脚底上方。不能直接用包围盒顶面代替斜坡的实际高度。
bool VerticalSpan(const Mesh& mesh, Vec3 point, float& bottom, float& top) {
    bottom = -std::numeric_limits<float>::infinity();
    top = std::numeric_limits<float>::infinity();
    for (const auto& face : mesh.triangles) {
        const auto a = mesh.vertices[face[0]];
        const auto n = Cross(mesh.vertices[face[1]] - a, mesh.vertices[face[2]] - a);
        const float d = Dot(n, a - point);
        const float length = std::sqrt(Dot(n, n));
        if (std::abs(n.y) <= 1e-7f * length) {
            // 面是竖直的，整条线在它的外侧时，脚下就碰不到这个物体。
            if (d < -1e-5f * length) return false;
        } else if (n.y > 0) {
            top = std::min(top, d / n.y);
        } else {
            bottom = std::max(bottom, d / n.y);
        }
        if (bottom > top + 1e-5f) return false;
    }
    return true;
}

constexpr float kEpsilon = 1e-5f;
constexpr float kBodyRadius = 0.35f - kEpsilon;
constexpr float kHead = 1.80f - kEpsilon;
constexpr float kGroundGap = 0.11f + kEpsilon;

// 用脚底、头顶两张水平面裁剪三角形。每裁一次最多多一个角，所以最多需要 3 + 2 个位置。
// 所有坐标先减去出生点，脚底就是原点，算很远的地图时也能保留较小的高度差。
using Polygon = std::array<Vec3, 5>;
std::size_t ClipHeight(std::span<const Vec3> input, Polygon& output, float height, bool above) {
    std::size_t count = 0;
    if (input.empty()) return count;
    auto a = input.back();
    for (const auto b : input) {
        // 端点正好落在平面上时只保留端点，避免重复添加相同的交点。
        if ((a.y < height && b.y > height) || (a.y > height && b.y < height)) {
            const float t = (height - a.y) / (b.y - a.y);
            output[count++] = a + (b - a) * t;
        }
        if (above ? b.y >= height : b.y <= height) output[count++] = b;
        a = b;
    }
    return count;
}

// 如果竖线没有穿过物体，圆柱仍可能擦到墙角。此时水平投影中离圆心最近的点一定落在边上。
bool IntersectsSide(const Mesh& mesh, Vec3 point) {
    Polygon lower, body;
    for (const auto& face : mesh.triangles) {
        const std::array triangle{mesh.vertices[face[0]] - point, mesh.vertices[face[1]] - point,
                                  mesh.vertices[face[2]] - point};
        const auto n = ClipHeight(triangle, lower, kEpsilon, true);
        const auto count = ClipHeight(std::span(lower).first(n), body, kHead, false);
        if (!count) continue;
        auto a = body[count - 1];
        for (const auto b : std::span(body).first(count)) {
            // 把原点投到线段上。t 夹在 0 和 1 之间，最近点不会跑到线段的延长线上。
            const auto d = b - a;
            const float lengthSq = d.x*d.x + d.z*d.z;
            const float t = lengthSq > 0 ? std::clamp(-(a.x*d.x + a.z*d.z) / lengthSq, 0.0f, 1.0f) : 0;
            const auto p = a + d * t;
            if (p.x*p.x + p.z*p.z < kBodyRadius*kBodyRadius) return true;
            a = b;
        }
    }
    return false;
}

struct StandingPoint {
    Vec3 pos;
    std::string label;
    bool spawn;
    bool supported = false;

    void check(const Geometry& g, const Aabb& box, bool fixed) {
        const auto lo = box.min - pos, hi = box.max - pos;
        if (hi.y < -kGroundGap || lo.y >= kHead) return;
        const auto dx = std::max({lo.x, -hi.x, 0.0f});
        const auto dz = std::max({lo.z, -hi.z, 0.0f});
        const bool atCenter = dx <= kEpsilon && dz <= kEpsilon;
        if (!atCenter && (!spawn || dx*dx + dz*dz >= kBodyRadius*kBodyRadius)) return;

        // 旧据点允许低于桥面 2 厘米。出生点没有这项宽限，脚底到固定地面的间隙为 0 至 11 厘米。
        const float feet = spawn ? kEpsilon : 0.02f + kEpsilon;
        const bool plainBox = g.box && g.rotation_z_degrees == 0;
        float bottom = lo.y, top = hi.y;
        if (atCenter && (plainBox || VerticalSpan(g.mesh, pos, bottom, top))) {
            if (fixed && top >= -kGroundGap && top <= feet) supported = true;
            if (top > feet && bottom < kHead)
                throw std::invalid_argument(label + " blocked by " + g.name);
        }
        // 正放盒子通过距离和高度判断就能确认碰撞。斜坡、凸包、斜盒的外框内还可能有空隙。
        if (spawn && hi.y > feet && (plainBox || IntersectsSide(g.mesh, pos)))
            throw std::invalid_argument(label + " blocked by " + g.name);
    }
};

// 单独写 SMAP 时格式允许空表，打包可玩的地图时还需要至少一个据点。
void CheckMapMarkers(const Scene& scene, const MapV2Meta& meta) {
    Require(!scene.flags.empty(), "expected 1..8 flags");
    Names names;
    std::vector<StandingPoint> points;
    points.reserve(scene.flags.size() + meta.local_spawns.size());
    for (const auto& flag : scene.flags) {
        json::CheckUtf8(flag.name);
        Require(std::none_of(flag.name.begin(), flag.name.end(), [](unsigned char c) {
                    return c < 32 || c == 127;
                }) && names.insert(flag.name).second, "invalid or duplicate flag name");
        points.push_back({flag.center, "flag " + flag.name, false});
    }
    for (std::size_t i = 0; i < meta.local_spawns.size(); ++i)
        points.push_back({meta.local_spawns[i].pos_sim_m, "local spawn " + std::to_string(i), true});

    // 一次取出一个物体，所有标记共用它的外框。可破坏构件会挡住身体，但不能当作永久地面。
    auto check = [&](const Geometry& g, bool fixed) {
        json::CheckUtf8(g.name);
        const auto box = Bounds(g.mesh.vertices);
        for (auto& p : points) p.check(g, box, fixed);
    };
    for (const auto& g : scene.statics) check(g, true);
    for (const auto& b : scene.buildings) {
        json::CheckUtf8(b.name);
        for (const auto& g : b.pieces) check(g, false);
    }
    for (const auto& p : points) Require(p.supported, p.label + " has no ground support");
}

// 清单沿用审阅文本的 9 位有效数字，保留原来的整数写法。只转换大厅使用的少量坐标，
// 省去把整张图的顶点和三角形写成文本后再读回内存的开销。
Value MarkerNumber(float number) {
    char digits[32];
    const auto result = std::to_chars(digits, digits + sizeof(digits), number, std::chars_format::general, 9);
    if (result.ec != std::errc{}) throw std::runtime_error("cannot format map marker");
    return json::Parse(std::string_view(digits, result.ptr));
}

Array MarkerVector(Vec3 v) {
    return {MarkerNumber(v.x), MarkerNumber(v.y), MarkerNumber(v.z)};
}

// 碰撞和战术信息在地图二进制中各写一次。清单只保留大厅需要的简介、路径和据点、出生区摘要。
Object PackMap(const Path& dir, const Path& out, const std::string& id, const Names& modes, Package& package) {
    const auto source = json::Read(dir / "map.json");
    Require(Id(source, "map_id") == id, "map_id must match its directory");
    const auto meta = ReadMeta(source, modes);
    const auto scene = LoadScene(dir / "geometry.scene");
    auto baked = BakeSimMapV2(scene, meta, package.options.minify_json);
    CheckMapMarkers(scene, meta);
    package.mapRow(id, scene, meta, baked);
    const auto crc = bf_format::ReadLittle(baked.bytes, 8, 8);
    const std::string binary = "maps/" + id + ".simmap";
    const std::string review = "maps/" + id + ".json";
    const auto& legacy = source.at("legacy_v1_path").as<std::string>("legacy_v1_path");

    Array flags, spawns;
    flags.reserve(scene.flags.size());
    spawns.reserve(scene.spawns.size());
    for (const auto& f : scene.flags)
        flags.emplace_back(Object{{"name", f.name}, {"center_sim_m", MarkerVector(f.center)},
                                  {"radius_m", MarkerNumber(f.radius)}});
    for (const auto& s : scene.spawns)
        spawns.emplace_back(Object{{"team", static_cast<int>(s.team)}, {"center_sim_m", MarkerVector(s.center)},
                                   {"half_extent_sim_m", MarkerVector(s.half_extent)}});
    Object entry{
        {"map_id", id}, {"theme_id", meta.theme_id}, {"default_mode", meta.default_mode},
        {"smap_v2_path", binary}, {"metadata_json_path", review}, {"legacy_v1_path", legacy},
        {"crc64_v2", Hex64(crc)}, {"crc64_v1", LegacyCrc(out, id, legacy, baked.bytes)},
        {"flag_count", static_cast<int>(flags.size())},
        {"static_count", static_cast<int>(scene.statics.size())},
        {"building_count", static_cast<int>(scene.buildings.size())},
        {"flags", std::move(flags)}, {"spawns", std::move(spawns)}
    };
    for (auto key : {"name_zh", "name_en", "description_zh", "description_en"})
        entry.emplace(key, Text(source.at(key), key));
    package.files.emplace(binary, std::move(baked.bytes));
    package.text(review, baked.metadata);
    return entry;
}

void PackMaps(const Path& dir, const Path& out, const Names& modes, Package& package) {
    const auto index = json::Read(dir / "index.json");
    const auto& defaultId = Id(index, "default_map_id");
    Names ids;
    Array entries;
    Require(index.at("maps").as<Array>("maps").size() >= 2, "expected at least 2 maps");
    for (const auto& item : index.at("maps").as<Array>("maps")) {
        const auto& id = Text(item, "map_id");
        CheckId(id, "map_id");
        Require(ids.insert(id).second, "duplicate map " + id);
        try {
            entries.emplace_back(PackMap(dir / id, out, id, modes, package));
        } catch (const std::invalid_argument& e) {
            throw std::invalid_argument(id + ": " + e.what());
        }
    }
    Require(ids.contains(defaultId), "unknown default_map_id: " + defaultId);
    package.catalog("maps_manifest.json", Object{
        {"format", "MAPS_MANIFEST v1"}, {"default_map_id", defaultId}, {"maps", std::move(entries)}
    });
}
} // namespace

void PackContent(const Path& content, const Path& out, const PackOptions& options) {
    const auto start = std::chrono::steady_clock::now();
    Package package(options);
    const int weaponCount = PackWeapons(content / "weapons", package);
    const auto modes = PackModes(content / "modes", package);
    PackFactions(content / "factions", weaponCount, package);
    PackLoadout(content, "gadgets", "GADGETS_CATALOG v1", kGadgets, package);
    PackLoadout(content, "perks", "PERKS_CATALOG v1", kPerks, package);
    PackMaps(content / "maps", out, modes, package);

    // 默认保留现成的动画，连修改时间也不动。显式刷新只更新七动作包，旧版五动作包始终保留。
    constexpr auto anim = "bf_tactical.simanim";
    if (options.with_anim || !std::filesystem::exists(out / anim))
        package.files.emplace(anim, EncodeSimAnim(MakeTacticalSource()));

    // 若输出路径被链接到别的文件，直接覆盖可能误伤旧资产，所以落盘前统一检查。
    Require(!std::filesystem::is_symlink(out / "maps"), "maps must not be a symbolic link");
    std::filesystem::create_directories(out / "maps");
    Require(!std::filesystem::equivalent(out, out / "maps"), "maps must not redirect to legacy directory");
    for (const auto& entry : package.files) {
        const auto file = out / entry.first;
        Require(!std::filesystem::is_symlink(file) && (!std::filesystem::exists(file) ||
                (std::filesystem::is_regular_file(file) && std::filesystem::hard_link_count(file) == 1)),
                "unsafe output path: " + file.string());
    }
    std::size_t total = 0;
    for (const auto& [name, bytes] : package.files) {
        WriteBinary(out / name, bytes);
        // 只数这次写入的二进制文件，包含各自的文件头。沿用的旧文件不计入。
        if (options.stats && name.extension() != ".json") total += bytes.size();
    }
    if (options.stats) {
        const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - start;
        package.table << "total_binary_bytes=" << total << " elapsed_ms="
                      << std::fixed << std::setprecision(3) << elapsed.count() << '\n';
        *options.stats << package.table.str();
    }
}
} // namespace bf::baker
