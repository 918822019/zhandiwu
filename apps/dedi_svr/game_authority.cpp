#include "game_authority.hpp"
#include "map_spawns.hpp"

#include <algorithm>
#include <stdexcept>
#include <string_view>

void GameAuthority::Inputs::Push(const bf::net::NetInputCmd& cmd) {
    // 线上只传帧号低 32 位。例如上次是 0xffffffff、本次是 0，低位相减按无符号数回绕为 1，再加到本地 64 位计数上即可得到下一步。
    const auto d = static_cast<std::int32_t>(cmd.client_tick - static_cast<std::uint32_t>(newest));
    if (d < 0 && newest < static_cast<std::uint64_t>(-std::int64_t(d))) return;
    const auto tick = newest + d;
    if (tick == 0 || tick <= ack || (newest > tick && newest - tick >= pending.size())) return;
    newest = std::max(newest, tick);
    pending[tick % pending.size()] = {tick, cmd.view_interp_tick, cmd.yaw_q16, cmd.pitch_q16,
        cmd.move_forward_q7, cmd.move_right_q7, cmd.button_mask, cmd.view_interp_alpha_q8};
}

SimInputCmd GameAuthority::Inputs::Next() {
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

GameAuthority::GameAuthority(unsigned bots, std::span<const std::byte> map,
                             std::span<const std::byte> anim, Roster roster, unsigned tickets,
                             bool objectives, std::span<const std::byte> weapons)
    : GameAuthority(bots, map, anim, roster, LegacyRules(tickets), objectives, weapons) {}

GameAuthority::GameAuthority(unsigned bots, std::span<const std::byte> map, std::span<const std::byte> anim,
                             Roster roster, const sim::MatchRuleset& ruleset, bool objectives,
                             std::span<const std::byte> weapons)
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
        if (s >= kSlots - bots_) throw std::runtime_error("Roster overlaps bots");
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

bf::net::ServerHandshake GameAuthority::Handshake() const {
    bf::net::ServerHandshake h{bf::net::kGameConnectToken, world_.GetMapCRC64(), world_.GetBuildingMasks()};
    h.roster_only = humans_ != 0;
    for (std::size_t s = 0; s < kSlots; ++s) h.slot_tokens[s] = roster_[s].token;
    return h;
}

std::size_t GameAuthority::Connected() const {
    return std::count(active_.begin(), active_.end(), true);
}

sim::MatchRuleset GameAuthority::LegacyRules(unsigned tickets) {
    if (!tickets || tickets > 2000) throw std::runtime_error("Invalid ticket count");
    return {.starting_tickets = std::uint16_t(tickets), .squad_size = 8};
}

void GameAuthority::StepTactical(const sim::SimWorld::PlayerInputs& commands) {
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

// 分队和分配出生点都按同一位队长计算，真人接管机器人槽位时也不会跑到另一队。
std::size_t GameAuthority::Leader(std::size_t s) const {
    const auto first_bot = kSlots - bots_;
    return s < first_bot ? s : (s - first_bot) % std::max<std::size_t>(2, humans_);
}

// 没有分队信息时沿用原来的奇偶分队。小队编号只在本阵营内有效。
std::uint8_t GameAuthority::Team(std::size_t s) const {
    return roster_[s].team_id.value_or(std::uint8_t(Leader(s) % 2));
}

std::uint8_t GameAuthority::BotWeapon(std::size_t index) const {
    // 固定轮换让同一局可以复现。编号 4 是支援机枪，旧目录没有它时改用默认装备。
    constexpr std::array<std::uint8_t, 16> rotation{
        SIM_WEAPON_ASSAULT, SIM_WEAPON_SMG, 4, SIM_WEAPON_SNIPER,
        SIM_WEAPON_SMG, SIM_WEAPON_ASSAULT, 4, SIM_WEAPON_ROCKET,
        SIM_WEAPON_ASSAULT, SIM_WEAPON_SNIPER, SIM_WEAPON_SMG, SIM_WEAPON_ASSAULT,
        4, SIM_WEAPON_SMG, SIM_WEAPON_SNIPER, SIM_WEAPON_ASSAULT};
    const auto id = rotation[index % rotation.size()];
    return id < world_.WeaponCount() ? id : std::uint8_t(SIM_WEAPON_ASSAULT);
}

void GameAuthority::PrepareSlots(std::uint8_t squad_size) {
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
void GameAuthority::PrepareMapSpawns() {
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
void GameAuthority::Spawn(std::size_t s, bool bot) {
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
        if (!bot && s < 2) pos = s == 0 ? sim::Vec3{15.8f,.1f,13.0f} : sim::Vec3{15.8f,.1f,19.2f};
        else if (bot) {
            const auto i = s - (kSlots - bots_);
            if (i % 2 == 0) {
                const auto group = i / 2;
                // 队员从 A 点一侧向 B 点推进，给 C 点的双人联调留出开局时间。
                pos = group < 4 ? sim::Vec3{-11.5f+(float(group)-1)*1.1f,.1f,-10.5f} :
                    sim::Vec3{-18.0f+float(group-4)*1.1f,.1f,-16.0f};
            } else pos = {32.0f+float(i/6),.1f,-32.0f+float(i%3)*1.2f};
        } else pos = {-26,.1f,-32};
    } else if (tactical_ && world_.GetMapVersion() == 2) {
        pos = map_spawns_[s];
    } else if (tactical_) {
        // 旧版鹿特丹没有出生点数据，保留原本的站位。
        const auto i = bot ? s - (kSlots - bots_) : s;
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
