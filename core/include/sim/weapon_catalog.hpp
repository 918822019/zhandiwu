#pragma once

// ============================================================================
// 文件导读：主武器数值目录（WeaponCatalog）与 SWEP 记录封装
// ----------------------------------------------------------------------------
// 小白理解：集中存放所有主武器（如突击步枪、狙击枪、火箭筒、战壕霰弹枪）的射速、
//   弹速、伤害、换弹时间与破坏标志。开局前从 weapons.simwep 加载，保证全员一致。
// ============================================================================

#include "sim_ffi.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace sim {

inline constexpr std::size_t kMaxWeapons = SIM_MAX_WEAPONS;
inline constexpr std::uint8_t kWeaponFlagExplosive = SIM_WEAPON_FLAG_EXPLOSIVE;
inline constexpr std::uint8_t kWeaponFlagCanBreach = SIM_WEAPON_FLAG_CAN_BREACH;
inline constexpr std::uint8_t kWeaponFlagAutomatic = SIM_WEAPON_FLAG_AUTOMATIC;

// 直接复用 C 接口的字段，C++ 只增加三个读开关的方法，不增加任何存储空间。
struct WeaponSpec : SimWeaponInfo {
    [[nodiscard]] constexpr bool IsExplosive() const { return (flags & kWeaponFlagExplosive) != 0; }
    [[nodiscard]] constexpr bool CanBreach() const { return (flags & kWeaponFlagCanBreach) != 0; }
    [[nodiscard]] constexpr bool IsAutomatic() const { return (flags & kWeaponFlagAutomatic) != 0; }
};

// SWEP v1 每条记录正好 64 字节。编译时检查各段起点，避免接口改动悄悄挪动字段。
static_assert(std::is_standard_layout_v<WeaponSpec> && sizeof(WeaponSpec) == 64);
static_assert(offsetof(WeaponSpec, fire_interval_half_ticks) == 4);
static_assert(offsetof(WeaponSpec, muzzle_speed_mps) == 16);
static_assert(offsetof(WeaponSpec, slug_fnv1a_32) == 36 && offsetof(WeaponSpec, slug) == 40);

class WeaponCatalog {
public:
    WeaponCatalog();

    // 只在解析时借用输入。整包通过校验才替换原目录，失败时仍能使用原来的武器。
    [[nodiscard]] bool Load(std::span<const std::byte> bytes);
    [[nodiscard]] std::size_t Count() const { return count_; }
    // 目录至少有一项，越界时可以安全地读第 0 项。选枪前仍要用 Count() 检查编号。
    [[nodiscard]] const WeaponSpec& At(std::size_t id) const { return weapons_[id < count_ ? id : 0]; }
    [[nodiscard]] std::uint64_t Crc64() const { return crc64_; }

private:
    std::array<WeaponSpec, kMaxWeapons> weapons_{};
    std::size_t count_ = 0;
    std::uint64_t crc64_ = 0; // 0 表示尚未加载外部文件
};

} // namespace sim
