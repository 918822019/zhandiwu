#pragma once

#include "crc64.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <type_traits>

namespace bf_format {

// 两版地图的几何数据完全相同。v2 在末尾加上主题、模式、旗点和出生位置。
inline constexpr char kSmapMagic[] = "SMAP";
inline constexpr std::uint16_t kSmapVersionV1 = 1;
inline constexpr std::uint16_t kSmapVersionV2 = 2;
inline constexpr std::size_t kMaxStaticGeometry = 128;
inline constexpr std::size_t kMaxBuildings = 16;
inline constexpr std::size_t kMaxBuildingPieces = 64;
inline constexpr std::size_t kMaxHullVertices = 32;
inline constexpr std::size_t kMaxFlags = 8;
inline constexpr std::size_t kMaxSpawnZones = 16;
inline constexpr std::size_t kMaxSpawnPoints = 64;
inline constexpr std::size_t kMaxNameLen = 16;
inline constexpr std::size_t kMaxIdLen = 64;
inline constexpr float kSmapCoordinateLimit = 100000.0f;
inline constexpr float kSmapMinHalfExtent = 0.001f;

// 下列结构保存解码结果，坐标单位为米，Y 轴朝上。文件里每个字段的宽度由读取器决定。
struct Vec3 {
    float x, y, z;
};

struct BoxGeometry {
    Vec3 center;
    Vec3 half_extent;
    float rotation_z_degrees;
};

struct SmapGeometry {
    BoxGeometry box;
    std::array<Vec3, kMaxHullVertices> vertices;
    // 0 表示盒子。凸包沿用 box.center，顶点是相对于中心的偏移。
    std::uint8_t vertex_count;
};

struct SmapBuilding {
    std::array<SmapGeometry, kMaxBuildingPieces> pieces;
    // 第 i 行的第 j 位为 1 表示构件 i 支撑构件 j。地基位图标出直接接地的构件。
    std::array<std::uint64_t, kMaxBuildingPieces> support_mask;
    std::uint64_t foundation_mask;
    std::uint8_t piece_count;
};

struct SmapFlag {
    char name[kMaxNameLen + 1]; // 比文件多留一个字节，放字符串结尾的零。
    Vec3 center;
    float radius_m;
};

struct SmapSpawnZone {
    std::uint8_t team;
    Vec3 center;
    Vec3 half_extent;
};

struct SmapSpawnPoint {
    std::uint8_t team;
    Vec3 position;
};

// 只读每张表的前 count 项。由调用方提供这块空间，解析时无需再分配一份大数组。
struct SmapData {
    std::uint16_t format_version;
    std::uint64_t crc64;
    std::array<SmapGeometry, kMaxStaticGeometry> geometry;
    std::array<SmapBuilding, kMaxBuildings> buildings;
    std::size_t geometry_count, building_count;
    char theme_id[kMaxIdLen + 1];
    char default_mode[kMaxIdLen + 1];
    std::array<SmapFlag, kMaxFlags> flags;
    std::uint8_t flag_count;
    std::array<SmapSpawnZone, kMaxSpawnZones> spawn_zones;
    std::uint8_t spawn_zone_count;
    std::array<SmapSpawnPoint, kMaxSpawnPoints> local_spawns;
    std::uint8_t local_spawn_count;
};
static_assert(std::is_standard_layout_v<SmapData> && std::is_trivial_v<SmapData>);

// 例如 3 个构件用最低 3 位表示。最多 64 个，单独处理这个边界可避免左移 64 位。
inline constexpr std::uint64_t PieceMask(std::size_t count) noexcept {
    return count >= kMaxBuildingPieces ? UINT64_MAX : (UINT64_C(1) << count) - 1;
}

// 把支撑关系看作有向图。广度优先搜索（BFS）从现存地基出发，一次向外扩展一层。
// 例如柱子支撑横梁、横梁支撑顶板，拆除唯一的柱子后，横梁和顶板都会失去通向地基的路径。
inline constexpr std::uint64_t SupportedMask(std::uint64_t candidates, std::uint64_t foundation_mask,
                                             const std::array<std::uint64_t, kMaxBuildingPieces>& support_mask) noexcept {
    std::uint64_t reachable = candidates & foundation_mask;
    std::uint64_t frontier = reachable;
    while (frontier != 0) {
        // frontier 是本层，next 汇总它直接支撑的所有块。每次找出最低的 1，再清掉这一位。
        std::uint64_t next = 0;
        for (auto remaining = frontier; remaining != 0; remaining &= remaining - 1) {
            next |= support_mask[std::size_t(std::countr_zero(remaining))];
        }
        // 只留下仍存在且没访问过的块。即使两块互相支撑，也只会各检查一次。
        frontier = next & candidates & ~reachable;
        reachable |= frontier;
    }
    return reachable;
}

namespace detail {

// 先限制文件大小再算校验值。最大的几何是一个写满顶点的凸包，向量占 3 × 4 字节。
inline constexpr std::size_t kMaxGeometryBytes = 14 + kMaxHullVertices * 12;
inline constexpr std::size_t kMaxV1Bytes = kAssetHeaderSize + 4 + kMaxStaticGeometry * kMaxGeometryBytes +
    kMaxBuildings * (1 + 8 + kMaxBuildingPieces * (8 + kMaxGeometryBytes));
inline constexpr std::size_t kMaxTailBytes = 2 * (1 + kMaxIdLen) + 3 +
    kMaxFlags * (1 + kMaxNameLen + 12 + 4) + kMaxSpawnZones * (1 + 12 + 12) + kMaxSpawnPoints * (1 + 12);

// 旗点名可以是 A、B，也可以是中文。逐个字符检查 UTF-8，防止名称中途截断或混入非法字节。
inline bool ValidFlagName(std::span<const char> name) noexcept {
    for (std::size_t i = 0; i < name.size();) {
        const auto first = static_cast<unsigned char>(name[i++]);
        if (first < 0x80) continue;
        if (first < 0xc2 || first > 0xf4) return false;
        // 首字节决定后面还要跟几个字节。后续字节都应以二进制 10 开头。
        const std::size_t extra = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        if (name.size() - i < extra) return false;
        const auto second = static_cast<unsigned char>(name[i]);
        // 排除过长编码、UTF-16 代理区和超过 U+10FFFF 的字符。
        if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
            (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90)) return false;
        for (std::size_t j = 0; j < extra; ++j) {
            if ((static_cast<unsigned char>(name[i++]) & 0xc0) != 0x80) return false;
        }
    }
    return true;
}

// 按文件约定的顺序移动读取位置。每次读取先检查剩余长度，越界或出现无效坐标后保留失败标记。
class SmapReader {
public:
    // 读取器只借用地图字节，整个解析过程中原始缓冲区都需要存在。
    explicit SmapReader(std::span<const std::byte> data) noexcept : data_(data) {}

    // size 是当前字段占的字节数。失败时返回零并留下 valid_=false，调用者不能把读到的零单独视为成功。
    std::uint64_t Read(std::size_t size) noexcept {
        if (size > data_.size() - offset_) {
            valid_ = false;
            return 0;
        }
        const auto value = ReadLittle(data_, offset_, size);
        offset_ += size;
        return value;
    }

    // 读取 4 个原始字节，再按浮点的位模式解释，保留小数和符号。非法数或绝对值超过上限都会把整个读取器标为无效。
    float Float(float limit = kSmapCoordinateLimit) noexcept {
        const float value = std::bit_cast<float>(std::uint32_t(Read(4)));
        valid_ = valid_ && std::isfinite(value) && std::abs(value) <= limit;
        return value;
    }
    // 按 X、Y、Z 连读三个浮点数。任一分量读坏都会留下错误标志。
    void Vector(auto& out) noexcept { out = {Float(), Float(), Float()}; }

    // 首字节只数正文。文件不写结尾的零，所以缓冲区必须比正文至少多一字节。
    bool Text(std::span<char> output) noexcept {
        const auto length = std::size_t(Read(1));
        if (length == 0 || length >= output.size()) {
            return false;
        }
        for (std::size_t i = 0; i < length; ++i) {
            const auto c = Read(1);
            if (c < 32 || c == 127) {
                return false;
            }
            output[i] = char(c);
        }
        output[length] = '\0';
        return valid_;
    }

    // 主题和模式用小写英文标识。旗点用显示名称（如 A、B、C），不受小写限制。
    bool Identifier(std::span<char> output) noexcept {
        if (!Text(output)) return false;
        for (char c : output) {
            if (c == '\0') break;
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
                return false;
            }
        }
        return true;
    }

    // 回答到目前为止是否读错。中途得到真时，后面仍可能有字节没读。
    bool Valid() const noexcept { return valid_; }
    // 读取有效且恰好抵达末尾才算完整，多余的尾部数据也会导致地图校验失败。
    bool Finished() const noexcept { return valid_ && offset_ == data_.size(); }

private:
    std::span<const std::byte> data_;
    std::size_t offset_ = 0;
    bool valid_ = true;
};

// 先解码形状标签，再决定后面要读取多少字节。盒子要求三个半尺寸都有效，凸包要求有 4 至 32 个局部顶点。
inline bool ReadGeometry(SmapReader& reader, auto& geometry) noexcept {
    const auto tag = reader.Read(1);
    reader.Vector(geometry.box.center);
    if (tag == 0) {
        auto& extent = geometry.box.half_extent;
        reader.Vector(extent);
        geometry.box.rotation_z_degrees = reader.Float();
        return reader.Valid() && extent.x >= kSmapMinHalfExtent &&
               extent.y >= kSmapMinHalfExtent && extent.z >= kSmapMinHalfExtent;
    }
    if (tag != 1) {
        return false;
    }
    const auto count = reader.Read(1);
    if (count < 4 || count > geometry.vertices.size()) {
        return false;
    }
    geometry.vertex_count = std::uint8_t(count);
    for (std::size_t vertex = 0; vertex < count; ++vertex) {
        reader.Vector(geometry.vertices[vertex]);
    }
    return reader.Valid();
}

// v2 尾块没有单独的头或校验值，沿用读完几何的同一个读取器。每张表先核对容量再按下标写入。
inline bool ReadMetadata(SmapReader& reader, auto& map) noexcept {
    if (!reader.Identifier(map.theme_id) || !reader.Identifier(map.default_mode)) {
        return false;
    }
    map.flag_count = std::uint8_t(reader.Read(1));
    if (map.flag_count > map.flags.size()) {
        return false;
    }
    for (std::size_t i = 0; i < map.flag_count; ++i) {
        auto& flag = map.flags[i];
        if (!reader.Text(flag.name) || !ValidFlagName({flag.name, std::strlen(flag.name)})) {
            return false;
        }
        reader.Vector(flag.center);
        // 坐标有场景范围限制，半径只要求是有限的正数。
        flag.radius_m = reader.Float((std::numeric_limits<float>::max)());
        if (!reader.Valid() || flag.radius_m <= 0.0f) {
            return false;
        }
    }
    map.spawn_zone_count = std::uint8_t(reader.Read(1));
    if (map.spawn_zone_count > map.spawn_zones.size()) {
        return false;
    }
    for (std::size_t i = 0; i < map.spawn_zone_count; ++i) {
        auto& zone = map.spawn_zones[i];
        zone.team = std::uint8_t(reader.Read(1));
        reader.Vector(zone.center);
        reader.Vector(zone.half_extent);
        const auto& h = zone.half_extent;
        if (!reader.Valid() || zone.team > 1 || h.x <= 0.0f || h.y <= 0.0f || h.z <= 0.0f) {
            return false;
        }
    }
    map.local_spawn_count = std::uint8_t(reader.Read(1));
    if (map.local_spawn_count > map.local_spawns.size()) {
        return false;
    }
    for (std::size_t i = 0; i < map.local_spawn_count; ++i) {
        auto& point = map.local_spawns[i];
        point.team = std::uint8_t(reader.Read(1));
        reader.Vector(point.position);
        if (!reader.Valid() || point.team > 1) {
            return false;
        }
    }
    return reader.Valid();
}

} // namespace detail

// 旧版核心的地图有同名字段，但使用自己的坐标类型。直接填入它的数组，避免在栈上复制近半兆的地图。
// 解析失败时可能已填入部分字段，只有返回 true 才能使用结果。
template<class Map>
[[nodiscard]] inline bool ParseSmap(std::span<const std::byte> bytes, Map& map) noexcept {
    AssetHeader header;
    std::span<const std::byte> payload;
    if (bytes.size() < kAssetHeaderSize + 4 || bytes.size() > detail::kMaxV1Bytes + detail::kMaxTailBytes ||
        !ParseAndVerifyHeader(bytes, kSmapMagic, header, payload) || header.field != 0 ||
        (header.version != kSmapVersionV1 && header.version != kSmapVersionV2) ||
        (header.version == kSmapVersionV1 && bytes.size() > detail::kMaxV1Bytes)) {
        return false;
    }

    map.crc64 = header.crc64;
    map.format_version = header.version;
    detail::SmapReader reader(payload);
    map.geometry_count = std::size_t(reader.Read(2));
    map.building_count = std::size_t(reader.Read(2));
    if (map.geometry_count > map.geometry.size() || map.building_count > map.buildings.size()) {
        return false;
    }

    // 每次重用同一块内存时，要清掉原先的凸包顶点和 v2 尾块，尤其是接下来读的是 v1 时。
    map.geometry.fill({});
    map.buildings.fill({});
    std::memset(map.theme_id, 0, sizeof(map.theme_id));
    std::memset(map.default_mode, 0, sizeof(map.default_mode));
    map.flags.fill({});
    map.spawn_zones.fill({});
    map.local_spawns.fill({});
    map.flag_count = map.spawn_zone_count = map.local_spawn_count = 0;

    for (std::size_t i = 0; i < map.geometry_count; ++i) {
        if (!detail::ReadGeometry(reader, map.geometry[i])) {
            return false;
        }
    }
    for (std::size_t i = 0; i < map.building_count; ++i) {
        auto& building = map.buildings[i];
        building.piece_count = std::uint8_t(reader.Read(1));
        if (building.piece_count == 0 || building.piece_count > building.pieces.size()) {
            return false;
        }
        // 每栋楼允许的位数由构件总数决定。后面逐项检查所有 64 个支撑位图，包括要求未用部件的条目全为零。
        const auto playable = PieceMask(building.piece_count);
        building.foundation_mask = reader.Read(8);
        if (building.foundation_mask == 0 || (building.foundation_mask & ~playable) != 0) {
            return false;
        }
        for (std::size_t part = 0; part < kMaxBuildingPieces; ++part) {
            const auto support = reader.Read(8);
            if ((support & ~playable) != 0 || (part >= building.piece_count && support != 0)) {
                return false;
            }
            building.support_mask[part] = support;
        }
        if (SupportedMask(playable, building.foundation_mask, building.support_mask) != playable) {
            return false;
        }
        for (std::size_t piece = 0; piece < building.piece_count; ++piece) {
            if (!detail::ReadGeometry(reader, building.pieces[piece])) {
                return false;
            }
        }
    }
    // 两版共用上面的几何检查。v1 到此结束，v2 还必须读完战术信息。
    if (header.version == kSmapVersionV2 && !detail::ReadMetadata(reader, map)) {
        return false;
    }
    return reader.Finished();
}

[[nodiscard]] inline bool ParseSmap(std::span<const std::byte> bytes, SmapData& map) noexcept {
    return ParseSmap<SmapData>(bytes, map);
}

// 支持直接从外部字节缓冲区读取，避免复制整份文件。空指针即便声称有数据也拒绝。
[[nodiscard]] inline bool ParseSmap(const void* data, std::size_t size, SmapData& map) noexcept {
    return data != nullptr && ParseSmap({static_cast<const std::byte*>(data), size}, map);
}

} // namespace bf_format
