#include "binary.hpp"
#include "map_data.hpp"
#include "bf_format/smap_format.hpp"

#include <bit>

namespace sim {
namespace {

// 核心和查看器仍用原来的结构体。编译时核对各张表的容量，避免接收端装不下共享格式允许的数据。
static_assert(kMaxMapStaticGeometry == bf_format::kMaxStaticGeometry && kMaxBuildings == bf_format::kMaxBuildings);
static_assert(kMaxBuildingPieces == bf_format::kMaxBuildingPieces && kMaxHullVertices == bf_format::kMaxHullVertices);
static_assert(SIM_MAX_FLAGS == bf_format::kMaxFlags && kMaxPlayers == bf_format::kMaxSpawnPoints);
static_assert(MapMetadata{}.spawn_zones.size() == bf_format::kMaxSpawnZones);
static_assert(sizeof(MapFlag::name) == bf_format::kMaxNameLen + 1);
static_assert(sizeof(MapMetadata::theme_id) == bf_format::kMaxIdLen + 1 &&
              sizeof(MapMetadata::default_mode) == bf_format::kMaxIdLen + 1);

// 内置练习地图不是从文件加载，也需要和联机另一端核对。这里按盒子地图的负载顺序逐字段计算 CRC，避开 C++ 结构体填充字节。
std::uint64_t FingerprintBoxes(const MapData& map) {
    std::uint64_t crc = 0;
    const auto add = [&](std::uint64_t value, std::size_t size) {
        for (std::size_t index = 0; index < size; ++index) {
            crc = AddCrc64Byte(crc, std::uint8_t(value >> (8 * index)));
        }
    };
    const auto box = [&](const SceneBox& part) {
        add(0, 1);
        for (const float f : {part.center.x, part.center.y, part.center.z,
                             part.half_extent.x, part.half_extent.y, part.half_extent.z,
                             part.rotation_z_degrees}) {
            add(std::bit_cast<std::uint32_t>(f), 4);
        }
    };
    add(map.geometry_count, 2);
    add(map.building_count, 2);
    for (std::size_t index = 0; index < map.geometry_count; ++index) {
        box(map.geometry[index].box);
    }
    for (std::size_t index = 0; index < map.building_count; ++index) {
        const auto& building = map.buildings[index];
        add(building.piece_count, 1);
        add(building.foundation_mask, 8);
        for (const auto mask : building.support_mask) {
            add(mask, 8);
        }
        for (std::size_t piece = 0; piece < building.piece_count; ++piece) {
            box(building.pieces[piece].box);
        }
    }
    return crc;
}

} // namespace

// 烘焙、载入和运行时都沿同一张支撑表判断哪些构件仍连着地基。
std::uint64_t SupportedMask(std::uint64_t candidates, std::uint64_t foundation_mask,
                            const std::array<std::uint64_t, kMaxBuildingPieces>& support_mask) {
    return bf_format::SupportedMask(candidates, foundation_mask, support_mask);
}

// 不提供外部文件时选内置地图。course 打开才加入台阶、斜坡、墙与可破坏门楼；水平地面由 SimWorld 单独创建。
void SetDefaultMap(MapData& map, bool course) {
    if (course) {
        for (const auto& box : kTestScene) {
            map.geometry[map.geometry_count++].box = box;
        }
        map.building_count = 1;
        auto& gate = map.buildings[0];
        gate.piece_count = std::uint8_t(kTestGatehouse.size());
        gate.foundation_mask = 0x3;
        gate.support_mask[0] = gate.support_mask[1] = 0x4;
        gate.support_mask[2] = PieceMask(gate.piece_count) & ~UINT64_C(0x7);
        for (std::size_t i = 0; i < kTestGatehouse.size(); ++i) {
            gate.pieces[i].box = kTestGatehouse[i];
        }
    }
    map.crc64 = FingerprintBoxes(map);
}

// 共享读取器直接填入现有数组，保留核心和查看器一直使用的入口。
bool ParseMap(MapData& map, std::span<const std::byte> bytes) {
    return bf_format::ParseSmap(bytes, map);
}

} // namespace sim
