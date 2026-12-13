#pragma once

#include "crc64.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

namespace bf_format {

inline constexpr char kSwepMagic[] = "SWEP";
inline constexpr std::uint16_t kSwepVersionV1 = 1;
inline constexpr std::size_t kSwepRecordSize = 64;
inline constexpr std::size_t kMaxWeapons = 64;
inline constexpr std::size_t kSwepSlugSize = 24;
inline constexpr std::uint8_t kWeaponFlagExplosive = 1u;
inline constexpr std::uint8_t kWeaponFlagCanBreach = 2u;
inline constexpr std::uint8_t kWeaponFlagAutomatic = 4u;

// 记录中的数字按主机字节序保存。用下面的解码函数逐字段读取，文件起点无需对齐。
struct SwepRecord {
    std::uint8_t id, flags, ammo, damage;
    std::uint16_t fire_interval_half_ticks, recoil_q16, reload_ticks, raise_ticks, rpm_display, reserved0;
    float muzzle_speed_mps, drag, headshot_multiplier, limb_multiplier, splash_radius_m;
    std::uint32_t slug_fnv1a_32;
    char slug[kSwepSlugSize];
};
static_assert(std::is_trivially_copyable_v<SwepRecord> && sizeof(SwepRecord) == kSwepRecordSize);
static_assert(offsetof(SwepRecord, fire_interval_half_ticks) == 4 && offsetof(SwepRecord, muzzle_speed_mps) == 16);
static_assert(offsetof(SwepRecord, slug_fnv1a_32) == 36 && offsetof(SwepRecord, slug) == 40);

struct SwepPack {
    std::array<SwepRecord, kMaxWeapons> records{};
    std::size_t count = 0;
    std::uint64_t crc64 = 0;
};

// 字面量长度包含最后的零，算哈希时要减掉它。
template<std::size_t N>
constexpr std::uint32_t SlugHash(const char (&slug)[N]) noexcept {
    return Fnv1a32(slug, N - 1);
}

// 旧编号的固定值既供读取时核对，也供没有外部文件的世界初始化目录。
inline constexpr std::array<SwepRecord, 4> kLegacyWeapons{{
    {0, kWeaponFlagAutomatic, 30, 34, 12, 90, 120, 8, 600, 0,
      650.0f, 0.08f, 2.0f, 0.75f, 0.0f, SlugHash("assault_rifle"), "assault_rifle"},
    {1, 0, 5, 80, 144, 240, 150, 8, 50, 0,
      880.0f, 0.08f, 2.0f, 0.75f, 0.0f, SlugHash("bolt_sniper"), "bolt_sniper"},
    {2, kWeaponFlagAutomatic, 32, 25, 9, 55, 105, 8, 800, 0,
      420.0f, 0.08f, 2.0f, 0.75f, 0.0f, SlugHash("submachine_gun"), "submachine_gun"},
    {3, kWeaponFlagExplosive | kWeaponFlagCanBreach, 4, 60, 90, 160, 180, 8, 80, 0,
      85.0f, 0.02f, 2.0f, 0.75f, 3.0f, SlugHash("rocket_launcher"), "rocket_launcher"}
}};

namespace detail {

// 先检查 24 字节内确实有结束符，再按字符串使用，避免向后读到下一条记录。
inline bool ValidSlug(const SwepRecord& w) noexcept {
    if (w.slug[0] == '\0' || w.slug[sizeof(w.slug) - 1] != '\0') {
        return false;
    }
    std::size_t length = 0;
    for (const char c : w.slug) {
        if (c == '\0') {
            break;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
        ++length;
    }
    for (std::size_t i = length; i < sizeof(w.slug); ++i) {
        if (w.slug[i] != '\0') return false;
    }
    return Fnv1a32(w.slug, length) == w.slug_fnv1a_32;
}

// 已经检查过整包长度。按文件内偏移逐字段读小端数，不假设输入地址按 4 字节对齐。
inline bool DecodeWeapon(SwepRecord& w, std::span<const std::byte> bytes, std::size_t index) noexcept {
    const auto u16 = [&](std::size_t offset) { return std::uint16_t(ReadLittle(bytes, offset, 2)); };
    const auto f32 = [&](std::size_t offset) {
        return std::bit_cast<float>(std::uint32_t(ReadLittle(bytes, offset, 4)));
    };
    w.id = std::to_integer<std::uint8_t>(bytes[0]);
    w.flags = std::to_integer<std::uint8_t>(bytes[1]);
    w.ammo = std::to_integer<std::uint8_t>(bytes[2]);
    w.damage = std::to_integer<std::uint8_t>(bytes[3]);
    w.fire_interval_half_ticks = u16(4);
    w.recoil_q16 = u16(6);
    w.reload_ticks = u16(8);
    w.raise_ticks = u16(10);
    w.rpm_display = u16(12);
    w.reserved0 = u16(14);
    w.muzzle_speed_mps = f32(16);
    w.drag = f32(20);
    w.headshot_multiplier = f32(24);
    w.limb_multiplier = f32(28);
    w.splash_radius_m = f32(32);
    w.slug_fnv1a_32 = std::uint32_t(ReadLittle(bytes, 36, 4));
    std::memcpy(w.slug, bytes.data() + 40, sizeof(w.slug));

    constexpr unsigned known_flags = kWeaponFlagExplosive | kWeaponFlagCanBreach | kWeaponFlagAutomatic;
    if (w.id != index || (w.flags & ~known_flags) != 0 || w.reserved0 != 0 ||
        w.ammo == 0 || w.ammo > 250 || w.damage == 0 ||
        w.fire_interval_half_ticks < 2 || w.fire_interval_half_ticks > 600 ||
        w.recoil_q16 > 2048 || w.reload_ticks == 0 || w.reload_ticks > 600 || w.raise_ticks > 60 ||
        !ValidSlug(w)) {
        return false;
    }
    // 同时要求大于等于下界且小于等于上界，能一并拒绝无穷大和 NaN（无效浮点数）。
    return w.muzzle_speed_mps >= 1.0f && w.muzzle_speed_mps <= 2000.0f &&
           w.drag >= 0.0f && w.drag <= 2.0f &&
           w.headshot_multiplier >= 1.0f && w.headshot_multiplier <= 5.0f &&
           w.limb_multiplier >= 0.1f && w.limb_multiplier <= 2.0f &&
           w.splash_radius_m >= 0.0f && w.splash_radius_m <= 25.0f &&
           ((w.flags & kWeaponFlagExplosive) != 0 || w.splash_radius_m == 0.0f);
}

// 和烘焙器核对同一组旧字段，防止旧编号在加载新包后改变含义。
inline bool MatchesLegacy(const SwepRecord& w, const SwepRecord& original) noexcept {
    return std::strcmp(w.slug, original.slug) == 0 && w.flags == original.flags &&
           w.ammo == original.ammo && w.damage == original.damage &&
           w.fire_interval_half_ticks == original.fire_interval_half_ticks &&
           w.recoil_q16 == original.recoil_q16 && w.reload_ticks == original.reload_ticks &&
           w.muzzle_speed_mps == original.muzzle_speed_mps && w.drag == original.drag &&
           w.splash_radius_m == original.splash_radius_m;
}

} // namespace detail

// 先限制整包大小，再按头里的条数核对正文长度。最后一条也通过后才替换调用方的目录。
inline bool ParseSwep(std::span<const std::byte> bytes, SwepPack& out) noexcept {
    AssetHeader header;
    std::span<const std::byte> payload;
    if (bytes.size() > kAssetHeaderSize + kMaxWeapons * kSwepRecordSize ||
        !ParseAndVerifyHeader(bytes, kSwepMagic, header, payload) ||
        header.version != kSwepVersionV1 || header.field == 0 || header.field > kMaxWeapons ||
        payload.size() != header.field * kSwepRecordSize) {
        return false;
    }

    SwepPack parsed{};
    parsed.count = header.field;
    parsed.crc64 = header.crc64;
    for (std::size_t i = 0; i < parsed.count; ++i) {
        const auto row = payload.subspan(i * kSwepRecordSize, kSwepRecordSize);
        auto& record = parsed.records[i];
        if (!detail::DecodeWeapon(record, row, i) ||
            (i < kLegacyWeapons.size() && !detail::MatchesLegacy(record, kLegacyWeapons[i]))) {
            return false;
        }
    }
    out = parsed;
    return true;
}

} // namespace bf_format
