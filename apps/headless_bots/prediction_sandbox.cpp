#include "prediction_sandbox.hpp"
#include "patrol.hpp"

#include <cassert>
#include <chrono>

RemoteSnapshotLink::RemoteSnapshotLink(std::size_t one_way_ticks)
    : one_way_ticks_(one_way_ticks) {
    assert(one_way_ticks >= 2 && one_way_ticks <= kOneWayTicks);
}

void RemoteSnapshotLink::Send(std::uint64_t clock, const sim::WorldSnapshot& snapshot) {
    int delay = int(one_way_ticks_);
    if (jitter_) {
        random_ ^= random_ << 13;
        random_ ^= random_ >> 17;
        random_ ^= random_ << 5;
        // 在基准单程延迟上增减最多两步。即使每一步都发送一份，客户端也可能这一拍收不到，下一拍却收到好几份。这个变化只影响远端角色的快照。
        delay += int(random_ % 5) - 2;
    }
    auto& packet = pending_[clock % pending_.size()];
    assert(packet.due == 0);
    packet = {clock + std::uint64_t(delay), snapshot};
}

// 遍历待投递表中的所有包，只把到期项写入插值器，再把 due 清零让槽位可以复用。晚发的包可能先到，不能只取队首。
void RemoteSnapshotLink::Deliver(std::uint64_t clock, sim::RemoteInterpolator& receiver) {
    for (auto& packet : pending_) {
        if (packet.due != 0 && packet.due <= clock) {
            receiver.PushSnapshot(packet.snapshot);
            packet.due = 0;
        }
    }
}

PredictionSandbox::PredictionSandbox(const sim::WorldConfig& config, std::size_t remote_count,
                                     std::size_t one_way_ticks)
    : client_world_(config), server_world_(config), client_(client_world_),
      server_previous_(server_world_.GetCharacterState()), server_state_(server_previous_),
      remote_count_(remote_count), one_way_ticks_(one_way_ticks), remote_link_(one_way_ticks) {
    assert(remote_count < sim::kMaxPlayers);
    SpawnPatrolBots(server_world_, remote_count);
}

PredictionSandbox::Ack PredictionSandbox::Step(const SimInputCmd& input) {
    // 先推进本地预测，收到的 ACK 会重演至本帧。
    if (!client_.Predict(input)) {
        return {};
    }
    const auto tick = input.client_tick;
    // 例：默认单程六步时，第 1 和第 7 步共用下标 0。先消费旧记录，再填入新记录，就能用固定空间模拟在途指令。
    const auto slot = (tick - 1) % one_way_ticks_;

    // 两条单程队列使用相同槽号。把一次 Step 视为本地帧 N，
    // 默认收到第 N-12 帧快照，服务端消费第 N-6 帧指令（队列填满后）。
    Ack ack;
    if (tick > 2 * one_way_ticks_) {
        const auto& state = downlink_[slot];
        ack.tick = state.tick;
        const auto start = std::chrono::steady_clock::now();
        ack.result = client_.Reconcile(state);
        if (ack.result.rolled_back) {
            ack.rollback_us = std::chrono::duration<double, std::micro>(
                std::chrono::steady_clock::now() - start).count();
        }
    }

    if (tick > one_way_ticks_) {
        server_previous_ = server_state_;
        server_inputs_[0] = uplink_[slot];
        for (std::size_t bot = 1; bot <= remote_count_; ++bot) {
            server_inputs_[bot] = PatrolInput(tick - one_way_ticks_, bot);
        }
        server_world_.StepServer(server_inputs_);
        server_state_ = server_world_.GetCharacterState();
        // 调试键只改服务端快照，预测端通过延迟回包观察到这次偏差。
        if (push_pending_) {
            server_state_.position.x += 0.5f;
            server_world_.SetCharacterState(server_state_);
            server_state_ = server_world_.GetCharacterState();
            push_pending_ = false;
        }
        downlink_[slot] = server_state_;
        if (remote_count_ != 0) {
            sim::WorldSnapshot snapshot{.server_tick = server_state_.tick};
            for (std::size_t player = 1; player <= remote_count_; ++player) {
                const auto state = server_world_.GetCharacterState(player);
                snapshot.players[player] = {state.position, state.yaw_q16, state.health,
                                            state.active, state.crouched};
            }
            remote_link_.Send(tick, snapshot);
        }
    }
    if (remote_count_ != 0) {
        remote_link_.Deliver(tick, remotes_);
    }
    // 旧指令出队后再写当前指令。
    uplink_[slot] = input;
    return ack;
}
