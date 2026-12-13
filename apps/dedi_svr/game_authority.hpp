#pragma once

// ============================================================================
// 文件导读：独立服务器的权威对局控制器（GameAuthority）
// ----------------------------------------------------------------------------
// 小白理解：把 SimWorld（物理与玩法核心）和网络层（UDP 通道与增量快照编码）粘合
//   在一起。先读 Frame() 看完整的一步流程，再看 Inputs() 了解迟到或丢包按键的兜底策略。
// ============================================================================

#include "game_session.hpp"
#include "dual_channel_session.hpp"
#include "patrol.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>

// 一个 GameAuthority 管一场对局。“权威”指大家最终以服务器算出的结果为准。
// 可以先读 Frame 看一整步的流程，再回头读 Inputs 看迟到或缺失的按键怎么处理。
// 客户端发来“我按了哪些键”，服务器把所有人的输入一起算一遍，发回“这一步结束时世界是什么样”。
// 这份结果叫快照。每个玩家各有一份网络记录和待处理输入，所有玩家共用一个模拟世界 world_。
class GameAuthority {
    using PeerId = bf::net::PeerId;
    static constexpr std::size_t kSlots = sim::kMaxPlayers;

    // 网络包可能迟到、重复或丢失。newest 是见过的最大输入编号，ack 是最近实际用过的编号。
    // 例如先收到 12 再收到 11，newest 仍是 12。只要还没用到 12，就有机会先取出 11。
    // pending 循环复用 32 个位置。编号 1 和 33 都放在下标 1，取用前要核对完整编号，避免拿错。
    struct Inputs {
        std::array<SimInputCmd, 32> pending{};
        std::uint64_t newest = 0, ack = 0;
        SimInputCmd previous{};
        unsigned missing = 0;

        void Push(const bf::net::NetInputCmd& cmd);
        SimInputCmd Next();
    };

public:
    // 槽位是本局数组的下标，和平台账号 user 分开。带名单的房间凭 token 找回预定槽位，
    // 允许自由加入时由握手选择空位。机器人从数组末尾往前占用 bots 个位置。
    struct Member {
        std::uint64_t user, token;
        std::uint8_t weapon;
        // 0 是合法的阵营号和小队号。用空值单独表示“平台没有指定”。
        std::optional<std::uint8_t> team_id, squad_id;
        std::uint8_t gadget_id, perk_flags;
    };
    using Roster = std::array<Member, kSlots>;

    // 沿用只传票数的旧调用方式。未指定模式时保留一个真人带七个机器人的分组。
    explicit GameAuthority(unsigned bots, std::span<const std::byte> map = {},
                           std::span<const std::byte> anim = {}, Roster roster = {}, unsigned tickets = 200,
                           bool objectives = false, std::span<const std::byte> weapons = {});
    GameAuthority(unsigned bots, std::span<const std::byte> map, std::span<const std::byte> anim,
                  Roster roster, const sim::MatchRuleset& ruleset, bool objectives = false,
                  std::span<const std::byte> weapons = {});

    // 握手是接入对局前的核对。带名单的房间用每个玩家的票据绑定槽位，并带上地图校验值和建筑当前状态。
    bf::net::ServerHandshake Handshake() const;
    // 返回这个权威世界是否启用战术玩法，调用者据此选择基础或战术数据路径。
    bool Tactical() const { return tactical_; }
    // 数量用来判断装备编号是否越界，校验值用来核对两台机器加载的包是否相同。
    std::size_t WeaponCount() const { return world_.WeaponCount(); }
    std::uint64_t WeaponsCRC64() const { return world_.GetWeaponsCRC64(); }
    // 以槽 0 为观察者取得一份 HUD 值拷贝，含全局票数和该槽可见的个人信息。
    SimMatchHudState Hud() const { return world_.MatchHud(0); }
    // 真人在整场比赛里的总战绩。切换到队员后，账号和统计仍留在原来的名额上。
    const SimSlotStats& HumanStats(std::size_t s) const { return human_stats_[s]; }
    bool MatchOver() const { return match_over_; }
    unsigned FinalBroadcasts() const { return final_broadcasts_; }
    // 返回只读房间名单。名单包含预留的席位，与已经完成连接的玩家计数分开维护。
    const Roster& Members() const { return roster_; }
    // 对连接标记做计数，只统计当前标为已连接的槽位。
    std::size_t Connected() const;
    // 返回最近写出的世界快照上的服务端步号，调用此方法不会推进模拟。
    std::uint32_t Tick() const { return snapshot_.base.server_tick; }
    // 按角色槽号查看最近已消费的客户端输入号。服务端可据此给不同收件人发送各自的确认。
    std::uint64_t Ack(std::size_t s) const { return input_[s].ack; }
    // 借出最近生成的世界快照，后续服务端步进会复用内部存储，跨步保存时需自行复制。
    const SimWorldSnapshot& LastSnapshot() const { return snapshot_.base; }

    // Frame 正常每次推进 1/60 秒，结算后只补发快照。now_us 是网络时间（微秒），不会改变模拟步长。
    // Backend 让同一套对局流程既能接真实网络，也能接测试用的传输实现。
    template<class Backend> void Frame(Backend& transport, std::uint64_t now_us) {
        // 先让传输层处理到达的数据和连接变化。PeerId 从 1 开始，物理角色的槽号从 0 开始，二者相差 1。
        transport.Poll(now_us);
        for (std::size_t s = 0; s < kSlots; ++s) {
            const bool connected = transport.State(PeerId(s + 1)) == bf::net::HandshakeState::Connected;
            if (connected == active_[s]) continue;
            // 同一槽位可以换人。连接状态变化时清掉上一会话的快照历史、待处理输入和确认号，让后继玩家用自己的起始状态重新同步。
            peers_[s].Reset();
            input_[s] = {};
            // 有凭据的槽位只会由原玩家重连。自由加入的槽位可能换人，要从零计分。
            if (connected && !roster_[s].token) human_stats_[s] = {};
            active_[s] = connected;
            if (match_over_) continue; // 结算后仍处理收发，但不能再改变角色状态。
            if (tactical_) {
                auto state = world_.GetCharacterState(s);
                state.active = false;
                world_.SetCharacterState(s, state);
            } else world_.SetCharacterState(s, {.active = false});
            if (connected || s >= kSlots - bots_) Spawn(s, !connected);
        }
        std::array<std::uint8_t, bf::net::kMaxPacketBytes> bytes;
        bf::net::ReceivedPacket packet;
        // 一个数据包里可以重复携带最近几次输入。所以先按旧到新交给各槽位缓存，实际步进时每人最多取一条。
        while (transport.PopPacket(packet, bytes.data(), bytes.size())) {
            if (packet.from_peer == 0 || packet.from_peer > kSlots ||
                packet.channel != bf::net::NetChannel::UnreliableFast) continue;
            const auto s = packet.from_peer - 1;
            bf::net::InputBundle bundle;
            if (!active_[s] || !peers_[s].ReceiveInput(bytes.data(), packet.byte_len, bundle)) continue;
            for (auto i = bundle.count; i > 0; --i) input_[s].Push(bundle.commands[i - 1]);
        }
        // 结算后只推进网络步号，客户端才会把补发的结果当成新包。比赛时长和胜负都停在结算那一步。
        if (match_over_) {
            Broadcast(transport, now_us, ++final_broadcasts_);
            return;
        }
        // 按槽号凑齐本步的输入。基础场景让机器人按固定路线巡逻，战术地图的机器人由 StepServer 内部驱动。
        sim::SimWorld::PlayerInputs commands{};
        for (std::size_t s = 0; s < kSlots; ++s) {
            if (active_[s]) commands[s] = input_[s].Next();
            else if (!tactical_ && s >= kSlots - bots_) commands[s] = PatrolInput(Tick() + 1, s);
        }
        // 本轮已到的输入和缺包时的回退输入都填进同一张表，服务器无需停下来等最慢的玩家。
        // 整个世界前进一个固定步长，接下来的快照记录这一步完成后的共同结果。
        if (tactical_) StepTactical(commands);
        else world_.StepServer(commands);
        auto& base = snapshot_.base;
        world_.WriteSnapshot(base, 0);
        transport.SetBuildingMasks(base.building_alive_masks, base.building_count);
        // 物理每秒走 60 步。平常隔一步广播一次以节省带宽；本步若有短暂特效或破坏事件，就在这一步广播。
        if (match_over_ || Tick() % 2 == 0 || base.fx_event_count != 0 || !world_.DestructionDiffs().empty()) {
            Broadcast(transport, now_us, 0);
        }
    }

private:
    static sim::MatchRuleset LegacyRules(unsigned tickets);
    void StepTactical(const sim::SimWorld::PlayerInputs& commands);

    template<class Backend> void Broadcast(Backend& transport, std::uint64_t now_us, unsigned extra_tick) {
        // 所有人看到的是同一帧，位置、建筑、弹道和特效只在 Frame 里收集一次。
        // 结算后补发时临时换成网络步号，并隐藏最后一帧的特效，避免重复播放。
        auto& base = snapshot_.base;
        const auto tick = base.server_tick;
        const auto effects = base.fx_event_count;
        if (tactical_ && extra_tick) {
            base.server_tick += extra_tick;
            base.fx_event_count = 0;
        }
        for (std::size_t s = 0; s < kSlots; ++s) if (active_[s]) {
            // 每人只确认自己的输入。传入名额 s 后，世界负责查找换人后实际操控的角色。
            base.ack_client_tick_for_receiver = static_cast<std::uint32_t>(input_[s].ack);
            if (tactical_) world_.WriteTacticalDetails(snapshot_, s);
            peers_[s].SendSnapshot(transport, PeerId(s + 1), base, now_us, tactical_ ? &snapshot_ : nullptr);
        }
        // Tick 和 LastSnapshot 对外仍报告真实的最后一步。
        base.server_tick = tick;
        base.fx_event_count = effects;
    }

    std::size_t Leader(std::size_t s) const;
    std::uint8_t Team(std::size_t s) const;
    std::uint8_t BotWeapon(std::size_t index) const;
    void PrepareSlots(std::uint8_t squad_size);
    void PrepareMapSpawns();
    void Spawn(std::size_t s, bool bot);

    sim::SimWorld world_;
    unsigned bots_;
    bool tactical_, objectives_;
    Roster roster_;
    std::array<sim::Vec3, kSlots> map_spawns_{};
    std::size_t humans_ = 0;
    std::array<bool, kSlots> active_{};
    std::array<SimSlotStats, kSlots> human_stats_{};
    bool match_over_ = false;
    unsigned final_broadcasts_ = 0;
    std::array<bf::net::GameServerPeer, kSlots> peers_;
    std::array<Inputs, kSlots> input_{};
    // 普通模式只使用 base。战术模式在同一块存储上追加当前收件人的界面数据。
    SimTacticalSnapshot snapshot_{};
};
