#pragma once

#include "patrol.hpp"
#include "sim/client_predictor.hpp"
#include "sim/remote_interpolator.hpp"

#include <array>
#include <cassert>
#include <chrono>

// 远端世界快照独立带抖动投递，本地确认走固定往返延迟。
class RemoteSnapshotLink {
public:
    static constexpr std::size_t kOneWayTicks = 6;

    // 单向延迟按固定模拟步数给出，调试断言检查范围为 2 到 6 步，固定容量的待发送队列据此预留空间。
    explicit RemoteSnapshotLink(std::size_t one_way_ticks = kOneWayTicks)
        : one_way_ticks_(one_way_ticks) {
        assert(one_way_ticks >= 2 && one_way_ticks <= kOneWayTicks);
    }

    // 设置之后发送的远端快照是否带延迟抖动，已经排好投递时间的包保留原到达时间。
    void SetJitter(bool enabled) { jitter_ = enabled; }

    void Send(std::uint64_t clock, const sim::WorldSnapshot& snapshot) {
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
    void Deliver(std::uint64_t clock, sim::RemoteInterpolator& receiver) {
        for (auto& packet : pending_) {
            if (packet.due != 0 && packet.due <= clock) {
                receiver.PushSnapshot(packet.snapshot);
                packet.due = 0;
            }
        }
    }

private:
    struct Packet {
        std::uint64_t due = 0;
        sim::WorldSnapshot snapshot{};
    };
    std::array<Packet, kOneWayTicks + 3> pending_{};
    std::size_t one_way_ticks_;
    std::uint32_t random_ = 0x754b7d31;
    bool jitter_ = false;
};

// 无头预测和插值验收使用的进程内延迟沙盘。离线图形查看器走 ffi_sandbox.hpp。
// 这里调度两个世界、模拟收发和计时，回档与重演交给 ClientPredictor。
class PredictionSandbox {
public:
    static constexpr std::size_t kOneWayTicks = RemoteSnapshotLink::kOneWayTicks;

    // 用同一套配置建本机预测世界与权威世界，再单独为服务器生成远端人物。两者的角色状态互相独立，故意施加的服务端横推只能通过确认包传回。
    explicit PredictionSandbox(const sim::WorldConfig& config, std::size_t remote_count = 0,
                               std::size_t one_way_ticks = kOneWayTicks)
        : client_world_(config), server_world_(config), client_(client_world_),
          server_previous_(server_world_.GetCharacterState()), server_state_(server_previous_),
          remote_count_(remote_count), one_way_ticks_(one_way_ticks), remote_link_(one_way_ticks) {
        assert(remote_count < sim::kMaxPlayers);
        SpawnPatrolBots(server_world_, remote_count);
    }

    // ACK 即确认消息。tick 指这条确认对应的历史步；rollback_us 记录因差异而恢复并重演所花的实际微秒数。
    struct Ack {
        std::uint64_t tick = 0;
        sim::ClientPredictor::Reconciliation result{};
        double rollback_us = 0.0;
    };

    Ack Step(const SimInputCmd& input) {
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

    // 让沙盘在下一次权威步进时给角色施加位置偏移，制造本机预测无法自行预知的差异。
    void QueueServerPush() { push_pending_ = true; }
    // 把抖动开关只传给远端角色的快照链路，本机输入及确认仍按固定往返延迟投递。
    void SetJitter(bool enabled) { remote_link_.SetJitter(enabled); }
    // 用本次渲染经过的秒数推进远端播放时间，不增加服务器模拟步数。
    void AdvanceRemotes(float render_dt) { remotes_.Advance(render_dt); }
    // 默认获取延迟插值视图，传 false 可对照最近收到的原始快照，观察网络抖动。
    [[nodiscard]] sim::RemoteInterpolator::View RemoteView(bool interpolate = true) const {
        return remotes_.GetView(interpolate);
    }
    // 访问沙盘实际使用的本机预测器，调试代码可读取最新预测位置和回滚补偿。
    [[nodiscard]] sim::ClientPredictor& Client() { return client_; }
    // 取上一份权威角色状态，可与当前状态组成渲染插值的两个端点。
    [[nodiscard]] const sim::CharacterState& ServerPrevious() const { return server_previous_; }
    // 取最近权威步进得到的角色状态，测试可直接比较其步号和本机预测步号。
    [[nodiscard]] const sim::CharacterState& ServerState() const { return server_state_; }
    // 暴露服务端游戏投射物池的只读视图，使用时需检查每个槽是否仍处于活动状态。
    [[nodiscard]] auto Projectiles() const { return server_world_.Projectiles(); }
    // 取服务端最近一步产生的瞬时游戏事件，后续步进会清空并重用这一段存储。
    [[nodiscard]] auto BallisticEvents() const { return server_world_.BallisticEvents(); }
    // 来回各花 one_way_ticks 步，60 步等于一秒，因此单向 6 步时往返为 200 毫秒。
    [[nodiscard]] double RoundTripMs() const { return 2.0 * double(one_way_ticks_) * (1000.0 / 60.0); }

private:
    sim::SimWorld client_world_;
    sim::SimWorld server_world_;
    sim::ClientPredictor client_;
    std::array<SimInputCmd, kOneWayTicks> uplink_{};
    std::array<sim::CharacterState, kOneWayTicks> downlink_{};
    sim::CharacterState server_previous_;
    sim::CharacterState server_state_;
    std::size_t remote_count_;
    std::size_t one_way_ticks_;
    sim::SimWorld::PlayerInputs server_inputs_{};
    RemoteSnapshotLink remote_link_;
    sim::RemoteInterpolator remotes_;
    bool push_pending_ = false;
};
