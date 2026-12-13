#pragma once

// ============================================================================
// 文件导读：远端玩家平滑插值器（RemoteInterpolator）
// ----------------------------------------------------------------------------
// 小白理解：本机不知道别人下一帧按什么键，所以不能预测他们。这里把服务器发来的
//   历史快照存起来，故意晚播 3 步（约 50 ms），在相邻两帧之间平滑过渡位置与朝向。
// ============================================================================

#include "sim/types.hpp"

#include <array>

namespace sim {

struct RemotePlayerState {
    Vec3 position{};
    std::uint16_t yaw_q16 = 0;
    std::uint8_t health = 0;
    bool active = false;
    bool crouched = false;
    std::uint16_t pitch_q16 = 0;
    std::uint16_t anim_id = 0;
};

// 供显示使用的远端快照按槽位索引。网络层送来的紧凑角色列表在 ffi/client_runtime.cpp 里展开。
struct WorldSnapshot {
    std::uint64_t server_tick = 0;
    std::array<RemotePlayerState, kMaxPlayers> players{};
};

// 其他玩家的输入不在本机。先存服务端发来的位置，再取两个已知时间点之间的位置来显示。
class RemoteInterpolator {
public:
    // 目标播放时间比最新快照落后 3 步（60 Hz 下约 50 毫秒），给下一包的到达留出余量。
    static constexpr double kInterpDelayTicks = 3.0;

    // view_interp_tick 和 alpha 针对前后两份实际收到的快照。若中间有丢帧，记录输入时应使用 InputTick 和 InputAlphaQ8 转为相邻整数步的时间。
    struct View {
        std::uint64_t view_interp_tick = 0;
        std::uint8_t view_interp_alpha_q8 = 0;
        float alpha = 0.0f;

        [[nodiscard]] RemotePlayerState Sample(std::size_t slot_id) const;
        /// 输入权重以相邻服务端帧为单位，跨丢包间隔时仍可直接用于历史回溯。
        [[nodiscard]] std::uint64_t InputTick() const;
        [[nodiscard]] std::uint8_t InputAlphaQ8() const;
        [[nodiscard]] float InputFraction() const;

    private:
        friend class RemoteInterpolator;
        const WorldSnapshot* from_ = nullptr;
        const WorldSnapshot* to_ = nullptr;
    };

    // 按值拷贝所给快照进自己的历史环。调用返回后，上层可重用原缓冲。
    void PushSnapshot(const WorldSnapshot& snapshot);
    // 只推动播放时钟，不接收网络包；dt 是本次渲染间隔，单位为秒。负值、非有限值或还没收到第一包时保持原状态。
    void Advance(float render_dt);
    /// 视图引用环内快照，在下一次 PushSnapshot 前有效。
    [[nodiscard]] View GetView(bool interpolate = true) const;

private:
    struct Entry {
        WorldSnapshot snapshot{};
        bool valid = false;
    };

    [[nodiscard]] bool Contains(const Entry& entry) const;
    [[nodiscard]] std::uint64_t OldestTick() const;

    std::array<Entry, kRemoteSnapRingSize> ring_{};
    std::uint64_t latest_tick_ = 0;
    std::uint64_t render_tick_ = 0;
    double render_fraction_ = 0.0;
    bool received_ = false;
    bool playing_ = false;
};

} // namespace sim
