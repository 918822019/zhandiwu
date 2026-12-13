#pragma once

// HUD 的公共数据和入口。跨帧的提示只存数值副本，不能长期保留核心提供的视图指针。
#include "../viewer_theme.hpp"
#include "bf_format/smap_format.hpp"
#include "sim/types.hpp"
#include "sim_ffi.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>

namespace viewer_ui {

// 渲染视图把所有角色的位置连续存放，每个占三个浮点数。调用方先算出这一项的起始地址，再把它读成一个三维点。
inline constexpr sim::Vec3 FromSoA(const float* xyz) { return {xyz[0], xyz[1], xyz[2]}; }

// 显示阵营时要分清三种情况。离线按本地规则分队，大厅票据带着人数，直连则从快照反推机器人占用的高编号槽。
struct ViewerTeams {
    bool online = false;
    bool core_local = false;
    int humans = 2, bot_start = SIM_MAX_PLAYERS;
    int ticket_slot = -1, ticket_team = -1, squad_size = 8;

    // 新版入场票可能指定真人的阵营。等握手确认真人槽号之后再绑定，接管队友时不会误改别人的阵营。
    void SetTicket(int slot, int team, unsigned size=8) {
        if (slot<0 || slot>=SIM_MAX_PLAYERS || team<0 || team>1) return;
        ticket_slot=slot;
        ticket_team=team;
        squad_size=int(std::clamp(size,1u,unsigned(SIM_MAX_PLAYERS)));
    }

    void ObserveDirect(const SimWorldSnapshot& snapshot) {
        // 直连时没有大厅名单。查看器从槽位表的末端向前找连续的活跃槽，按服务端从高位安排机器人的约定来估计队伍归属。
        std::array<bool, SIM_MAX_PLAYERS> active{};
        for (unsigned i = 0; i < snapshot.player_count; ++i) {
            const auto& p = snapshot.players[i];
            if (p.slot_id < active.size()) active[p.slot_id] = p.active;
        }
        bot_start = SIM_MAX_PLAYERS;
        while (bot_start > 0 && active[bot_start - 1]) --bot_start;
    }
    // 联网高槽机器人按真人数循环分给队长，例如有两个真人时，第一个与第三个机器人都归 0 号。
    int Leader(int slot) const {
        return online && slot >= bot_start ? (slot - bot_start) % humans : slot;
    }
    // 快照不含全员阵营表。独服只覆盖名单里明确指定的槽，其余真人和机器人按队长编号的奇偶分队。
    int Team(unsigned slot) const {
        return ticket_slot>=0 && int(slot)==ticket_slot ? ticket_team : Leader(slot)%2;
    }
    // 界面按运行模式与槽位排布推断队员所属小队，用于着色和标签。在线的高编号机器人可能由真人带领。
    int Squad(unsigned slot) const {
        if (core_local) return (slot / 8) * 2 + Team(slot);
        if (!online) return Team(slot);
        // 队长先占一位，其他名额才轮到机器人。不带模式参数的老服沿用八人小队。
        if (int(slot) >= bot_start + (squad_size-1)*humans) return slot;
        return Leader(slot);
    }
};

// 结算按钮只报告意图。让主循环在画面结束后重开或进入菜单，避免正在绘制时替换核心。
enum class TacticalAction { None, Replay, Menu };

enum class DeployPhase { Alive, Killcam, Overview };

// 镜头和选点只影响本机画面。是否阵亡、何时能复活、最终落在哪里都听核心的。
struct Deployment {
    DeployPhase phase = DeployPhase::Alive;
    float seconds = 0;
    int slot = -1, killer = -1;
    unsigned hit_zone = 0, spawn_id = 0, weapon = 0;
    bool voluntary = false, weapon_keys = false, fallback_hq = false;
    static constexpr unsigned cards_per_page = 5;
    unsigned weapon_page = 0;
    Vector3 fallen{};
    std::optional<Vector3> attacker;
    std::optional<unsigned> attacker_hp;

    // 面板在画完本帧时才收到点击，下一帧交给 FFI。等服务器确认期间拦住第二次点击，
    // 否则第一下已复活，晚到的第二下就会变成“主动重新部署”。
    std::uint16_t buttons = 0;
    bool confirm_after_selection = false;
    std::optional<std::uint32_t> waiting_tick;

    constexpr bool Active() const { return phase != DeployPhase::Alive; }
    constexpr bool BlocksCombat() const { return Active() || buttons || waiting_tick.has_value(); }

    // 镜头拉高和地图底色变深共用同一个进度。进入总览 0.75 秒后达到 1。
    float LiftProgress() const { return std::min(1.f,seconds/.75f); }

    constexpr void Overview() {
        phase = DeployPhase::Overview;
        seconds = 0;
    }

    // 确认时第 13 至 15 位只表示出生点。只有编号 0 到 3 的装备能用剩下的两位一起发送。
    constexpr std::uint16_t ConfirmButtons() const {
        return SIM_BTN_DEPLOY_CONFIRM | ((spawn_id & 7u) << SIM_BTN_SPAWN_POINT_SHIFT) | WeaponButtons(weapon,true);
    }

    // 选第 5 把及之后的装备需要借用出生点的三位。即使换装和确认同时按下，也得分两步发。
    constexpr void RequestDeploy() {
        confirm_after_selection = weapon >= 4 && WeaponButtons(weapon) != 0;
        buttons = confirm_after_selection ? WeaponButtons(weapon) : ConfirmButtons();
    }
};

struct TacticalDisplay {
    struct Kill { unsigned shooter, target; bool headshot; double until; };
    struct Contact { float x, z; double until; };
    struct Hit { unsigned damage; bool headshot, eliminated; double until; };
    std::array<Kill, 5> kills{};
    std::array<Hit, 4> hits{};
    std::array<Contact, SIM_MAX_PLAYERS> contacts{};
    std::array<bool, SIM_MAX_PLAYERS> roster{}, alive{};
    std::array<Vector3, SIM_MAX_PLAYERS> first_positions{};
    Deployment deploy;
    unsigned ticket_peak = 1;
    int zoom_level = 1, board_offset = 0, last_slot = -1;
    bool big_map = false, choosing_call = false;
    Vector2 call_direction{}, attack_source{};
    // V 轮盘中的普通短语和据点指令各有自己的有效期。说“谢谢”不应清掉还在闪动的旗点。
    int call = -1, order = -1;
    bool defending = false;
    double order_until = 0;
    bool Ordered(unsigned flag_index, double now) const {
        return order == int(flag_index) && now < order_until;
    }

    // 道具状态由会话按模拟步更新。两个声音开关由 HUD 置位，主循环播放一次就清掉。
    unsigned gadget_id = 0;
    float gadget_seconds = 0;
    bool gadget_available = true;
    bool radio_cue = false, streak_cue = false;
    unsigned streak = 0, last_kills = 0, last_deaths = 0;
    double streak_until = 0;
    bool headshot = false;
    double hit_until = 0, damage_until = 0, call_until = 0;
};

// 角色的持久编号与本帧紧凑数组的下标可以不同。先查 slot 再读位置和生命，返回 -1 表示这份视图里没有该角色。
inline constexpr int ViewIndex(const SimRenderView& view, unsigned slot) {
    for (unsigned i=0; i<view.active_player_count; ++i)
        if (view.player_slot_ids[i]==slot) return int(i);
    return -1;
}

// 展开地图、部署雷达和俯瞰镜头共用战场范围。把地形、建筑、旗点和本机位置一起框住。
struct RadarBounds {
    Vector2 origin;
    float range;
};

void UpdateDeployment(TacticalDisplay& d, const SimMatchHudState& h, const SimRenderView& v,
                      const SimLocalUiExtras& extras, std::uint16_t sent, float dt);
Color FactionColor(const ViewerContent& content, int team);
Color PlayerColor(const ViewerContent& content, const ViewerTeams& teams, unsigned local, unsigned slot);
RadarBounds BattlefieldBounds(const bf_format::SmapData& map, const SimMatchHudState& h, Vector2 origin);
void DrawBallisticsHud(const UiText& ui, const SimBallisticFx& hit, unsigned collapse_count,
                       const SimRenderView& view, bool online);
void DrawSandboxTelemetry(const UiText& ui, const SimRenderView& view, std::uint64_t server_tick,
                          bool jitter, bool smooth, bool authority, bool interpolate, unsigned one_way_ticks);
void DrawNetworkHud(const UiText& ui, const SimRenderView& view, const SimLocalUiExtras& extras,
                    SimClientNetState status, int slot, bool tactical, double reload_ms, bool reload_ok);
void DrawPredictionHud(const UiText& ui, const SimRenderView& view);
TacticalAction DrawConquestHud(const UiText& ui, TacticalDisplay& d, const SimMatchHudState& h, const SimRenderView& v,
                               const ViewerTeams& teams, const bf_format::SmapData& map, Camera3D camera,
                               float yaw, bool rotate_map, float ads, bool interactive,
                               const SimLocalUiExtras& extras, float range=-1.f);

} // namespace viewer_ui
