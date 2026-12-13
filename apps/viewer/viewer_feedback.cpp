// 把核心本帧提交的按键、事件和建筑变化分别交给提示音、HUD 和粒子系统。
#include "viewer_state.hpp"
#include "sim/sim_anim_library.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace viewer {

// 本地对局由核心给 0 号配破片手雷。大厅以已保存配装为准，不能读取还在编辑的菜单项。
// 直连、沙盘和接管的机器人通常没有专属配装，核心默认给医疗包。旧式爆炸主武器保留原来的副键。
static void UpdateGadget(Viewer& v, const MatchFrame& frame) {
    const auto& game = *v.game;
    const auto& view = frame.view;
    const unsigned slot = frame.local_slot;
    const unsigned leader = game.Online() ? game.link->Slot() : 0;
    const bool configured = slot == leader && (game.CoreLocalMatch() || (game.Online() && !game.infer_roster));
    auto& d = v.display;
    d.gadget_id = configured ? game.gadget_id : 0;
    const bool explosive = (v.content.Weapon(v.hud.weapon).info.flags & SIM_WEAPON_FLAG_EXPLOSIVE) != 0;
    d.gadget_available = configured || !explosive;
    const int me = viewer_ui::ViewIndex(view, slot);
    const bool usable = d.gadget_available && !v.hud.match_over && me >= 0 && view.player_health[me] > 0;

    // 一帧可能没有新指令，也可能补好几步。只在真正提交按下动作的那一步播放一次提示。
    constexpr std::array cues{Cue::Medkit, Cue::AmmoCrate, Cue::Frag, Cue::Smoke};
    for (unsigned i = 0; i < view.submitted_input_count; ++i) {
        if (v.gadgets.Submit(view.submitted_inputs[i], slot, d.gadget_id, usable))
            v.audio.Play(cues[d.gadget_id]);
    }
    d.gadget_seconds = v.gadgets.SecondsLeft(slot);
}

// 按实际走过的水平距离播放脚步。跳跃、滑铲、换人或复活瞬移都不累计步幅。
static void UpdateLocalAudio(Viewer& v, const MatchFrame& frame) {
    auto& f = v.feedback;
    const auto& view = frame.view;
    const int self = viewer_ui::ViewIndex(view, frame.local_slot);
    if (self < 0 || !view.player_health[self]) {
        f.previous_slot = -1;
        return;
    }
    const auto anim = sim::AnimId(view.player_anim_ids[self]);
    const Vector3 feet{view.camera_pos[0], view.camera_pos[1], view.camera_pos[2]};
    const bool same = frame.local_slot == f.previous_slot;
    const bool reload = frame.tactical && v.hud.reload_ticks > 0;
    if (same && reload && !f.reloading) v.audio.Play(Cue::Reload);
    f.reloading = reload;
    const float moved = std::hypot(feet.x - f.previous_feet.x, feet.z - f.previous_feet.z);
    const bool walking = anim == sim::AnimId::CrouchWalk;
    if (!same || moved > 2.f || (!walking && anim != sim::AnimId::Run)) f.stride = 0;
    else {
        f.stride += moved;
        const float length = walking ? .85f : v.hud.stance == SIM_STANCE_SPRINT ? 1.85f : 1.35f;
        if (f.stride >= length) {
            f.stride -= length;
            v.audio.Play(Cue::Step, .16);
        }
    }
    f.previous_slot = frame.local_slot;
    f.previous_feet = feet;
}

// 先给上一帧留下的特效计时，再按本帧的消息添新特效。离线暂停时传入零秒，动画也随之暂停。
void UpdateFeedback(Viewer& v, const MatchFrame& frame, float dt) {
    auto& feedback = v.feedback;
    const auto& view = frame.view;
    UpdateParticles(feedback, dt);
    if (frame.tactical) UpdateGadget(v, frame);
    for (std::size_t b = 0; b < v.game->cooked.building_count; ++b) {
        for (auto& seconds : feedback.fragment_seconds[b]) seconds = std::max(0.f, seconds - dt);
    }
    for (std::size_t i = 0; i < view.fx_event_count; ++i) {
        const auto& event = view.fx_events[i];
        const bool mine = event.shooter_slot < SIM_MAX_PLAYERS && event.shooter_slot == frame.local_slot;
        // 落点来自核心事件，不能用摄像机方向猜位置。换人后也按原投掷者的槽号匹配。
        if (frame.tactical && v.gadgets.Landed(event, view.fx_rewind_ticks[i])) {
            AddSmoke(feedback, {event.pos[0], event.pos[1], event.pos[2]});
            v.audio.Play(Cue::SmokeLand);
            continue;
        }
        EmitParticles(feedback, event, mine && v.motion.ads > .5f);
        const float distance = std::hypot(event.pos[0] - view.camera_pos[0], event.pos[2] - view.camera_pos[2]);
        switch (event.fx_type) {
        case SIM_FX_MUZZLE_FLASH:
            // 事件里没有远端装备编号，附近的其他玩家统一使用较轻的远响。
            if (mine) v.audio.Play(FireCue(v.content.Weapon(v.hud.weapon)));
            else if (distance < 25.f) v.audio.Play(Cue::Distant, .12);
            break;
        case SIM_FX_IMPACT_PLAYER:
            if (event.hit_zone >= 1 && event.hit_zone <= 3)
                feedback.last_hit = {event, view.fx_damage[i], view.fx_rewind_ticks[i]};
            if (mine && event.target_slot != frame.local_slot) v.audio.Play(event.hit_zone == 1 ? Cue::Head : Cue::Hit);
            break;
        case SIM_FX_PLAYER_KILL:
            if (mine && event.target_slot != frame.local_slot) v.audio.Play(Cue::Kill);
            break;
        case SIM_FX_IMPACT_WORLD:
            if (mine || distance < 12.f) v.audio.Play(Cue::Wall, .08);
            break;
        case SIM_FX_BUILDING_BREAK:
            v.audio.Play(Cue::Collapse, .35);
            break;
        }
    }
    for (std::size_t i = 0; i < view.destruction_diff_count; ++i) {
        const auto& diff = view.destruction_diffs[i];
        if (diff.building_id >= v.game->cooked.building_count) continue;
        feedback.last_collapse_count = diff.newly_collapsed_count;
        v.audio.Play(Cue::Collapse, .35);
        for (auto lost = diff.collapsed_piece_mask; lost; lost &= lost - 1) {
            // 每轮找到最低的一位，再把这一位清掉，只给刚倒下的构件启动动画。
            const auto piece = std::countr_zero(lost);
            feedback.fragment_seconds[diff.building_id][piece] = ViewerFeedback::fragment_lifetime;
        }
    }
    UpdateLocalAudio(v, frame);
}

} // namespace viewer
