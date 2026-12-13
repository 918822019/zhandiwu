#pragma once

// ============================================================================
// 文件导读：客户端预测与回滚对账器（ClientPredictor）
// ----------------------------------------------------------------------------
// 小白理解：按下 W 后不等服务器回包，本机先用 SimWorld 往前算一步并记入 128 格
//   环形历史；等服务器确认旧帧后，如果算歪了就回档到那一帧并把后续按键重演一遍。
// ============================================================================

#include "sim/sim_world.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace sim {

/// 核心区 · 管理单个预测世界的历史、权威对账和重演。
// 按键发生时，本机立刻用同一套移动规则先算结果。服务端稍后给出确认帧，预测器才知道当时的结果是否需要纠正。
class ClientPredictor {
public:
    static constexpr std::size_t kHistorySize = kPredictionRingSize;

    // 返回值区分三种结果。未接受的确认不参与对账，接受且吻合的确认无需回档，接受且偏差触发回档时才填写重演步数。
    struct Reconciliation {
        bool accepted = false;
        bool rolled_back = false;
        std::size_t replayed_ticks = 0;
        float position_error_squared = 0.0f;
        bool building_mask_changed = false;
    };

    // 同时记下碰撞环境。例如权威结果里一堵墙已倒塌，用旧墙体重演仍会算错位置。
    struct PredictedFrame {
        CharacterState character{};
        BuildingMasks building_masks{};
    };
    // inputs 和 frames 用同一个 tick 定位，分别回答“当时按了什么”和“算出了什么”。previous/current 给渲染插值使用。
    struct Checkpoint {
        std::array<SimInputCmd, kHistorySize> inputs{};
        std::array<PredictedFrame, kHistorySize> frames{};
        CharacterState previous{};
        CharacterState current{};
        std::uint64_t last_ack_tick = 0;
        Vec3 visual_error_offset{};
    };

    // world 的生命周期须覆盖预测器，期间由预测器负责推进这份世界。
    explicit ClientPredictor(SimWorld& world, std::size_t local_slot_id = 0);
    // 新会话的第一次输入之前，从已分配槽位的当前状态重建预测历史。
    void StartSession(std::size_t local_slot_id);
    // 把服务器给出的角色快照作为新会话的起点，旧输入、历史和显示补偿都不再沿用。
    void SwitchSlot(std::size_t local_slot_id, const CharacterState& authoritative);
    // 当前由本机预测的角色槽号。小队换人后，同一台客户端的槽号可能改变。
    [[nodiscard]] std::size_t LocalSlot() const { return local_slot_id_; }

    // 固定步长接口供本地预测与权威对账调用。
    [[nodiscard]] bool Predict(const SimInputCmd& input);
    [[nodiscard]] Reconciliation Reconcile(const CharacterState& authoritative);
    [[nodiscard]] Reconciliation Reconcile(const CharacterState& authoritative, const BuildingMasks& masks);
    // 读取最近一个完整模拟步的预测状态。返回的引用会随下一次预测更新，需保存旧值时请复制。
    [[nodiscard]] const CharacterState& GetState() const { return state_.current; }
    // 返回预测器内部记录的引用。下一个 Predict 或 Reconcile 会修改它，宿主要保留现场时需复制一份。
    [[nodiscard]] const Checkpoint& GetCheckpoint() const { return state_; }
    void RestoreCheckpoint(const Checkpoint& state);

    // 显示辅助接口供渲染帧调用。alpha 是剩余累积时间占一个物理步长的比例。
    void DecayVisualError(float render_dt);
    [[nodiscard]] Vec3 GetRenderPosition(float alpha, bool smooth = true) const;
    // 仍待消退的显示偏移量，用于观察服务器纠正位置对画面的影响。
    [[nodiscard]] Vec3 GetVisualErrorOffset() const { return state_.visual_error_offset; }

private:
    // 历史容量为 2 的幂，取低位等价于对容量取模。
    static constexpr std::size_t Slot(std::uint64_t tick) {
        return tick & (kHistorySize - 1);
    }

    void AdvanceAndStore(const SimInputCmd& input);
    void AccumulateVisualCorrection(Vec3 old_position);

    SimWorld& world_;
    std::size_t local_slot_id_;
    Checkpoint state_{};
};

} // namespace sim
