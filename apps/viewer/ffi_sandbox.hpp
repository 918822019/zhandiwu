#pragma once

#include "sim/sim_world.hpp"
#include "sim_ffi.h"
#include "core_dll_hot_reloader.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

/// 交互沙盘的权威服务端。客户端物理、事件与渲染数据由 C99 运行时管理。
class FfiSandbox {
public:
    // 这个查看器沙盘把两端放在同一进程中，用队列模拟单程两步的延迟。测试用的 PredictionSandbox 有独立的延迟设置。
    static constexpr std::size_t kOneWayTicks = 2;

    explicit FfiSandbox(const sim::WorldConfig& config, std::size_t bot_count,
                        std::span<const std::byte> map, std::span<const std::byte> anim,
                        bf::net::CoreDllHotReloader& core, std::span<const std::byte> weapons = {});

    // 借出沙盘缓存的权威角色状态供画面与预测位置比较；若需留住旧帧应复制。
    [[nodiscard]] const sim::CharacterState& Authority() const { return authority_; }
    // 先登记一次人为横推。下次推进服务端时才施加 0.5 米偏移，便于观察客户端如何对账。
    void PushLocal() { push_pending_ = true; }
    // 请求在后续服务端步进时恢复场景；设置标记本身不会立即改写当前画面的快照。
    void ResetArena() { reset_pending_ = true; }
    // 开关模拟下行快照的延迟波动，便于在同一份沙盘里比较稳定和不稳定的到包间隔。
    void SetJitter(bool enabled) { jitter_ = enabled; }

    // 每帧借用当前客户端。F5 换掉动态库后，沙盘里的队列仍在，也不会误用旧库的地址。
    [[nodiscard]] const SimRenderView& Frame(bf::net::CoreDllHotReloader& core, float dt, const SimInputCmd& input);

private:
    struct Packet {
        SimTacticalSnapshot snapshot{};
        std::uint64_t due = 0;
    };

    void AdvanceNetwork(bf::net::CoreDllHotReloader& core, const SimInputCmd& input);
    std::uint32_t PacketDelay();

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
