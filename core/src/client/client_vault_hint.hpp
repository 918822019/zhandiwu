// 客户端用地图上的障碍物判断何时向玩家显示翻越提示。
#pragma once

#include "sim/sim_map.hpp"

#include <cstddef>
#include <span>
#include <vector>

namespace sim {

// HUD 查询只回答当前是否适合显示翻越提示。它借用本机预测状态与建筑位图，
// 不会改变人物位置或动作进度。真正的翻越由 CharacterLocomotion::BeginVault 裁定。
class ClientVaultHint {
public:
    // 创建时读一次地图，记下每个障碍物的形状和位置。传入空数据时使用内置练习场。
    explicit ClientVaultHint(std::span<const std::byte> map);
    ~ClientVaultHint();
    ClientVaultHint(const ClientVaultHint&) = delete;
    ClientVaultHint& operator=(const ClientVaultHint&) = delete;

    // 先确认角色脚下有支撑、前方有高度合适的矮墙，再检查翻越途中是否有足够的空间让角色蹲身通过。
    // 建筑位图的每一位都对应一块构件。每次查询都要传入最新位图，以免把已消失的墙算进去。
    [[nodiscard]] bool CanVault(const CharacterState& state, const BuildingMasks& masks) const;

private:
    // 形状在加载时建好。只在实现文件里展开 Obstacle，使这里无需包含 Jolt 头文件。
    struct Obstacle;
    std::vector<Obstacle> obstacles_;
};

} // namespace sim
