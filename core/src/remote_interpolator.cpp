#include "sim/remote_interpolator.hpp"
#include "sim/sim_world.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>

namespace sim {
namespace {

// 将持续增长的服务器步号映射到定长数组；绕一圈会复用同一位置，读取时还得核对记录。
constexpr std::size_t RingIndex(std::uint64_t tick) {
    return tick % kRemoteSnapRingSize;
}

} // namespace

// 按服务器帧号落入环形数组。晚到的帧若仍在窗口内，可以补齐缺口；太旧的数据会与尚在使用的槽位冲突，直接忽略。
void RemoteInterpolator::PushSnapshot(const WorldSnapshot& snapshot) {
    const auto tick = snapshot.server_tick;
    if (received_ && latest_tick_ > tick && latest_tick_ - tick >= kRemoteSnapRingSize) {
        return;
    }
    // 比如第 3 和第 35 步共用槽 3。先检查帧龄，再按完整帧号去重。已收到 35 时，晚到的 3 会在上面返回，晚到的 34 则仍能填入空缺。
    auto& entry = ring_[RingIndex(tick)];
    if (!entry.valid || entry.snapshot.server_tick != tick) {
        entry = {snapshot, true};
    }
    latest_tick_ = received_ ? std::max(latest_tick_, tick) : tick;
    received_ = true;
}

// 只接受有效且距最新步号不到一圈的记录。过旧数据即使仍在数组中，也不能参与本轮插值。
bool RemoteInterpolator::Contains(const Entry& entry) const {
    return entry.valid && latest_tick_ - entry.snapshot.server_tick < kRemoteSnapRingSize;
}

// 环按帧号取模存放，下标最小的位置未必最旧。只在仍属于有效窗口的项中找最小帧号，用作播放时钟的下限。
std::uint64_t RemoteInterpolator::OldestTick() const {
    auto oldest = latest_tick_;
    for (const auto& entry : ring_) {
        if (Contains(entry)) {
            oldest = std::min(oldest, entry.snapshot.server_tick);
        }
    }
    return oldest;
}

void RemoteInterpolator::Advance(float render_dt) {
    if (!received_ || !std::isfinite(render_dt) || render_dt < 0.0f) {
        return;
    }
    const auto oldest = OldestTick();
    if (!playing_) {
        // 先填满滞后窗口。预热期间始终显示最早可用的快照。
        // 这里看最早与最新帧的时间跨度。若目前只有第 100 和 104 步，也已跨过 3 步，可从第 101 步开始播放。
        playing_ = double(latest_tick_ - oldest) >= kInterpDelayTicks;
        render_tick_ = playing_ ? latest_tick_ - std::uint64_t(kInterpDelayTicks) : oldest;
        return;
    }
    // 若画面暂停太久，播放位置可能早于仅存的快照。直接从最早还能取到的位置开始，重置步内小数，避免读取被覆盖的帧。
    if (render_tick_ < oldest) {
        render_tick_ = oldest;
        render_fraction_ = 0.0;
    }
    const double available = double(latest_tick_ - render_tick_);
    const double elapsed_ticks = double(render_dt) / SimWorld::kFixedDeltaTime;
    // error 是按正常速度再走过本次渲染间隔后，预计还多存或少存了几步。缓存较多就稍快播放，较少就稍慢，速率最多偏离 5%。
    const double error = available - render_fraction_ - elapsed_ticks - kInterpDelayTicks;
    // 收包间隔不均匀，误差只调节速率。时钟保持单调并钳制在已收到的区间。
    const double rate = 1.0 + std::clamp(error * 0.005, -0.05, 0.05);
    // 迟迟没有新包时，即便按最慢速率走也会追到最后一帧。这里钳到 available，画面会暂时停住，直到又有真实样本。
    const double next = std::min(render_fraction_ + elapsed_ticks * rate, available);
    const auto whole = std::uint64_t(next);
    render_tick_ += whole;
    render_fraction_ = next - double(whole);
}

// 遍历已收到的帧，在播放时间两侧各取最近一份；缺一侧就重复使用另一侧。同一端点时画面停在已知位置。
RemoteInterpolator::View RemoteInterpolator::GetView(bool interpolate) const {
    View view;
    if (!received_) {
        return view;
    }
    if (!interpolate) {
        view.from_ = view.to_ = &ring_[RingIndex(latest_tick_)].snapshot;
        view.view_interp_tick = latest_tick_;
        return view;
    }

    for (const auto& entry : ring_) {
        if (!Contains(entry)) {
            continue;
        }
        const auto* snapshot = &entry.snapshot;
        const auto tick = snapshot->server_tick;
        if (tick <= render_tick_) {
            if (view.from_ == nullptr || tick > view.from_->server_tick) {
                view.from_ = snapshot;
            }
        } else if (view.to_ == nullptr || tick < view.to_->server_tick) {
            view.to_ = snapshot;
        }
    }
    if (view.from_ == nullptr) {
        view.from_ = view.to_;
    }
    if (view.to_ == nullptr) {
        view.to_ = view.from_;
    }
    view.view_interp_tick = view.from_->server_tick;
    if (view.to_ != view.from_) {
        const double offset = double(render_tick_ - view.from_->server_tick) + render_fraction_;
        const double span = double(view.to_->server_tick - view.from_->server_tick);
        view.alpha = float(offset / span);
    }
    view.view_interp_alpha_q8 = static_cast<std::uint8_t>(view.alpha * 255.0f);
    return view;
}

RemotePlayerState RemoteInterpolator::View::Sample(std::size_t slot_id) const {
    assert(slot_id < kMaxPlayers);
    if (from_ == nullptr) {
        return {};
    }
    const auto& a = from_->players[slot_id];
    const auto& b = to_->players[slot_id];
    // 有一端的槽位未激活时沿用前一份样本，避免让新入场或刚离开的角色从默认原点滑过来。
    if (!a.active || !b.active || alpha == 0.0f) {
        return a;
    }
    // 一圈编码为 65536。两角度作差后按有符号 16 位解释，就能沿短方向通过零度，避免转过几乎一整圈。
    const auto delta_yaw = static_cast<std::int16_t>(b.yaw_q16 - a.yaw_q16);
    const auto delta_pitch = static_cast<std::int16_t>(b.pitch_q16 - a.pitch_q16);
    const float dx = b.position.x - a.position.x;
    const float dy = b.position.y - a.position.y;
    const float dz = b.position.z - a.position.z;
    // 两端相距超过 2 米且已经离开起始时刻时，直接采用后一份完整状态。比如角色被传送，画面不会逐帧经过两点间的墙体。
    if (dx * dx + dy * dy + dz * dz > 4.0f) {
        return b;
    }
    auto result = a;
    result.position = {std::lerp(a.position.x, b.position.x, alpha),
                       std::lerp(a.position.y, b.position.y, alpha),
                       std::lerp(a.position.z, b.position.z, alpha)};
    result.yaw_q16 = static_cast<std::uint16_t>(
        static_cast<std::int32_t>(a.yaw_q16) + static_cast<std::int32_t>(float(delta_yaw) * alpha));
    result.pitch_q16 = static_cast<std::uint16_t>(
        static_cast<std::int32_t>(a.pitch_q16) + static_cast<std::int32_t>(float(delta_pitch) * alpha));
    return result;
}

// 例如只收到第 10 和 14 步，两份快照间的 alpha=0.5 表示看见第 12 步。输入需记录 12 和步内余量，才能对齐服务端逐步保存的历史。
std::uint64_t RemoteInterpolator::View::InputTick() const {
    if (from_ == nullptr || from_ == to_) {
        return view_interp_tick;
    }
    return view_interp_tick + std::uint64_t(double(alpha) * double(to_->server_tick - from_->server_tick));
}

// 将显示时刻落在单个模拟步内的小数部分乘以 255，截成一个字节随输入发送。例如半步会编码成 127。
std::uint8_t RemoteInterpolator::View::InputAlphaQ8() const {
    return std::uint8_t(InputFraction() * 255.0f);
}

// 例如两份快照相隔 4 步，插值权重为 0.375，就已走过 1.5 步；整数部分交给 InputTick，余下的 0.5 表示单个物理步内的时间。
float RemoteInterpolator::View::InputFraction() const {
    if (from_ == nullptr || from_ == to_) {
        return 0.0f;
    }
    const double elapsed = double(alpha) * double(to_->server_tick - from_->server_tick);
    return float(elapsed - std::floor(elapsed));
}

} // namespace sim
