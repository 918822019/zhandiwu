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
#include "map_spawns.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>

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

        void Push(const bf::net::NetInputCmd& cmd) {
            // 线上只传帧号低 32 位。例如上次是 0xffffffff、本次是 0，低位相减按无符号数回绕为 1，再加到本地 64 位计数上即可得到下一步。
            const auto d = static_cast<std::int32_t>(cmd.client_tick - static_cast<std::uint32_t>(newest));
            if (d < 0 && newest < static_cast<std::uint64_t>(-std::int64_t(d))) return;
            const auto tick = newest + d;
            if (tick == 0 || tick <= ack || (newest > tick && newest - tick >= pending.size())) return;
            newest = std::max(newest, tick);
            pending[tick % pending.size()] = {tick, cmd.view_interp_tick, cmd.yaw_q16, cmd.pitch_q16,
                cmd.move_forward_q7, cmd.move_right_q7, cmd.button_mask, cmd.view_interp_alpha_q8};
        }
        SimInputCmd Next() {
            // 只在最近八个候选帧中寻找下一条可用输入。客户端长时间停顿后，服务器不会在一拍内把积压移动全部补完。
            const auto first = std::max(ack + 1, newest > 7 ? newest - 7 : 1u);
            for (auto t = first; t <= newest; ++t) {
                const auto& command = pending[t % pending.size()];
                if (command.client_tick != t) continue;
                missing = 0;
                ack = t;
                return previous = command;
            }
            // 短暂缺包可以沿用走路方向和蹲姿；清掉跳跃等瞬时按钮，避免一次按键被执行多次。连续八次取不到新输入就停下。
            // 缺包的回退指令不会推进 ack。即使服务端本步沿用了旧的走路方向，接下来的快照也不会声称已收到玩家的新指令。
            // 手动部署和蹲姿一样是持续状态。漏收一步也要继续等玩家选点，不能自动换人或复活。
            // 确认、复活点编号和 Q 都只用一次，不能随上一条指令重发。
            previous.button_mask &= SIM_BTN_CROUCH | SIM_BTN_MANUAL_DEPLOY;
            if (++missing >= 8) previous.move_forward_q7 = previous.move_right_q7 = 0;
            return previous;
        }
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
                           std::span<const std::byte> anim = {}, Roster roster = {}, unsigned tickets=200,
                           bool objectives=false, std::span<const std::byte> weapons = {})
        : GameAuthority(bots, map, anim, roster, LegacyRules(tickets), objectives, weapons) {}
    GameAuthority(unsigned bots, std::span<const std::byte> map, std::span<const std::byte> anim,
                  Roster roster, const sim::MatchRuleset& ruleset, bool objectives = false,
                  std::span<const std::byte> weapons = {})
        : world_({.test_scene = map.empty(), .tactical_gameplay = !map.empty()}, map),
          bots_(bots), tactical_(!map.empty()), objectives_(objectives), roster_(roster) {
        if (bots > kSlots) throw std::runtime_error("Invalid bot count");
        if (!anim.empty() && !world_.LoadAnimationPack(anim)) throw std::runtime_error("Invalid animation pack");
        // 先装入本局的装备表，再给各槽分配装备。没有传入文件时，核心保留原有的默认表。
        if (!weapons.empty() && !world_.LoadWeaponPack(weapons)) throw std::runtime_error("Invalid weapon pack");
        world_.SetCharacterState(0, {.active = false});
        for (std::size_t s = 0; s < kSlots; ++s) if (roster_[s].token) {
            // humans_ 数的是开房名单中的真人名额。运行时已连上的客户端数另由 active_ 统计，所以房间可以已有两个预定名额，却尚无人连入。
            ++humans_;
            if (s >= kSlots-bots_) throw std::runtime_error("Roster overlaps bots");
        }
        if (tactical_) {
            // 一次交给核心整套规则，避免只配置票数时漏掉复活、友伤和扣票间隔。
            if (ruleset.starting_tickets > 2000 || !ruleset.squad_size || ruleset.squad_size > kSlots ||
                !world_.ConfigureRuleset(ruleset)) throw std::runtime_error("Invalid match rules");
            PrepareSlots(ruleset.squad_size);
            // v2 的旗点中心和半径已由核心一起读入。只有旧图需要手动补上鹿特丹的三个旗点。
            if (world_.GetMapVersion() == 1) {
                constexpr sim::Vec3 flags[] = {{-11.5f,0,-10.5f},{0,0,0},{14.5f,0,12}};
                world_.ConfigureFlags(flags);
            } else {
                PrepareMapSpawns();
            }
        }
        for (std::size_t s = kSlots - bots; s < kSlots; ++s) Spawn(s, true);
    }
    // 握手是接入对局前的核对。带名单的房间用每个玩家的票据绑定槽位，并带上地图校验值和建筑当前状态。
    bf::net::ServerHandshake Handshake() const {
        bf::net::ServerHandshake h{bf::net::kGameConnectToken, world_.GetMapCRC64(), world_.GetBuildingMasks()};
        h.roster_only = humans_ != 0;
        for (std::size_t s = 0; s < kSlots; ++s) h.slot_tokens[s] = roster_[s].token;
        return h;
    }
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
    std::size_t Connected() const { return std::count(active_.begin(), active_.end(), true); }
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
                auto state=world_.GetCharacterState(s);
                state.active=false;
                world_.SetCharacterState(s,state);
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
    static sim::MatchRuleset LegacyRules(unsigned tickets) {
        if (!tickets || tickets > 2000) throw std::runtime_error("Invalid ticket count");
        return {.starting_tickets = std::uint16_t(tickets), .squad_size = 8};
    }

    void StepTactical(const sim::SimWorld::PlayerInputs& commands) {
        // 本步阵亡会自动换人，所以必须在推进之前记住每位真人正在控制的角色。
        const auto before = Hud();
        std::array<std::size_t, kSlots> controlled{};
        for (std::size_t s = 0; s < kSlots; ++s)
            if (active_[s]) controlled[s] = world_.ControlledSlot(s);
        world_.StepServer(commands);
        const auto after = Hud();
        match_over_ = after.match_over != 0;
        for (std::size_t s = 0; s < kSlots; ++s) {
            if (!active_[s]) continue;
            // 只记这一步新增的数字。接管一名已经得分的机器人时，它过去的成绩不会算给玩家。
            const auto& prev = before.stats[controlled[s]];
            const auto& curr = after.stats[controlled[s]];
            auto& sum = human_stats_[s];
            sum.kills += curr.kills - prev.kills;
            sum.deaths += curr.deaths - prev.deaths;
            sum.headshots += curr.headshots - prev.headshots;
            sum.captures += curr.captures - prev.captures;
            sum.buildings_broken += curr.buildings_broken - prev.buildings_broken;
        }
    }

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

    // 分队和分配出生点都按同一位队长计算，真人接管机器人槽位时也不会跑到另一队。
    std::size_t Leader(std::size_t s) const {
        const auto first_bot = kSlots - bots_;
        return s < first_bot ? s : (s - first_bot) % std::max<std::size_t>(2, humans_);
    }

    // 没有分队信息时沿用原来的奇偶分队。小队编号只在本阵营内有效。
    std::uint8_t Team(std::size_t s) const {
        return roster_[s].team_id.value_or(std::uint8_t(Leader(s) % 2));
    }

    std::uint8_t BotWeapon(std::size_t index) const {
        // 固定轮换让同一局可以复现。编号 4 是支援机枪，旧目录没有它时改用默认装备。
        constexpr std::array<std::uint8_t, 16> rotation{
            SIM_WEAPON_ASSAULT, SIM_WEAPON_SMG, 4, SIM_WEAPON_SNIPER,
            SIM_WEAPON_SMG, SIM_WEAPON_ASSAULT, 4, SIM_WEAPON_ROCKET,
            SIM_WEAPON_ASSAULT, SIM_WEAPON_SNIPER, SIM_WEAPON_SMG, SIM_WEAPON_ASSAULT,
            4, SIM_WEAPON_SMG, SIM_WEAPON_SNIPER, SIM_WEAPON_ASSAULT};
        const auto id = rotation[index % rotation.size()];
        return id < world_.WeaponCount() ? id : std::uint8_t(SIM_WEAPON_ASSAULT);
    }

    void PrepareSlots(std::uint8_t squad_size) {
        // 真人排在机器人前面，先为名单里的成员预留位置，再把机器人轮流分给各队长。
        std::array<std::array<unsigned, kSlots>, 2> counts{};
        const auto first_bot = kSlots - bots_;
        for (std::size_t s = 0; s < kSlots; ++s) {
            const auto team = Team(s);
            const auto leader = Leader(s);
            const bool bot = s >= first_bot;
            auto squad = roster_[s].squad_id.value_or(std::uint8_t(leader));
            if (bot && Team(leader) == team && roster_[leader].squad_id)
                squad = *roster_[leader].squad_id;
            if (team > 1 || squad >= kSlots) throw std::runtime_error("Invalid team or squad");
            auto weapon = roster_[s].weapon;
            if (bot) {
                // 一轮给每名队长分一名机器人。即使某队长没入场也给他留一席，兼容旧房间的七轮上限。
                const auto round = (s - first_bot) / std::max<std::size_t>(2, humans_);
                if (round + 1 >= squad_size || counts[team][squad] >= squad_size) {
                    // 小队已满时沿用机器人的槽号单独成队。若平台已占用这个编号，找下一个空号。
                    squad = std::uint8_t(s);
                    while (counts[team][squad]) squad = std::uint8_t((squad + 1) % kSlots);
                }
                if (!weapon) weapon = BotWeapon(s - first_bot);
            }
            if (bot || roster_[s].token || !humans_) ++counts[team][squad];
            if (!world_.ConfigureSlot(s, team, squad, bot, weapon))
                throw std::runtime_error("Invalid roster member");
            // 名单里的 0 表示医疗包。没有名单的槽位保留原来的按键行为，避免把空位也当成已选道具。
            if (roster_[s].token && !world_.ConfigureSlotLoadout(s, roster_[s].gadget_id, roster_[s].perk_flags))
                throw std::runtime_error("Invalid roster loadout");
        }
    }

    // 开房时就为每个可入场的槽号安排好位置。无论谁先连上，重连时也能回到同一个起点。
    void PrepareMapSpawns() {
        for (std::size_t team = 0; team < 2; ++team) {
            const TeamSpawnPoints points(world_, team);
            // 有名单时先给名单内的真人分配。自由加入时先为两队各留一个位置，再安排机器人和其他空位。
            std::size_t next = 0;
            const auto assign = [&](std::size_t s) {
                if (Team(s) == team) map_spawns_[s] = points.At(next++);
            };
            for (std::size_t s = 0; s < kSlots; ++s) {
                if (roster_[s].token || (!humans_ && s < 2) || s >= kSlots - bots_) assign(s);
            }
            if (!humans_) {
                for (std::size_t s = 2; s < kSlots - bots_; ++s) assign(s);
            }
        }
    }

    // s 是本局槽号。这里按测试场景、战术地图或据点联调预设选出生位置，真人和机器人分别取对应的起点。
    void Spawn(std::size_t s, bool bot) {
        sim::Vec3 pos{};
        if (tactical_ && objectives_ && !world_.MapFlags().empty() &&
            std::string_view(world_.MapThemeId()) != "rotterdam_harbor") {
            // 其他地图没有鹿特丹的固定障碍物。联调时首名玩家从第一个据点开始，
            // 友方机器人站在中间据点，对方从地图给出的大本营出发。
            const auto flags = world_.MapFlags();
            pos = map_spawns_[s];
            if (s == 0 || (bot && Team(s) == Team(0))) {
                const auto index = bot ? (s - (kSlots - bots_)) / 2 : 0;
                pos = (bot ? flags[flags.size() / 2] : flags.front()).center;
                pos.y += 0.1f;
                if (bot) pos.x += (float(index) - 3.0f) * 1.1f;
            }
        } else if (tactical_ && objectives_) {
            // 据点预设把部分角色安排在据点附近，方便在灰盒地图里快速联调。只改起点，计分和机器人逻辑照旧。
            if (!bot && s<2) pos=s==0?sim::Vec3{15.8f,.1f,13.0f}:sim::Vec3{15.8f,.1f,19.2f};
            else if(bot) {
                const auto i=s-(kSlots-bots_);
                if(i%2==0) {
                    const auto group=i/2;
                    // 队员从 A 点一侧向 B 点推进，给 C 点的双人联调留出开局时间。
                    pos=group<4?sim::Vec3{-11.5f+(float(group)-1)*1.1f,.1f,-10.5f}:
                        sim::Vec3{-18.0f+float(group-4)*1.1f,.1f,-16.0f};
                } else pos={32.0f+float(i/6),.1f,-32.0f+float(i%3)*1.2f};
            } else pos={-26,.1f,-32};
        } else if (tactical_ && world_.GetMapVersion() == 2) {
            pos = map_spawns_[s];
        } else if (tactical_) {
            // 旧版鹿特丹没有出生点数据，保留原本的站位。
            const auto i = bot ? s-(kSlots-bots_) : s;
            const float side = Team(s) ? 1.0f : -1.0f;
            pos = {side*(26.0f + float(i/8)*1.3f), 0.1f, side*(32.0f-float(i%8)*1.4f)};
        } else if (bot) {
            const auto i = s - (kSlots - bots_);
            pos = {(float(i % 8) - 3.5f) * 3.0f, 0.1f, 15 + float(i / 8) * 5.0f};
        } else if (s < 2) {
            pos = {s == 0 ? 16.55f : 19.45f, 0.1f, 2.0f};
        } else {
            pos = {(float(s % 8) - 3.5f) * 16.0f, 0.1f, (float(s / 8) - 3.5f) * 16.0f};
        }
        world_.SetCharacterState(s, {.position = pos});
    }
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


