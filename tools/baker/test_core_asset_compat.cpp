#include "binary.hpp"
#include "map_data.hpp"
#include "sim/sim_anim_library.hpp"
#include "sim/weapon_catalog.hpp"
#include "binary_writer.hpp"
#include "mini_json.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
// 这个程序直接编译核心的三个解码器。独立于写入器读文件，能发现两边对字段顺序的理解是否一致。
// 测试只修改内存副本，磁盘上的资产始终以只读方式打开。
std::vector<std::byte> Read(const std::filesystem::path& path) {
    // ate 让文件打开时停在末尾，tellg 得到总长度。空文件不能用 back() 取最后一字节。
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) throw std::runtime_error("open " + path.string());
    const auto size = in.tellg();
    if (size <= 0) throw std::runtime_error("empty file or invalid size: " + path.string());
    std::vector<std::byte> data(static_cast<std::size_t>(size));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(data.data()), size);
    if (!in) throw std::runtime_error("read " + path.string());
    return data;
}

// 故意改坏某个字段后重新计算 CRC，保证测试真正走到字段检查。
void RefreshCrc(std::vector<std::byte>& bytes) {
    const auto crc = sim::Crc64(std::span<const std::byte>(bytes).subspan(16));
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[8 + i] = std::byte((crc >> (8 * i)) & 0xff);
    }
}

// 用解码后的字段逐个拼回负载。即使核心返回成功，漏掉角度、某个凸包顶点或最后一个出生点也能查出。
void CheckMapPayload(const sim::MapData& map, std::span<const std::byte> payload) {
    using namespace bf::baker;
    Bytes data;
    auto vector = [&](sim::Vec3 v) { PutVec(data, {v.x, v.y, v.z}); };
    auto geometry = [&](const sim::MapGeometry& g) {
        Put(data, g.vertex_count ? 1 : 0, 1);
        vector(g.box.center);
        if (g.vertex_count) {
            Put(data, g.vertex_count, 1);
            for (unsigned i = 0; i < g.vertex_count; ++i) vector(g.vertices[i]);
        } else {
            vector(g.box.half_extent);
            PutFloat(data, g.box.rotation_z_degrees);
        }
    };
    Put(data, map.geometry_count, 2);
    Put(data, map.building_count, 2);
    for (std::size_t i = 0; i < map.geometry_count; ++i) geometry(map.geometry[i]);
    for (std::size_t i = 0; i < map.building_count; ++i) {
        const auto& b = map.buildings[i];
        Put(data, b.piece_count, 1);
        Put(data, b.foundation_mask, 8);
        for (auto mask : b.support_mask) Put(data, mask, 8);
        for (unsigned j = 0; j < b.piece_count; ++j) geometry(b.pieces[j]);
    }
    if (map.format_version == 2) {
        auto text = [&](std::string_view name) {
            Put(data, name.size(), 1);
            data.insert(data.end(), name.begin(), name.end());
        };
        text(map.theme_id);
        text(map.default_mode);
        Put(data, map.flag_count, 1);
        for (unsigned i = 0; i < map.flag_count; ++i) {
            const auto& f = map.flags[i];
            text(f.name);
            vector(f.center);
            PutFloat(data, f.radius_m);
        }
        Put(data, map.spawn_zone_count, 1);
        for (unsigned i = 0; i < map.spawn_zone_count; ++i) {
            const auto& zone = map.spawn_zones[i];
            Put(data, zone.team, 1);
            vector(zone.center);
            vector(zone.half_extent);
        }
        Put(data, map.local_spawn_count, 1);
        for (unsigned i = 0; i < map.local_spawn_count; ++i) {
            Put(data, map.local_spawns[i].team, 1);
            vector(map.local_spawns[i].position);
        }
    }
    if (data.size() != payload.size() || std::memcmp(data.data(), payload.data(), data.size()) != 0)
        throw std::runtime_error("core SMAP round trip changed the payload");
}

using bf::baker::json::Value;

// v1 不带战术信息。v2 的数量和主题从本图的清单读，不把一张图的布局强加给另一张。
void CheckMap(const std::filesystem::path& file, const Value* entry = nullptr) {
    auto bytes = Read(file);
    sim::MapData map{};
    if (!sim::ParseMap(map, bytes) || map.format_version != (entry ? 2 : 1))
        throw std::runtime_error("actual core rejected " + file.string());
    CheckMapPayload(map, std::span(bytes).subspan(16));
    if (!entry) {
        if (map.crc64 != 0x1220a8a3b0313eacULL || map.building_count != 4 ||
            map.flag_count || map.spawn_zone_count || map.local_spawn_count)
            throw std::runtime_error("legacy SMAP changed");
    } else {
        auto str = [&](const char* key) { return entry->at(key).as<std::string>(key); };
        auto count = [&](const char* key) { return entry->at(key).as<std::int64_t>(key); };
        if (map.theme_id != str("theme_id") || map.default_mode != str("default_mode") ||
            map.flag_count < 1 || map.flag_count > 8 || map.flag_count != count("flag_count") ||
            map.building_count != count("building_count") || map.geometry_count != count("static_count"))
            throw std::runtime_error("unexpected SMAP v2 metadata: " + file.string());
        // 鹿特丹只读旧包的第 8 号出生点离矮墙仅 10 厘米。新包只把这个点的 X 从 -8 改成 -9。
        // 两个校验值分别锁住完整负载，重复烘焙测试另行要求新包必须使用修正值。
        if ((file.stem() == "rotterdam_greybox" && map.crc64 != 0x2f1fc20c9181052dULL &&
             map.crc64 != 0x237afe2fa043f232ULL) ||
            (file.stem() == "proving_ground" && map.crc64 != 0xc23fe94b129de74cULL))
            throw std::runtime_error("baseline SMAP v2 changed: " + file.string());
        if (file.stem() == "trench_outpost" && (map.flag_count != 4 || map.building_count != 3 ||
            map.spawn_zone_count != 2 || map.local_spawn_count != 16))
            throw std::runtime_error("incomplete Trench Outpost layout");
    }
    std::cout << "PASS: " << file.filename() << ", " << unsigned(map.flag_count) << " flags, "
              << unsigned(map.local_spawn_count) << " local spawns, lossless core decode\n";
    const bool hasPoints = map.local_spawn_count != 0;
    bytes.back() ^= std::byte{1};
    if (sim::ParseMap(map, bytes)) throw std::runtime_error("SMAP CRC mutation accepted");
    if (entry) {
        bytes.back() ^= std::byte{1};
        // 最后一个出生点的队号后面是 12 字节坐标。测试后还原原值，两队都可能排在末尾。
        if (hasPoints) {
            auto& team = bytes[bytes.size() - 13];
            const auto original = team;
            team = std::byte{2};
            RefreshCrc(bytes);
            if (sim::ParseMap(map, bytes)) throw std::runtime_error("invalid spawn team accepted");
            team = original;
        }
        bytes.push_back(std::byte{0});
        RefreshCrc(bytes);
        if (sim::ParseMap(map, bytes)) throw std::runtime_error("SMAP trailing byte accepted");
    }
}

// 从索引枚举，漏文件和多出的未登记地图都应报错。路径只能由合法编号生成。
void CheckMaps(const std::filesystem::path& dir) {
    const auto manifest = bf::baker::json::Read(dir / "maps_manifest.json");
    std::set<std::string> ids;
    for (const auto& entry : manifest.at("maps").as<Value::Array>("maps")) {
        const auto& id = entry.at("map_id").as<std::string>("map_id");
        const auto name = "maps/" + id + ".simmap";
        if (id.empty() || id.size() > 64 || id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != id.npos ||
            !ids.insert(id).second || entry.at("smap_v2_path").as<std::string>("smap_v2_path") != name)
            throw std::runtime_error("invalid map entry: " + id);
        CheckMap(dir / name, &entry);
    }
    if (ids.size() < 2 || !ids.contains(manifest.at("default_map_id").as<std::string>("default_map_id")))
        throw std::runtime_error("incomplete maps manifest");
    for (const auto& file : std::filesystem::directory_iterator(dir / "maps"))
        if (file.path().extension() == ".simmap" && !ids.contains(file.path().stem().string()))
            throw std::runtime_error("unlisted SMAP: " + file.path().string());
}

void CheckWeapons(const std::filesystem::path& file) {
    const sim::WeaponCatalog defaults;
    sim::WeaponCatalog catalog;
    auto bytes = Read(file);
    if (defaults.Count() != 4 || !catalog.Load(bytes) || catalog.Count() < 5 ||
        catalog.Crc64() != sim::ReadLittle(bytes, 8, 8) || &catalog.At(catalog.Count()) != &catalog.At(0))
        throw std::runtime_error("unexpected SWEP catalog: " + file.string());

    // 旧包的负载正好是前五条记录，扩容后只对这段重算旧校验值。另逐项核对核心实际读到的字节。
    constexpr auto stride = sizeof(sim::WeaponSpec);
    const auto count = catalog.Count();
    // 若核心误把 8 条读成前 5 条，单看前 5 条的校验值仍会成功。先确认整包都被读完。
    if (bytes.size() != 16 + count * stride)
        throw std::runtime_error("incomplete SWEP decode");
    if (sim::Crc64(std::span<const std::byte>(bytes).subspan(16, 5 * stride)) != 0x6c783bc110bb7144ULL)
        throw std::runtime_error("baseline SWEP records changed");
    if constexpr (std::endian::native == std::endian::little) {
        for (std::size_t i = 0; i < count; ++i)
            if (std::memcmp(&catalog.At(i), bytes.data() + 16 + i * stride, stride) != 0)
                throw std::runtime_error("lossy SWEP decode at " + std::to_string(i));
    }
    for (std::size_t i = 0; i < defaults.Count(); ++i) {
        if (std::memcmp(&defaults.At(i), &catalog.At(i), sizeof(sim::WeaponSpec)) != 0)
            throw std::runtime_error("legacy SWEP entry changed");
    }
    const auto lmg = catalog.At(4);
    if (std::strcmp(lmg.slug, "lmg_support") != 0 || !lmg.IsAutomatic() || lmg.CanBreach() ||
        lmg.IsExplosive() || lmg.ammo != 60 || lmg.muzzle_speed_mps != 720.0f || lmg.reload_ticks != 195)
        throw std::runtime_error("unexpected lmg_support values");

    // 无论坏在校验值还是最后一条记录，已加载的目录都应保持原样。
    const auto crc = catalog.Crc64();
    const auto original = catalog;
    const auto reject = [&](const auto& bad) {
        if (catalog.Load(bad) || catalog.Crc64() != crc || catalog.Count() != count)
            throw std::runtime_error("invalid SWEP accepted or catalog changed");
        for (std::size_t i = 0; i < count; ++i)
            if (std::memcmp(&catalog.At(i), &original.At(i), stride) != 0)
                throw std::runtime_error("rejected SWEP replaced an existing entry");
    };
    // 改动显示射速仍是合法数值，只能由 CRC 检出。
    const auto last = 16 + (count - 1) * stride;
    auto bad = bytes;
    bad[last + 12] ^= std::byte{1};
    reject(bad);
    // 编号、非法开关、容量、保留位、溅射半径、标识哈希、零填充逐一破坏。
    for (const auto offset : {0, 1, 2, 14, 35, 36, 63}) {
        bad = bytes;
        // 哈希字节本来就可能是 255，翻转一位能保证它一定变化。
        if (offset == 36) bad[last + offset] ^= std::byte{1};
        else bad[last + offset] = std::byte{255};
        RefreshCrc(bad);
        reject(bad);
    }
    std::cout << "PASS: " << count << " SWEP records, baseline 0..4 unchanged\n";
}

// 核心保留旧编号 Air=4，Count 仍为 5。七动作文件中 Air 排在 Slide、Vault 后面，
// 所以用动作名字查帧数，不能把文件中第几段直接当作运行时编号。
void CheckAnimation(const std::filesystem::path& file, bool legacy) {
    using sim::AnimId;
    sim::SimAnimLibrary anim;
    auto bytes = Read(file);
    if (!anim.Load(bytes)) throw std::runtime_error("actual core rejected " + file.string());

    // 烘焙器的 CrouchRun 在核心中叫 CrouchWalk。旧包只覆盖五个动作，额外两项保留内置姿势。
    if (anim.FrameCount(AnimId::Stand) != 1 || anim.FrameCount(AnimId::Run) != 24 ||
        anim.FrameCount(AnimId::Crouch) != 1 || anim.FrameCount(AnimId::CrouchWalk) != 36 ||
        anim.FrameCount(AnimId::Air) != 1 ||
        (!legacy && (anim.FrameCount(AnimId::Slide) != 24 || anim.FrameCount(AnimId::Vault) != 18)))
        throw std::runtime_error("unexpected frame counts in " + file.string());

    // 只改负载最后一位，保留头部原 CRC。两种动作包都必须拒绝这种损坏。
    bytes.back() ^= std::byte{1};
    if (anim.Load(bytes)) throw std::runtime_error("SANM CRC mutation accepted: " + file.string());
}
} // namespace

// 所有成品都交给当前核心实测。任何一项失败都返回非零退出码，让 CTest 指出出错的格式。
int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::runtime_error("expected cooked directory");
        const std::filesystem::path dir = argv[1];
        // 全新目录只有七动作包。只要看到旧文件之一，就按整套旧样本检验，避免漏检。
        const bool legacy = std::filesystem::exists(dir / "rotterdam_greybox.simmap") ||
                            std::filesystem::exists(dir / "rotterdam_greybox.json") ||
                            std::filesystem::exists(dir / "bf_tactical_legacy.simanim");
        if (legacy) CheckMap(dir / "rotterdam_greybox.simmap");
        CheckMaps(dir);
        CheckWeapons(dir / "weapons.simwep");
        CheckAnimation(dir / "bf_tactical.simanim", false);
        if (legacy) CheckAnimation(dir / "bf_tactical_legacy.simanim", true);
        std::cout << "PASS: actual core SMAP, SWEP and SANM decoders ("
                  << (legacy ? "7 and 5" : "7") << " actions), CRC rejection\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
