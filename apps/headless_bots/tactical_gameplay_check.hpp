#pragma once

#include "sim/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace tactical_check {

// 各战术验收子模块共用的辅助断言、位比较与内存地图构造入口。
// 所有无窗口战术验收均在 AllocationWindow 下运行，确保稳态步进与回滚重演零堆分配。
bool Report(const char* label, bool pass);
bool Bits(sim::Vec3 a, sim::Vec3 b);
void StampMapCrc(std::span<std::byte> bytes);
std::array<std::byte, 49> VaultMap();

// 由独立编译单元分别实现的专项战术验收入口。
// 覆盖距离衰减、建筑倒塌伤害、火箭溅射与机器人 AI 寻路。
bool TacticalDamageCheck();
bool ImpactAndBotChecks();
// 覆盖 128 步预测环重演、被动技能与四类战术道具。
bool FullPredictionRingCheck();
bool LoadoutPerksCheck();
bool ArmorCheck();
bool MedkitCheck();
bool AmmoCrateCheck();
bool FragGrenadeCheck();
bool SmokeGrenadeCheck();

// 汇总并运行全部战术玩法验收用例。
int Verify();

} // namespace tactical_check
