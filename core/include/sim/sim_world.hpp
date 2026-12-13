#pragma once

// ============================================================================
// 文件导读：模拟核心总入口 SimWorld（60 Hz 确定性物理与战术玩法世界）
// ----------------------------------------------------------------------------
// 小白先看这里：无论是独立服务器还是本机预测，底层跑的都是这个类。
//   - 服务端每 1/60 秒调一次 StepServer() 结算全部 64 人的移动、弹道、破坏与占点。
//   - 客户端每 1/60 秒调一次 StepClientLocal() 只预测本机角色的移动与武器手感。
// ============================================================================

#include "sim/ballistics.hpp"
#include "sim/sim_map.hpp"
#include "sim/weapon_catalog.hpp"
#include <array>
#include <memory>
#include <span>

namespace sim {

// 一局共用一份规则。时间都用模拟步数表示，默认值沿用原先的 60 Hz 玩法。
struct MatchRuleset {
    std::uint16_t starting_tickets = 200;
    std::uint16_t bleed_interval_ticks = 60;
    std::uint16_t respawn_ticks = kRespawnTicks;
    std::uint16_t redeploy_ticks = 60;
    bool friendly_fire = false;
    // 正数让所有据点共用这个半径，零表示沿用地图设置。新字段放在末尾，旧的初始化写法仍有效。
    float capture_radius_m = 0.0f;
    std::uint8_t squad_size = 4;
};

/// 核心区 · 定长角色池，通过 Pimpl 封装 Jolt CharacterVirtual。
// 一个实例拥有一份独立的地图碰撞和角色状态。Pimpl 把 Jolt 的实现藏在 .cpp 中，使调用者可以只依赖下面的接口。
class SimWorld {
public:
    using PlayerInputs = std::array<SimInputCmd, kMaxPlayers>;
    static constexpr float kFixedDeltaTime = 1.0f / 60.0f; // 60Hz (16.6667ms)

    // 构造时消费配置与可选地图字节并建立物理对象。构造成功后调用方可以释放输入地图缓冲，解析失败会抛出异常。
    explicit SimWorld(const WorldConfig& config = {});
    SimWorld(const WorldConfig& config, std::span<const std::byte> map_bytes);
    ~SimWorld();

    SimWorld(const SimWorld&) = delete;
    SimWorld& operator=(const SimWorld&) = delete;
    SimWorld(SimWorld&&) noexcept;
    SimWorld& operator=(SimWorld&&) noexcept;

    /// 推进一个固定步长。input.client_tick 必须等于世界当前帧号加一。
    void Step(const SimInputCmd& input);
    // 每调用一次，就结算全局的一个 1/60 秒。调用方提供按槽位排列的输入，世界维护自己的 server_tick。
    void StepServer(const PlayerInputs& inputs);
    // 客户端沿用服务端的角色移动规则，只推进本机操控的槽位，用于服务器答复前的预测和之后的重演。
    void StepClientLocal(std::size_t local_slot_id, const SimInputCmd& input);

    /// 读取当前帧号、角色位置、速度与接地状态。
    [[nodiscard]] CharacterState GetCharacterState() const;
    // 无参数重载默认取槽位 0。返回值是一份拷贝，改拷贝不会改动物理世界；显式槽号要小于 kMaxPlayers。
    [[nodiscard]] CharacterState GetCharacterState(std::size_t slot_id) const;

    /// 回写角色帧号、位置与速度，再根据当前碰撞场景重建接触。
    void SetCharacterState(const CharacterState& state);
    void SetCharacterState(std::size_t slot_id, const CharacterState& state);

    /// 服务端只读帧数据。引用在下一次 StepServer 前有效。
    // span 是借用已有数组的一段视图。Projectiles 包含完整池，调用者可查 active；BallisticEvents 只包含本步实际产生的事件。
    [[nodiscard]] std::span<const ProjectileState, kMaxProjectiles> Projectiles() const;
    [[nodiscard]] std::span<const BallisticEvent> BallisticEvents() const;
    /// 整局共用同一份动作库，在首次 StepServer 前可从内存替换。
    [[nodiscard]] bool LoadAnimationPack(std::span<const std::byte> bytes);
    // 可传入文件字节，也可复用已校验过的目录。只允许在第一步前更换，失败时保留旧目录。
    [[nodiscard]] bool LoadWeaponPack(std::span<const std::byte> bytes);
    [[nodiscard]] bool SetWeaponCatalog(const WeaponCatalog& catalog);
    [[nodiscard]] std::size_t WeaponCount() const;
    [[nodiscard]] const WeaponSpec& WeaponAt(std::size_t id) const;
    [[nodiscard]] std::uint64_t GetWeaponsCRC64() const;
    // 这是地图初始内容的校验值，用于核对双方是否加载同一场景。同局里的建筑损坏另存于 alive_masks。
    [[nodiscard]] std::uint64_t GetMapCRC64() const;
    [[nodiscard]] std::uint16_t GetMapVersion() const;
    [[nodiscard]] std::size_t MapStaticCount() const;
    [[nodiscard]] std::size_t BuildingCount() const;
    // 这些只读视图指向世界保存的原始地图信息。旧图没有尾块，返回空字符串和空区间。
    [[nodiscard]] const char* MapThemeId() const;
    [[nodiscard]] const char* MapDefaultMode() const;
    [[nodiscard]] std::span<const MapFlag> MapFlags() const;
    [[nodiscard]] std::span<const MapSpawnZone> MapSpawnZones() const;
    [[nodiscard]] std::span<const MapSpawnPoint> MapLocalSpawns() const;
    // 这是世界内部位图的只读引用，后续步进或回档可能改写内容。需要保存历史时按值复制。
    [[nodiscard]] const BuildingMasks& GetBuildingMasks() const;
    // 先用这个布尔返回值判断一组位图与当前地图是否兼容。ApplyBuildingMasks 对无效输入直接返回，不会只套用其中一部分。
    [[nodiscard]] bool CanApplyBuildingMasks(const BuildingMasks& masks) const;
    void ApplyBuildingMasks(const BuildingMasks& masks);
    [[nodiscard]] std::span<const SimDestructionDiff> DestructionDiffs() const;
    // 保留指定槽位的位置以便继续操控。重置局内可破坏物及计分，世界帧号继续递增。
    void ResetArena(std::size_t retained_slot = 0);
    // 把世界结果填写到调用方给的结构体。ack_tick 由会话层为当前收件人提供，世界本身不负责发包。
    void WriteSnapshot(SimWorldSnapshot& out, std::uint32_t ack_tick) const;
    void EnableTacticalGameplay();
    // 下面的设置均需先启用战术模式，并在第一步服务端模拟前调用。参数超界或调用过晚时返回 false。
    bool ConfigureRuleset(const MatchRuleset& ruleset);
    bool ConfigureTickets(std::uint16_t tickets);
    bool ConfigureFlags(std::span<const Vec3> centers);
    bool ConfigureSlot(std::size_t slot, std::uint8_t team, std::uint8_t squad,
                       bool ai, std::uint8_t weapon);
    // 每个槽位有一个道具（0 到 3）和四个可组合的技能位。只在开局前设置，不占用网络快照。
    bool ConfigureSlotLoadout(std::size_t slot, std::uint8_t gadget_id, std::uint8_t perk_flags);
    // leader 是输入所有者，返回本步实际操控的角色槽位。小队切换后，两者可能不同。
    [[nodiscard]] std::size_t ControlledSlot(std::size_t leader) const;
    // 传入实际操控的角色槽位即可取得一份包含全局计分及个人装备的显示数据。WriteTacticalSnapshot 则接收 leader，自行查找当前角色。
    [[nodiscard]] SimMatchHudState MatchHud(std::size_t local_slot) const;
    void WriteTacticalSnapshot(SimTacticalSnapshot& out, std::uint32_t ack_tick,
                               std::size_t leader) const;
    // 同一步发给多人时可复用已写好的 base。此方法只填各收件人自己的信息。
    void WriteTacticalDetails(SimTacticalSnapshot& out, std::size_t leader) const;

    static constexpr std::size_t kLocalPhysicsBytes = 32768;
    // 同一套 Jolt 实现热重载时还需恢复接触点等细节。保存区属于本地运行时，与传给其他玩家的网络快照分开。
    struct LocalPhysicsState {
        std::uint32_t size = 0;
        std::array<std::byte, kLocalPhysicsBytes> data{};
    };
    // 调用方提供输出存储。实际写入长度保存在 size，恢复前先用 IsValidLocalPhysics 检查同一 Jolt 布局的长度及接触数量。
    void SaveLocalPhysics(std::size_t slot_id, LocalPhysicsState& state) const;
    [[nodiscard]] bool IsValidLocalPhysics(std::size_t slot_id, const LocalPhysicsState& state) const;
    void RestoreLocalPhysics(std::size_t slot_id, const LocalPhysicsState& state);

private:
    // 存活期间收到的血量更新无需重建碰撞。只有预测器可在对账时单独同步这一项。
    friend class ClientPredictor;
    void SetPredictedHealth(std::size_t slot_id, std::uint8_t health);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sim
