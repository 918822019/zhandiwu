#pragma once

#include "client/client_vault_hint.hpp"
#include "local_match_host.hpp"
#include "sim/client_predictor.hpp"
#include "sim/remote_interpolator.hpp"
#include "udp_client_link.hpp"

#include <array>
#include <memory>
#include <span>

namespace sim::ffi {

// 客户端要保留两类数据。ClientData 随热重载存档，RenderStorage 的数组和指针只在当前实例内使用。
// latest 是步号最新的权威快照，displayed_tick 是刚显示给玩家的远端时间。网络抖动和插值延迟会让两者不同。
struct ClientData {
    sim::RemoteInterpolator remotes;
    SimWorldSnapshot latest{};
    std::array<SimBallisticFx, SIM_MAX_FX_EVENTS> pending_fx{};
    std::array<std::uint64_t, sim::kRemoteSnapRingSize> fx_packet_ticks{};
    std::uint32_t fx_packet_mask = 0;
    sim::BuildingMasks latest_masks{};
    sim::BuildingMasks rendered_masks{};
    std::uint64_t latest_tick = 0;
    std::uint64_t displayed_tick = 0;
    std::uint64_t rollback_count = 0;
    std::uint32_t pending_fx_count = 0;
    std::uint32_t last_ack_tick = 0;
    std::uint32_t last_replayed_ticks = 0;
    float last_error_squared = 0.0f;
    float accumulator = 0.0f;
    std::uint16_t latched_buttons = 0;
    std::uint8_t displayed_alpha = 0;
    bool received = false;
    bool smooth = true;
    bool interpolate = true;
    bool last_mask_change = false;
    bool tactical = false;
    SimMatchHudState hud{};
    std::uint64_t tactical_tick = 0;

    void ResetHistory();
    void QueueEffects(const SimWorldSnapshot& snapshot, std::uint64_t tick);
};

// 数组由运行时预分配并反复使用。视图只借出指针和本帧计数，跨 DLL 的调用方无需为每个角色创建一个 C++ 对象。
struct RenderStorage {
    static constexpr std::size_t kMaxInputsPerRender = 16;
    std::array<float, 3 * SIM_MAX_PLAYERS> player_pos{};
    std::array<float, 4 * SIM_MAX_PLAYERS> player_quat{};
    std::array<std::uint8_t, SIM_MAX_PLAYERS> player_slot{}, stance{}, health{};
    std::array<std::uint16_t, SIM_MAX_PLAYERS> anim{};
    std::array<float, 3 * SIM_MAX_PROJECTILES> projectile_pos{}, projectile_prev{};
    std::array<SimDestructionDiff, SIM_MAX_BUILDINGS> diffs{};
    std::array<SimFxEvent, SIM_MAX_FX_EVENTS> fx{};
    std::array<std::uint8_t, SIM_MAX_FX_EVENTS> fx_damage{}, fx_rewind{};
    std::array<SimInputCmd, kMaxInputsPerRender> commands{};
    sim::BuildingMasks masks{};
    SimRenderView view{};

    // 把视图中的只读指针一次性绑定到当前对象的固定数组。之后每帧更新数组元素和有效计数，无需反复创建或传递跨 DLL 的容器。
    RenderStorage();

    // 复制会让新视图继续指向旧对象里的数组。固定在创建时的地址，直到宿主销毁客户端。
    RenderStorage(const RenderStorage&) = delete;
    RenderStorage& operator=(const RenderStorage&) = delete;

    void PushPlayer(std::uint8_t slot, const RemotePlayerState& player, SimCoordSystem coords);
    void WriteProjectiles(const SimWorldSnapshot& snapshot, SimCoordSystem coords);
    void WriteBuildings(ClientData& data, std::size_t building_count);
    void WriteEffects(ClientData& data, SimCoordSystem coords);
};

} // namespace sim::ffi

// C 头里只声明名字。宿主只需保存指针，世界、网络和画面内存都由这个实例管理。
struct SimClientRuntime {
    static SimClientRuntime* Create(std::uint8_t slot, SimCoordSystem coords, const void* map, std::size_t size);
    bool LoadAnimation(std::span<const std::byte> bytes);
    bool LoadWeapons(std::span<const std::byte> bytes);
    std::uint32_t WeaponCount() const { return std::uint32_t(world.WeaponCount()); }
    bool GetWeaponInfo(std::uint8_t weapon_id, SimWeaponInfo& out) const;
    std::uint64_t WeaponsCRC64() const { return world.GetWeaponsCRC64(); }
    std::uint64_t MapCRC64() const { return world.GetMapCRC64(); }
    void GetMapInfo(SimMapInfo& out) const;

    bool StartLocalMatch(std::span<const std::byte> map, std::span<const std::byte> animation);
    bool ResetLocalMatch();

    // 收到的快照先对账。画面更新时按固定步长补齐输入，再计算角色显示位置。
    bool Ingest(const SimWorldSnapshot& snapshot, const SimTacticalSnapshot* tactical = nullptr);
    const SimRenderView* TickAndInterpolate(float dt, const SimInputCmd* input);
    void SetRenderOptions(bool smoothing, bool interpolation);
    bool GetMatchHud(SimMatchHudState& out) const;
    void GetUiExtras(SimLocalUiExtras& out) const;

    // 两种联网方式共用轮询和发送流程。外接的回调归宿主管理，内建的 UDP 连接由本实例持有。
    bool AttachNetwork(const SimClientNetHooks& hooks, SimClientTacticalFetch fetch = nullptr);
    bool ConnectUdp(const char* host, std::uint16_t port, std::uint64_t token);
    SimClientNetState NetworkState() const { return network_state; }
    std::uint8_t LocalSlot() const;

    // 存档和恢复的实现集中在 reload_serializer.cpp，保持内存布局和校验顺序一致。
    std::size_t SerializeSize() const;
    bool Serialize(void* out, std::size_t capacity) const;
    bool Deserialize(const void* in, std::size_t length);

private:
    SimClientRuntime(std::uint8_t slot, SimCoordSystem system, std::span<const std::byte> map);
    bool AdoptLocalMatch(std::unique_ptr<sim::SimWorld> match);
    bool PollNetwork();
    void Advance(float dt, const SimInputCmd* latest_local_cmd);
    void Publish();

    // 声明顺序决定构造顺序。预测器要用到世界，所以世界须先创建、最后释放。
    sim::SimWorld world;
    sim::ClientPredictor predictor;
    const sim::ClientVaultHint vault_hint;
    sim::ffi::LocalMatchHost local_match;
    std::uint8_t local_slot;
    const SimCoordSystem coords;
    sim::ffi::ClientData data;
    sim::ffi::RenderStorage render;
    SimClientNetHooks network{};
    SimClientTacticalFetch tactical_fetch = nullptr;
    SimClientNetState network_state = SIM_NET_OFFLINE;
    bool network_initialized = false;
    // 记住上一张画面是否按着确认键，避免低帧率下每次补步都把长按当成新点击。
    bool deploy_confirm_down = false;
    std::unique_ptr<bf::net::UdpClientLink> owned_link;
};
