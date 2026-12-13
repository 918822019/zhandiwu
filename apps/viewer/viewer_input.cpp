// 菜单、部署和指令轮盘会暂时占用鼠标，战斗输入只在获得控制权时发送。
#include "viewer_state.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace viewer {

// 窗口以弧度表示朝向。先把它折回一圈内，再按 65536 格编码；例如半圈 π 对应 32768，这样发送端和模拟端可以用同一个整数表示方向。
static std::uint16_t QuantizeAngle(float radians) {
    // 先将角度限制在一圈内。截断后转成 uint16_t，让负俯仰角按整圈回绕。
    const float wrapped = std::fmod(radians, kTurn);
    return static_cast<std::uint16_t>(static_cast<int>(wrapped * (65536.0f / kTurn)));
}

// 轴输入只有前进、后退和中立三种键盘状态。W、S 同时按下时正负抵消，传给核心的前进量就是 0。
static std::int8_t ReadMove(int positive, int negative) {
    return static_cast<std::int8_t>((int(IsKeyDown(positive)) - int(IsKeyDown(negative))) * 127);
}

// 锁住鼠标后用位移转镜头，释放后才能点菜单。换状态时先清空按键，再等鼠标松开，
// 这样点“继续游戏”的那次左键就不会传到场景。返回值告诉调用方是否要丢弃第一帧的位移。
static bool UpdateCursor(Viewer& v, bool settlement) {
    const bool capture = v.game && !v.menu.open && !settlement && !v.display.deploy.BlocksCombat() &&
                         IsWindowFocused() && !v.options.window_check;
    const bool changed = capture != v.captured;
    if (changed) {
        v.captured = capture;
        if (capture) DisableCursor();
        else EnableCursor();
        v.suppress_buttons = true;
        v.pending = {};
    }
    if (!IsMouseButtonDown(MOUSE_BUTTON_LEFT) && !IsMouseButtonDown(MOUSE_BUTTON_RIGHT))
        v.suppress_buttons = false;
    return changed;
}

// “刚按下”只持续一帧。把短按放进 pending，稍后与“还按着”的持续输入合并。
// 空地图靶场里，右键和 G 都发射爆炸弹。战术地图才把右键留给开镜。
static void CollectButtons(Viewer& v) {
    const bool tactical = v.game->config.tactical_gameplay;
    auto& pending = v.pending;
    pending.primary |= !v.suppress_buttons && IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
    pending.explosive |= !v.suppress_buttons && !tactical && IsMouseButtonPressed(MOUSE_BUTTON_RIGHT);
    // 触控板可能一次只滚过半格。先积累，再按整格循环，未提交的上次选择也要算进去。
    const float wheel = GetMouseWheelMove();
    if (!tactical || IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT)) {
        v.orbit.distance = std::clamp(v.orbit.distance - wheel, 3.0f, 15.0f);
    } else if (!v.display.big_map && wheel != 0) {
        const int count = std::min(32, int(v.content.weapons.size()));
        v.wheel_fraction += wheel;
        const int steps = int(v.wheel_fraction);
        v.wheel_fraction -= float(steps);
        const int current = int(pending.selection.value_or(v.initial_weapon ? v.options.weapon : v.hud.weapon));
        if (steps && count > 1) pending.SelectWeapon((current - steps % count + count) % count);
    }
    pending.jump |= IsKeyPressed(KEY_SPACE);
    // 战术地图按 G 只置第 3 位，不改装备编号。左键仍单独控制主武器。
    pending.explosive |= IsKeyPressed(KEY_G);
    if (IsKeyPressed(KEY_R)) pending.tactical |= SIM_BTN_RELOAD;
    if (IsKeyPressed(KEY_C)) pending.tactical |= SIM_BTN_SLIDE;
    if (IsKeyPressed(KEY_Q) || ((!tactical || v.testing) && IsKeyPressed(KEY_TAB)))
        pending.tactical |= SIM_BTN_SQUAD_SWAP;
    for (unsigned i = 0; i < 9 && i < v.content.weapons.size(); ++i) {
        if (IsKeyPressed(KEY_ONE + int(i))) pending.SelectWeapon(i);
    }
}

// 调试快捷键只在本地生效。F9 和设置页改同一个开关，F7 如需重建对局则等画完再执行。
static void HandleShortcuts(Viewer& v, MenuAction& action) {
    auto& game = *v.game;
    if (IsKeyPressed(KEY_K) && game.sandbox) game.sandbox->PushLocal();
    if (!v.testing && IsKeyPressed(KEY_F7)) {
        if (game.sandbox) {
            game.sandbox->ResetArena();
            v.gadgets = {};
            v.feedback = {};
        } else if (game.CoreLocalMatch()) {
            action = MenuAction::Replay;
        }
    }
    if (!v.testing && IsKeyPressed(KEY_F9)) v.menu.settings.debug = !v.menu.settings.debug;
    if (IsKeyPressed(KEY_F2)) v.show_authority = !v.show_authority;
    if (IsKeyPressed(KEY_J) || IsKeyPressed(KEY_F1) || IsKeyPressed(KEY_F3)) {
        v.jitter ^= IsKeyPressed(KEY_J);
        v.smooth ^= IsKeyPressed(KEY_F1);
        v.interpolate ^= IsKeyPressed(KEY_F3);
        game.SetOptions(v.smooth, v.interpolate, v.jitter);
    }
}

// 弹出菜单、展开计分板或失去焦点时停止走动，保留朝向和手动部署模式。
static SimInputCmd ReadInputCommand(Viewer& v, bool playing) {
    SimInputCmd command{};
    command.yaw_q16 = QuantizeAngle(v.orbit.yaw);
    command.pitch_q16 = QuantizeAngle(v.orbit.AimPitch());
    if (v.ManualDeploy()) {
        // 与 UE5 共用 sim_ffi.h 的 16 位按键。第 12 位每步都带，防止阵亡后自动换人。
        // 交给核心后立刻清掉这次点击。即使本帧不足 1/60 秒，核心也会留到下一步再用。
        command.button_mask = SIM_BTN_MANUAL_DEPLOY | std::exchange(v.display.deploy.buttons, 0);
    }
    if (!playing) return command;

    command.move_forward_q7 = ReadMove(KEY_W, KEY_S);
    command.move_right_q7 = ReadMove(KEY_D, KEY_A);
    command.button_mask |= v.pending.tactical;
    if (v.initial_weapon && !(command.button_mask & (SIM_BTN_SELECT_WEAPON | SIM_BTN_DEPLOY_CONFIRM)))
        command.button_mask |= viewer_ui::WeaponButtons(v.options.weapon);
    if (v.pending.jump) command.button_mask |= SIM_BTN_JUMP;
    if (IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL)) command.button_mask |= SIM_BTN_CROUCH;
    if (IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT)) command.button_mask |= SIM_BTN_SPRINT;
    if (v.pending.primary || (!v.suppress_buttons && IsMouseButtonDown(MOUSE_BUTTON_LEFT)))
        command.button_mask |= SIM_BTN_FIRE_PRIMARY;
    const bool right_held = !v.suppress_buttons && !v.game->config.tactical_gameplay && IsMouseButtonDown(MOUSE_BUTTON_RIGHT);
    // 战术模式只发短按。靶场保留旧的持续按键，兼容双窗口自动验收。
    if (v.pending.explosive || right_held || (!v.game->config.tactical_gameplay && IsKeyDown(KEY_G)))
        command.button_mask |= SIM_BTN_FIRE_EXPLOSIVE;
    return command;
}

FrameInput SampleInput(Viewer& v, MenuAction& action) {
    if (!v.testing && IsKeyPressed(KEY_ESCAPE)) {
        v.menu.open = !v.menu.open || !v.game || v.hud.match_over;
        v.pending = {};
    }
    const bool settlement = !v.testing && v.hud.match_over;
    const bool capture_changed = UpdateCursor(v, settlement);
    if (!v.game) return {};

    const bool interactive = !v.testing && !v.menu.open;
    const bool tactical = v.game->config.tactical_gameplay;
    // V 的指令轮盘和 Tab 的记分板会临时接管操作。自动测试无须窗口焦点。
    const bool overlay = interactive && tactical && (IsKeyDown(KEY_V) || IsKeyDown(KEY_TAB));
    const bool playing = !v.menu.open && !settlement && !overlay && !v.display.deploy.BlocksCombat() &&
                         (v.captured || v.testing);
    const bool ads = playing && !v.suppress_buttons && tactical && IsMouseButtonDown(MOUSE_BUTTON_RIGHT);
    const auto& settings = v.menu.settings;
    const float sensitivity = settings.sensitivity / v.motion.zoom;
    const Vector2 mouse = playing && v.captured && !capture_changed ? GetMouseDelta() : Vector2{};
    auto& orbit = v.orbit;
    orbit.yaw = std::fmod(orbit.yaw - mouse.x * sensitivity, kTurn);
    orbit.pitch = std::clamp(orbit.pitch + (settings.invert_y ? -mouse.y : mouse.y) * sensitivity, -0.1f, 1.3f);

    // 必须先回放，再采集按键，这样自动验收和人工操作走同一条输入路径。
    if (v.options.window_check) v.checker.Replay(orbit.yaw, orbit.pitch, kInitialOrbitPitch);
    if (playing) {
        CollectButtons(v);
        HandleShortcuts(v, action);
    } else {
        v.pending = {};
    }
    return {ReadInputCommand(v, playing), interactive, ads};
}

} // namespace viewer
