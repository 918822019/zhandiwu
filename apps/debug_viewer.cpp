// sim_viewer 把键鼠输入交给核心，并将返回的数据画到 Raylib 窗口。
// 初读可以先跳到文件末尾的 RunViewer，看一帧怎样从采输入、推进模拟走到画世界、画 HUD 和菜单。
// 核心按每秒 60 步模拟。窗口按自己的速度刷新，两次刷新之间可能没有新的一步，也可能有好几步。
#include "viewer/viewer_state.hpp"
#include "viewer_glyphs.hpp"

#include <raymath.h>
#include <cstdio>
#include <utility>

namespace viewer {

Viewer::Viewer(const ViewerOptions& opt)
    : options(opt), testing(opt.Testing()), content(opt.content), ui{GetFontDefault(), false, content} {
    // 自动检查不读写玩家的偏好，也不让无声设备或个人帧率上限影响验收。
    if (!testing) {
        menu.settings.Load(opt.app / "viewer_settings.ini");
        audio.Open();
    }
    ApplySettings();
    menu.open = opt.start_menu && !testing;
    menu.user = opt.user;
    menu.password = opt.password;
    if (!opt.endpoint.empty()) menu.endpoint = opt.endpoint;
    if (!opt.lobby.empty()) menu.base = opt.lobby;
    menu.weapon = opt.weapon;
    menu.map_index = opt.map_id.empty() ? content.default_index : content.MapIndex(opt.map_id);
    menu.direct_cooked = (!opt.default_map.empty() && opt.endpoint.empty()) || !opt.map_path.empty();
}

void Viewer::ApplySettings() {
    auto& settings = menu.settings;
    if (fps_cap != settings.fps_cap) {
        fps_cap = settings.fps_cap;
        SetTargetFPS(fps_cap); // 传入 0 就取消限帧。
    }
    audio.Volume(settings.master_volume, settings.sfx_volume);
    // 英文启动时先用内置字体。第一次切成中文才建字形贴图，切回英文时留着复用。
    if (settings.chinese && ui.font.texture.id == GetFontDefault().texture.id) {
        ui.font = viewer_ui::LoadHudFont(content, !testing);
        if (ui.font.texture.id == GetFontDefault().texture.id) {
            settings.chinese = false;
            if (!testing) menu.error = "No Chinese font found. Using English.";
        }
    }
    if (settings.chinese != ui.chinese) {
        ui.chinese = platform.chinese = settings.chinese;
        platform.status.clear(); // 旧提示是上一种语言，下次请求会按新语言生成。
    }
}

Viewer::~Viewer() {
    if (!testing && !menu.settings.Save(options.app / "viewer_settings.ini"))
        std::fprintf(stderr, "Viewer: unable to save viewer_settings.ini\n");
    if (ui.font.texture.id != GetFontDefault().texture.id) UnloadFont(ui.font);
}

// 人工操作时留在菜单供玩家重试。自动运行没有人处理弹窗，直接让循环以失败码结束。
void Viewer::ReportError(std::string message) {
    std::fprintf(stderr, "Viewer: %s\n", message.c_str());
    if (testing) quit = true;
    else {
        menu.error = std::move(message);
        menu.open = true;
    }
    pending = {};
}

void Viewer::ClearMatchUi() {
    feedback = {};
    gadgets = {};
    wheel_fraction = 0;
    motion = {};
    display = {};
    hud = {};
    pending = {};
    // 大厅配装必须来自服务器名单。本地和直连则在首次能发指令时应用 --weapon。
    initial_weapon = options.weapon_requested && game->config.tactical_gameplay &&
                     (!game->Online() || game->infer_roster) && options.weapon < 32;
    orbit = {};
    suppress_buttons = !testing;
    menu.error.clear();
    menu.open = false;
}

static void DrawTelemetry(const Viewer& v, const MatchFrame& frame) {
    const auto& game = *v.game;
    // 展开记分板或大地图时给它们让出位置。自动验收和握手提示仍沿用原来的显示条件。
    const bool covered = frame.tactical && (v.display.big_map || IsKeyDown(KEY_TAB));
    const bool debug = v.menu.settings.debug && (!covered || v.testing);
    if (!frame.tactical && game.sandbox && (v.testing || debug)) {
        viewer_ui::DrawSandboxTelemetry(v.ui, frame.view, game.sandbox->Authority().tick, v.jitter,
                                        v.smooth, v.show_authority, v.interpolate, FfiSandbox::kOneWayTicks);
    }
    // 握手期间即使没开 F9 也显示连接进度。ACK 是服务端已经确认的输入步号。
    if (game.Online() && (v.testing || debug || game.link->Status() != SIM_NET_CONNECTED)) {
        viewer_ui::DrawNetworkHud(v.ui, frame.view, frame.extras, game.link->Status(), v.displayed_slot,
                                  frame.tactical, v.reload_ms, v.reload_ok);
    } else if (frame.tactical && debug) {
        viewer_ui::DrawPredictionHud(v.ui, frame.view);
    }
}

// 按照地图模式选 HUD。结算按钮刚刚打开菜单的那一帧，不让同一次点击再触发菜单按钮。
static int DrawHudAndMenu(Viewer& v, const MatchFrame& frame, const FrameInput& input,
                          Camera3D camera, MenuAction& action) {
    const auto& game = *v.game;
    if (frame.tactical) {
        // 刚阵亡的这一帧，鼠标可能还在控制战斗镜头。等光标真正释放再让部署屏接收点击。
        const bool interactive = input.interactive && (!v.display.deploy.Active() || (!v.captured && IsWindowFocused()));
        // 沿相机朝向寻找最近的场景表面，结果只供界面显示。
        float range = -1;
        if (v.motion.ads > 0 && v.content.Weapon(v.hud.weapon).category == "launcher") {
            const Ray ray{camera.position, Vector3Normalize(Vector3Subtract(camera.target, camera.position))};
            const float meters = SceneDistance(v, frame.view, ray, 500.f);
            if (meters < 500.f) range = meters;
        }
        const auto selected = viewer_ui::DrawConquestHud(v.ui, v.display, v.hud, frame.view, game.teams,
            game.cooked, camera, v.orbit.yaw, v.menu.settings.rotate_map, v.motion.ads, interactive, frame.extras, range);
        // 每个提示只消费一次，即使下一帧仍在显示横幅，也不重复播放。
        if (std::exchange(v.display.radio_cue, false)) v.audio.Play(Cue::Radio);
        if (std::exchange(v.display.streak_cue, false)) v.audio.Play(Cue::Streak);
        if (selected == TacticalAction::Replay) action = MenuAction::Replay;
        if (selected == TacticalAction::Menu) v.menu.open = true;
    } else {
        viewer_ui::DrawBallisticsHud(v.ui, v.feedback.last_hit, v.feedback.last_collapse_count, frame.view, game.Online());
    }
    if (!v.display.deploy.Active()) DrawTelemetry(v, frame);

    // 窗口验收需要在 EndDrawing 交换缓冲区之前读取画面。-1 表示还要继续等下一帧。
    const int checked = v.options.window_check
        ? v.checker.Observe(frame.view, v.displayed_slot, v.reload_ok, v.reload_ms) : -1;
    if (v.menu.open && !v.testing && !input.interactive) {
        const int self = viewer_ui::ViewIndex(frame.view, frame.local_slot);
        const bool can_redeploy = v.ManualDeploy() && frame.tactical && !v.hud.match_over &&
            !v.display.deploy.BlocksCombat() && self >= 0 && frame.view.player_health[self] > 0;
        action = v.menu.Draw(v.ui, v.platform, v.reload_ms, v.reload_ok, true, game.CoreLocalMatch(), can_redeploy);
    }
    if (IsKeyPressed(KEY_F5)) action = MenuAction::Reload;
    return checked;
}

// 自动验收累计 30 帧有效画面才算通过。走大厅时还得确认配装已经从平台传到对局。
static bool PassedStartup(Viewer& v, const MatchFrame& frame) {
    const auto& game = *v.game;
    const bool connected = !game.Online() || game.link->Status() == SIM_NET_CONNECTED;
    const auto flags = game.map_info.format_version == 1 ? 3 : game.map_info.flag_count;
    const bool assets_ok = game.config.test_scene ? frame.view.building_count == 1 :
        frame.tactical && v.hud.flag_count == flags && frame.view.building_count == game.cooked.building_count;
    const bool check_weapon = !v.options.lobby.empty() ||
        (v.options.weapon_requested && game.config.tactical_gameplay && v.options.weapon < 32);
    const bool loadout_ok = !check_weapon || (frame.tactical && v.hud.weapon == v.options.weapon);
    if (connected && assets_ok && loadout_ok && ++v.startup_frames >= 30) {
        std::printf("Viewer startup PASS | map buildings %u | tactical %d | online %d | flags %u | weapon %u\n",
                    frame.view.building_count, int(frame.tactical), int(game.Online()),
                    unsigned(v.hud.flag_count), unsigned(v.hud.weapon));
        std::fflush(stdout);
        return true;
    }
    if (Clock::now() - game.started > std::chrono::seconds(12)) v.ReportError("Viewer startup timeout");
    return false;
}

// 还没有对局时也要刷新窗口，例如等待大厅发放入场票或显示连接错误。
static MenuAction DrawWaiting(Viewer& v) {
    MenuAction action = MenuAction::None;
    BeginDrawing();
    ClearBackground(Color{19, 26, 33, 255});
    if (v.menu.open && !v.testing)
        action = v.menu.Draw(v.ui, v.platform, v.reload_ms, v.reload_ok, false);
    else
        v.ui.draw(v.platform.status.c_str(), 35, 45, 24, RAYWHITE);
    EndDrawing();
    return action;
}

// 主循环的一轮对应屏幕上的一帧。先把按键交给模拟，再用同一份结果画世界和 HUD。
static int RunViewer(Viewer& v) {
    StartViewer(v);
    while (!v.quit && !WindowShouldClose()) {
        PollLobby(v);
        if (v.quit) break;
        // 在画面开始前统一应用设置，按钮和快捷键就能共享语言、音量和帧率上限。
        if (!v.testing && IsKeyPressed(KEY_F8)) v.menu.settings.chinese = !v.menu.settings.chinese;
        v.ApplySettings();

        MenuAction action = MenuAction::None;
        const auto input = SampleInput(v, action);
        if (v.game) {
            const auto frame = AdvanceGame(v, input.command);
            if (!frame) continue;

            BeginDrawing();
            const auto camera = DrawWorld(v, *frame, input.ads);
            const int checked = DrawHudAndMenu(v, *frame, input, camera, action);
            EndDrawing();

            if (checked != -1) return checked;
            if (v.options.startup_check && PassedStartup(v, *frame)) return 0;
        } else {
            action = DrawWaiting(v);
        }

        // 此时借用的帧视图已经离开作用域，才能安全换局或替换动态库。
        ApplyMenuAction(v, action);
    }
    // 手动关闭窗口是正常退出。自动验收若在拿到成功结果前退出，必须向脚本报告失败。
    return v.testing ? 1 : 0;
}

} // namespace

int main(int argc, char** argv) try {
    const auto options = viewer::ParseOptions(argc, argv);
    const bool network_start = !options.endpoint.empty() || !options.lobby.empty();
    SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_MSAA_4X_HINT);
    InitWindow(network_start ? 900 : 1280, network_start ? 600 : 720, "Sim viewer");
    SetWindowMinSize(800, 540);
    SetExitKey(KEY_NULL); // 让 Esc 交给菜单处理
    int result;
    {
        viewer::Viewer window(options);
        result = viewer::RunViewer(window);
    } // 先保存设置、释放字体和声音，最后才关闭窗口。
    CloseWindow();
    return result;
} catch (const std::exception& e) {
    std::fprintf(stderr, "Viewer: %s\n", e.what());
    return 1;
}
