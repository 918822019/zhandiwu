// ============================================================================
// 文件导读：主武器数值目录（WeaponCatalog）的加载与兜底实现
// ----------------------------------------------------------------------------
// 作用：把离线烘焙出来的 weapons.simwep 二进制包解析成核心战斗系统可读的
//       WeaponSpec 数组，并记录 CRC64 供联机双方核对武器版本。
//       若尚未加载外部文件（例如早期单元测试），则自动兜底使用内置 4 把老武器。
// ============================================================================
#include "sim/weapon_catalog.hpp"
#include "bf_format/swep_format.hpp"

#include <bit>

namespace sim {

// 编译期守卫：保证核心层与共享文件格式层的上限、标志位和兜底武器数量完全一致。
// 后面使用 std::bit_cast 复制已解码的结构体，不直接强转未校验的原始文件字节。
static_assert(kMaxWeapons == bf_format::kMaxWeapons);
static_assert(kWeaponFlagExplosive == bf_format::kWeaponFlagExplosive &&
              kWeaponFlagCanBreach == bf_format::kWeaponFlagCanBreach &&
              kWeaponFlagAutomatic == bf_format::kWeaponFlagAutomatic);
static_assert(bf_format::kLegacyWeapons.size() == SIM_WEAPON_ROCKET + 1);

// 默认构造：未加载外部 weapons.simwep 时填入最初的 4 把武器（步枪/狙/冲锋/火箭筒），CRC64 为 0。
WeaponCatalog::WeaponCatalog() : count_(bf_format::kLegacyWeapons.size()) {
    for (std::size_t i = 0; i < count_; ++i) {
        weapons_[i] = std::bit_cast<WeaponSpec>(bf_format::kLegacyWeapons[i]);
    }
}

// 从内存字节流解析 SWEP v1 武器包。只有整包解析且校验通过后才整体替换，坏文件不会破坏现有目录。
bool WeaponCatalog::Load(std::span<const std::byte> bytes) {
    bf_format::SwepPack pack;
    if (!bf_format::ParseSwep(bytes, pack)) return false;

    weapons_ = std::bit_cast<decltype(weapons_)>(pack.records);
    count_ = pack.count;
    crc64_ = pack.crc64;
    return true;
}

} // namespace sim
