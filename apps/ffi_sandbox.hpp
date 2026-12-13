#pragma once

#include "patrol.hpp"
#include "map_spawns.hpp"
#include "sim_ffi.h"
#include "core_dll_hot_reloader.hpp"

#include <array>
#include <cassert>
#include <memory>

/// 交互沙盘的权威服务端。客户端物理、事件与渲染数据由 C99 运行时管理。
class FfiSandbox {
public:
    // 这个查看器沙盘把两端放在同一进程中，用队列模拟单程两步的延迟。测试用的 PredictionSandbox 有独立的延迟设置。
    static constexpr std::size_t kOneWayTicks = 2;

    // 沙盘也有自己的权威世界，必须和客户端加载同一张地图、动作和装备，才能得到一致的结果。
    explicit FfiSandbox(const sim::WorldConfig& config, std::size_t bot_count,
                        std::span<const std::byte> map, std::span<const std::byte> anim,
                        bf::net::CoreDllHotReloader& core, std::span<const std::byte> weapons = {})
        : server_(config,map),
          bot_count_(bot_count), authority_(server_.GetCharacterState()), tactical_(config.tactical_gameplay) {
        assert(bot_count < sim::kMaxPlayers);
        if (!anim.empty() && !server_.LoadAnimationPack(anim)) throw std::runtime_error("Invalid animation");
        if (!weapons.empty() && !server_.LoadWeaponPack(weapons)) throw std::runtime_error("Invalid weapon pack");
        // 无动作包时也要照地图安排出生点。槽 0 是玩家，之后的机器人按奇偶分队。
        if (tactical_ && server_.GetMapVersion() == 2) {
            for (std::size_t team = 0; team < 2; ++team) {
                const TeamSpawnPoints points(server_, team);
                for (std::size_t slot = team; slot <= bot_count; slot += 2)
                    server_.SetCharacterState(slot, {.position = points.At(slot / 2)});
            }
            authority_ = server_.GetCharacterState();
        } else {
            SpawnPatrolBots(server_, bot_count);
        }
        if (tactical_) {
            // 只有旧版地图需要手工补旗点。新版地图的半径和位置已由核心读入。
            if (server_.GetMapVersion() == 1) {
                constexpr sim::Vec3 flags[] = {{-11.5f,0,-10.5f},{0,0,0},{14.5f,0,12}};
                server_.ConfigureFlags(flags);
            }
            for (std::size_t i=1;i<=bot_count_;++i) server_.ConfigureSlot(i,i%2,i%2?1:0,true,0);
            SimTacticalSnapshot snapshot{};
            server_.WriteTacticalSnapshot(snapshot,0,0);
            if (!core.Api().ingest_tactical || !core.Api().ingest_tactical(core.Context(), &snapshot))
                throw std::runtime_error("Offline core does not support tactical snapshots");
        }
    }

    // 借出沙盘缓存的权威角色状态供画面与预测位置比较；若需留住旧帧应复制。
    [[nodiscard]] const sim::CharacterState& Authority() const { return authority_; }
    // 先登记一次人为横推。下次推进服务端时才施加 0.5 米偏移，便于观察客户端如何对账。
    void PushLocal() { push_pending_ = true; }
    // 请求在后续服务端步进时恢复场景；设置标记本身不会立即改写当前画面的快照。
    void ResetArena() { reset_pending_ = true; }
    // 开关模拟下行快照的延迟波动，便于在同一份沙盘里比较稳定和不稳定的到包间隔。
    void SetJitter(bool enabled) { jitter_ = enabled; }

    // 每帧借用当前客户端。F5 换掉动态库后，沙盘里的队列仍在，也不会误用旧库的地址。
    [[nodiscard]] const SimRenderView& Frame(bf::net::CoreDllHotReloader& core, float dt, const SimInputCmd& input) {
        const auto* view = core.Api().tick_and_interpolate(core.Context(), dt, &input);
        // 只在 DLL 真正产生固定步指令时推进模拟网络。如果显示器刷新快，这一画面可能没有新指令，也就不用推进服务端。
        for (std::uint32_t i = 0; i < view->submitted_input_count; ++i) {
            AdvanceNetwork(core, view->submitted_inputs[i]);
        }
        return *view;
    }

private:
    struct Packet {
        SimTacticalSnapshot snapshot{};
        std::uint64_t due = 0;
    };

    void AdvanceNetwork(bf::net::CoreDllHotReloader& core, const SimInputCmd& input) {
        const auto tick = ++clock_;
        // 以默认设置为例，第 1 步的输入先写进格子 0，第 3 步才被服务端取出。关闭抖动时，这条输入的确认在沙盘第 5 步投递给核心。
        const auto uplink_slot = (tick - 1) % uplink_.size();
        if (tick > kOneWayTicks) {
            server_inputs_[0] = uplink_[uplink_slot];
            for (std::size_t bot = 1; bot <= bot_count_; ++bot) {
                if (!tactical_) server_inputs_[bot] = PatrolInput(tick - kOneWayTicks, bot);
            }
            server_.StepServer(server_inputs_);
            if (reset_pending_) {
                server_.ResetArena(server_.ControlledSlot(0));
                reset_pending_ = false;
            }
            authority_ = server_.GetCharacterState(server_.ControlledSlot(0));
            if (push_pending_) {
                authority_.position.x += 0.5f;
                server_.SetCharacterState(authority_);
                authority_ = server_.GetCharacterState();
                push_pending_ = false;
            }
            // due 为 0 表示格子可以写。开启抖动后本包可能比早先的包先到，因此最后按每个格子的到期步数决定是否投递。
            auto& packet = downlink_[tick % downlink_.size()];
            assert(packet.due == 0);
            // 把刚用过的客户端输入编号随快照带回。预测器据此知道该和哪一步本地历史比较。
            const std::uint32_t ack = std::uint32_t(server_inputs_[0].client_tick);
            if (tactical_) server_.WriteTacticalSnapshot(packet.snapshot,ack,0);
            else server_.WriteSnapshot(packet.snapshot.base, ack);
            packet.due = tick + PacketDelay();
        }
        uplink_[uplink_slot] = input;
        // 视图指针在下一次 tick_and_interpolate 前有效，投递只更新下一帧的数据。
        for (auto& packet : downlink_) {
            if (packet.due != 0 && packet.due <= tick) {
                if (tactical_) core.Api().ingest_tactical(core.Context(),&packet.snapshot);
                else core.Api().ingest_snapshot(core.Context(), &packet.snapshot.base);
                packet.due = 0;
            }
        }
    }

    // 不开抖动时返回固定单程步数。开启后从可重复的伪随机序列取 0 至 4 步作为回包延迟，因此相邻快照有机会乱序到达。
    std::uint32_t PacketDelay() {
        if (!jitter_) {
            return kOneWayTicks;
        }
        random_ ^= random_ << 13;
        random_ ^= random_ >> 17;
        random_ ^= random_ << 5;
        return random_ % 5; // 两帧基准 ±2 帧
    }

    sim::SimWorld server_;
    std::size_t bot_count_;
    sim::CharacterState authority_;
    bool tactical_;
    sim::SimWorld::PlayerInputs server_inputs_{};
    std::array<SimInputCmd, kOneWayTicks> uplink_{};
    std::array<Packet, kOneWayTicks + 3> downlink_{};
    std::uint64_t clock_ = 0;
    std::uint32_t random_ = 0x754b7d31;
    bool jitter_ = false;
    bool push_pending_ = false;
    bool reset_pending_ = false;
};
