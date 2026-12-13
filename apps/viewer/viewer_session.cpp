// 从命令行或大厅进入一场对局。F5 只在当前帧画完后执行，避免继续使用旧库的地址。
#include "viewer_state.hpp"
#include "bf_format/swep_format.hpp"
#include "sim/sim_map.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace viewer {

// 大厅冒烟脚本组合使用 --lobby 和 --startup-check。直连验收使用 --connect 和 --window-check。
// 三个独立开关不吃参数。其余选项必须再跟一个值，例如 --token 后面要写十六进制数。
ViewerOptions ParseOptions(int argc, char** argv) {
    ViewerOptions opt;
    std::string weapon_path;
    if (const auto* value = std::getenv("BF_LOBBY_PASSWORD")) opt.password = value;
    for (int i = 1; i < argc; ++i) {
        std::string_view option = argv[i];
        if (option == "--window-check") { opt.window_check = true; continue; }
        if (option == "--startup-check") { opt.startup_check = true; continue; }
        if (option == "--menu") { opt.start_menu = true; continue; }
        if (i + 1 >= argc) throw std::runtime_error("Missing argument value");
        std::string_view v = argv[++i];
        if (option == "--connect") opt.endpoint = v;
        else if (option == "--lobby") opt.lobby = v;
        else if (option == "--user") opt.user = v;
        else if (option == "--password") opt.password = v;
        else if (option == "--weapon") {
            opt.weapon = room::Number<unsigned>(v);
            opt.weapon_requested = true;
        }
        else if (option == "--weapons") weapon_path = v;
        else if (option == "--map") opt.map_path = v;
        else if (option == "--map-id") opt.map_id = v;
        else if (option == "--anim") opt.anim_path = v;
        else if (option == "--token") opt.token = room::Number<uint64_t>(v, 16);
        else throw std::runtime_error("Unknown viewer option");
    }
    if ((!opt.endpoint.empty() && !opt.lobby.empty()) || (!opt.map_id.empty() && !opt.map_path.empty()))
        throw std::runtime_error("Invalid viewer options");

    // 从程序目录找成品，避免在不同工作目录运行时读到不同的清单。
    opt.app = std::filesystem::path(GetApplicationDirectory());
    if (opt.app.filename().empty()) opt.app = opt.app.parent_path();
    const auto assets = opt.app.parent_path() / "cooked_sim_data";
    opt.content.LoadMaps(assets);
    opt.weapons = opt.content.LoadWeapons(assets, weapon_path);
    if (opt.weapon >= opt.content.weapons.size()) throw std::runtime_error("Invalid viewer weapon");

    // 直连不指定地图时仍进门楼靶场。离线默认用新版地图，只有旧版文件时照样能玩。
    if (!opt.map_id.empty()) opt.map_path = opt.content.LocalPath(opt.content.MapIndex(opt.map_id));
    opt.default_map = opt.map_path;
    if (opt.default_map.empty()) {
        const auto path = opt.content.LocalPath(opt.content.default_index);
        if (std::filesystem::is_regular_file(path)) opt.default_map = path;
    }
    return opt;
}

// 老 DLL 可以正常打开，但不认识新版地图。把这一种失败单独交给选图流程处理。
struct UnsupportedMap : std::runtime_error {
    UnsupportedMap() : std::runtime_error("Core could not open the SMAP v2 map") {}
};

// 靶场没有 SMAP 文件。直接用公共头里的两组盒子，保持台阶、斜坡和门楼与碰撞场景一致。
// 这里只画门楼的构件，支撑关系和倒塌判定始终由核心处理。
static void BuildGatehouse(bf_format::SmapData& map) {
    const auto box = [](const sim::SceneBox& b) {
        const auto& c = b.center;
        const auto& h = b.half_extent;
        return bf_format::BoxGeometry{{c.x, c.y, c.z}, {h.x, h.y, h.z}, b.rotation_z_degrees};
    };
    map.format_version = 1;
    for (const auto& b : sim::kTestScene) map.geometry[map.geometry_count++].box = box(b);
    auto& gate = map.buildings[map.building_count++];
    for (const auto& b : sim::kTestGatehouse) gate.pieces[gate.piece_count++].box = box(b);
}

bool Session::ResetLocalMatch() const {
    return CoreLocalMatch() && core->Api().reset_local_match && core->Api().reset_local_match(core->Context());
}

// 先把地图和姿态读成字节交给动态库。空地图对应内置的 Gatehouse 靶场，有地图才开战术模式。
Session::Session(const ViewerOptions& opt, const std::string& map_path, const std::string& anim_path,
        std::string address, uint64_t token, uint64_t expected_crc, int humans, int bots)
    : endpoint(std::move(address)), map(room::ReadBytes(map_path)), anim(room::ReadBytes(anim_path)) {
#if defined(_WIN32)
    const auto library = opt.app / "bf_core.dll";
#elif defined(__APPLE__)
    const auto library = opt.app / "libbf_core.dylib";
#else
    const auto library = opt.app / "libbf_core.so";
#endif
    // 门楼也展开成相同的构件表。渲染、相机和碎块动画就能共用一套遍历逻辑。
    if (map.empty()) BuildGatehouse(cooked);
    else if (!bf_format::ParseSmap(map, cooked)) throw std::runtime_error("Invalid cooked map");
    config.test_scene = map.empty();
    config.tactical_gameplay = !map.empty();
    config.spawn_pos.z = -6.0f;
    core = std::make_unique<bf::net::CoreDllHotReloader>(library, bf::net::CoreClientConfig{.map=map, .anim=anim});
    if (!core->Open()) {
        if (cooked.format_version == 2 && core->LastError() == bf::net::CoreDllError::CreateFailed)
            throw UnsupportedMap{};
        throw std::runtime_error("Failed to load core DLL");
    }
    // 第一条预测指令发出后核心会锁定装备包，所以要在开局和挂接网络之前加载。
    if (core->Api().load_weapons && !opt.weapons.empty()) {
        weapons = opt.weapons;
        if (!core->LoadWeapons(weapons))
            throw std::runtime_error("Invalid weapon pack");
    }
    if (!core->Api().get_map_info || !core->Api().get_map_info(core->Context(), &map_info)) {
        map_info.crc64 = core->Api().get_map_crc64(core->Context());
        map_info.format_version = cooked.format_version;
        map_info.flag_count = cooked.flag_count;
        for (unsigned i = 0; i < cooked.flag_count; ++i) map_info.flag_radii[i] = cooked.flags[i].radius_m;
    }
    if (endpoint.empty()) StartOffline();
    else Connect(token, expected_crc, humans, bots);
    started = Clock::now();
}

// 界面只留数值副本，换 DLL 后不会继续访问旧库的内存。老库没有新接口时只展示内置装备。
void Session::ReadWeapons(std::vector<viewer_ui::ViewerWeapon>& entries) const {
    auto count = entries.size();
    if (core->Api().get_weapon_count) count = core->Api().get_weapon_count(core->Context());
    else if (weapons.empty()) count = bf_format::kLegacyWeapons.size();
    if (!count || count > SIM_MAX_WEAPONS) throw std::runtime_error("Weapon catalog mismatch");
    entries.resize(std::min(entries.size(), count));
    if (core->Api().get_weapon_info) {
        for (unsigned i = 0; i < entries.size(); ++i) {
            if (!core->Api().get_weapon_info(core->Context(), std::uint8_t(i), &entries[i].info))
                throw std::runtime_error("Missing weapon info");
        }
    }
    const auto crc = core->Api().get_weapons_crc64 ? core->Api().get_weapons_crc64(core->Context()) : 0;
    std::printf("Viewer weapons=%zu | WeaponsCRC64=%016llx\n", entries.size(), static_cast<unsigned long long>(crc));
}

// 本地战术对局由核心同时扮演两端。若资源或入口不全，则在查看器内用沙盘模拟服务端。
void Session::StartOffline() {
    if (!map.empty() && !anim.empty() && core->Api().start_local_match && core->Api().reset_local_match) {
        if (!core->Api().start_local_match(core->Context(), map.data(), map.size(), anim.data(), anim.size()))
            throw std::runtime_error("Core could not start the offline tactical match");
        teams.core_local = true;
        gadget_id = 2; // 内置本地对局的 0 号玩家固定装备破片手雷。
    } else {
        sandbox = std::make_unique<FfiSandbox>(config, 16, map, anim, *core, weapons);
    }
    std::printf("Offline MapCRC64=%016llx | buildings=%zu\n",
        static_cast<unsigned long long>(core->Api().get_map_crc64(core->Context())), map.empty() ? 1 : cooked.building_count);
    std::fflush(stdout);
}

// 直连和大厅入场都走这里。CRC 是地图内容的校验值，双方地图不一致就不能用同一份坐标。
void Session::Connect(uint64_t token, uint64_t expected_crc, int humans, int bots) {
    const auto split = endpoint.rfind(':');
    if (split == endpoint.npos || split == 0) throw std::runtime_error("Enter a server address as IP:port");
    const auto port = room::Number<uint16_t>(std::string_view(endpoint).substr(split + 1));
    auto host = std::string_view(endpoint).substr(0, split);
    if (host.starts_with('[') && host.ends_with(']')) host = host.substr(1, host.size() - 2);
    if (host.empty() || !port) throw std::runtime_error("Invalid server address or port");
    const auto crc = core->Api().get_map_crc64(core->Context());
    if (expected_crc && expected_crc != crc) throw std::runtime_error("Lobby map CRC differs from local cooked map");
    link = std::make_unique<bf::net::UdpClientLink>(host, port, token, crc);
    if (!link->IsOpen() || !core->AttachNetwork(link->Hooks(), config.test_scene ? nullptr : link->TacticalFetch()))
        throw std::runtime_error("UDP client initialization failed");
    teams.online = true;
    teams.humans = std::max(2, humans);
    infer_roster = bots < 0;
    teams.bot_start = SIM_MAX_PLAYERS - std::max(0, bots);
}

// 本机平滑和远端插值都交给核心控制。人为抖动用于离线沙盘，真实网络路径只更新显示选项。
void Session::SetOptions(bool smooth, bool interpolate, bool jitter) {
    core->Api().set_render_options(core->Context(), smooth, interpolate);
    if (sandbox) sandbox->SetJitter(jitter);
}

// 有些核心版本没有额外的界面数据。此时尽量从沙盘或网络快照补齐，未知的延迟用负数表示。
SimLocalUiExtras Session::UiExtras() const {
    SimLocalUiExtras extras{};
    if (!core->Api().get_ui_extras || !core->Api().get_ui_extras(core->Context(), &extras)) {
        extras.rtt_ms = -1.f;
        extras.squad_next_slot = UINT8_MAX;
        if (sandbox) {
            extras.slide_cooldown = sandbox->Authority().tactical.slide_cooldown;
            extras.respawn_ticks = sandbox->Authority().respawn_timer_ticks;
        } else if (link) {
            if (const auto* snapshot = link->LatestTactical()) {
                extras.slide_cooldown = snapshot->local.slide_cooldown;
                extras.respawn_ticks = snapshot->respawn_ticks;
            }
        }
    }
    // UDP 连接由宿主持有，换过动态库也能继续读它统计的延迟和流量。
    if (link) {
        const auto stats = link->Stats();
        extras.rtt_ms = link->RttMs();
        extras.rx_kbps = stats.rx_kbps_rolling;
        extras.tx_kbps = stats.tx_kbps_rolling;
        extras.dropped_packets = static_cast<uint32_t>(std::min<uint64_t>(stats.dropped_sim_packets, UINT32_MAX));
    }
    return extras;
}

// ---------- 选图、进房和更换会话 ----------

// 先准备好新会话，加载失败时原对局还能用。bots 为 -1 表示直连没有大厅名单，需要自行观察。
static bool Enter(Viewer& v, std::string address, std::string map, uint64_t key,
                  uint64_t crc = 0, int humans = 2, int bots = -1,
                  std::string mode = {}, int ticket_team = -1) {
    try {
        std::string animation = v.options.anim_path;
        if (animation.empty() && !map.empty()) {
            // v1 的动作包在地图旁边，v2 地图放进了 maps 子目录，仍共用上一级的动作包。
            const auto dir = std::filesystem::path(map).parent_path();
            for (const auto& folder : {dir, dir.parent_path()}) {
                const auto file = folder / "bf_tactical.simanim";
                if (std::filesystem::is_regular_file(file)) {
                    animation = file.string();
                    break;
                }
            }
        }
        const auto create = [&] {
            return std::make_unique<Session>(v.options, map, animation, address, key, crc, humans, bots);
        };
        std::unique_ptr<Session> next;
        try {
            next = create();
        } catch (const UnsupportedMap&) {
            // 只有离线自动选图可以重试一次。直连、房票和显式 --map 都必须保留原文件。
            const bool explicit_file = v.options.map_id.empty() && map == v.options.map_path;
            if (!address.empty() || explicit_file) throw;
            const auto& maps = v.content.maps;
            const auto entry = std::find_if(maps.begin(), maps.end(), [&](const auto& m) { return m.smap_v2_path == map; });
            if (entry == maps.end() || !std::filesystem::is_regular_file(entry->legacy_v1_path)) throw;
            map = entry->legacy_v1_path;
            next = create();
        }
        auto weapons = v.options.content.weapons;
        next->ReadWeapons(weapons);
        if (v.options.weapon >= weapons.size()) throw std::runtime_error("Weapon unavailable in this core");
        next->SetOptions(v.smooth, v.interpolate, v.jitter);
        v.content.SetCurrent(next->map_info.crc64, map);
        // 房票或房间列表给出本局模式。没有覆盖值时，先读烘焙地图，老地图再用清单默认值。
        if (mode.empty()) mode = next->cooked.default_mode;
        if (next->Online()) v.platform.SetRoomMode(v.content, v.menu.base, mode);
        else v.content.SetMode(mode);
        next->ticket_team = ticket_team;
        if (next->Online() && !next->infer_roster && unsigned(v.platform.gadget) < v.content.gadgets.size())
            next->gadget_id = unsigned(v.platform.gadget);
        v.content.weapons = std::move(weapons);
        if (v.content.current_index) v.menu.map_index = *v.content.current_index;
        v.game = std::move(next);
        v.current_map = std::move(map);
        v.ClearMatchUi();
        v.displayed_slot = -1;
        v.reload_ok = true;
        v.reload_ms = 0;
        SetWindowTitle(address.empty() ? "Sim viewer | Offline sandbox" : "BF UDP | connecting");
        return true;
    } catch (const std::exception& e) {
        v.ReportError(e.what());
        return false;
    }
}

// 直连和离线都能马上创建对局。命令行自动进大厅时，先登录，余下步骤在每帧 PollLobby 中接力。
void StartViewer(Viewer& v) {
    const auto& opt = v.options;
    if (!opt.lobby.empty() && (!opt.start_menu || v.testing)) {
        if (v.menu.password.empty()) v.menu.password = "local-demo-" + v.menu.user;
        v.platform.Login(v.menu.base, v.menu.user, v.menu.password);
        v.launch = Launch::Login;
    } else {
        Enter(v, opt.endpoint, opt.endpoint.empty() ? opt.default_map : opt.map_path, opt.token);
        if (opt.start_menu && !v.testing) v.menu.open = true;
    }
    v.lobby_deadline = Clock::now() + std::chrono::seconds(45);
}

// Poll 只取已经完成的请求。后台还在等网络时，窗口照常刷新。自动验收最多等大厅 45 秒。
void PollLobby(Viewer& v) {
    auto& platform = v.platform;
    platform.Poll();
    // 平台确认退场后才断开对应的大厅对局。离线和手动直连不依赖登录状态。
    if (std::exchange(platform.left_match, false) && v.game && v.game->Online() && !v.game->infer_roster) {
        v.game.reset();
        v.display = {};
        v.hud = {};
        v.menu.open = true;
        SetWindowTitle("Sim viewer | Lobby");
    }
    if (!platform.error.empty() && (v.launch != Launch::Idle || !v.menu.open)) {
        v.ReportError(platform.error);
        v.launch = Launch::Idle;
        platform.error.clear();
    }
    if (v.testing && v.launch != Launch::Idle && Clock::now() > v.lobby_deadline)
        v.ReportError("Lobby startup timed out");
    if (v.quit) return;

    if (!platform.busy && v.launch == Launch::Login && platform.authenticated) {
        platform.Save(v.options.weapon);
        v.launch = Launch::Save;
    } else if (!platform.busy && v.launch == Launch::Save) {
        v.menu.SyncLoadout(platform);
        platform.Find(1, 24, v.options.map_id);
        v.launch = Launch::Ticket;
    }
    // 手动匹配和自动匹配共用一张入场票。取出后立即清空，避免下一帧重复连接。
    if (platform.ticket) {
        const auto ticket = std::move(*platform.ticket);
        platform.ticket.reset();
        v.launch = Launch::Idle;
        // 平台可以为同一张图签发新版或旧版票。优先按校验值反查文件，连接前还会再核对实际内容。
        auto path = v.content.TicketPath(ticket.crc);
        if (path.empty() || !std::filesystem::is_regular_file(path)) path = v.options.default_map;
        if (!ticket.crc || path.empty()) v.ReportError("Missing lobby map or CRC");
        else Enter(v, ticket.endpoint, path, ticket.token, ticket.crc, ticket.humans, ticket.bots,
                   ticket.mode_id, ticket.team_id);
    }
}

// F5 更换核心动态库。客户端可以恢复检查点，核心自己主持的本地对局还需要重建服务端世界。
static void ReloadCore(Viewer& v) {
    if (!v.game) return;
    const auto start = Clock::now();
    const bool fresh_match = v.game->CoreLocalMatch();
    // 公共加载器已经缓存装备包、网络回调和角色槽号。重载后重新从 Api() 取函数指针。
    v.reload_ok = fresh_match ? Enter(v, "", v.current_map, v.options.token) : v.game->core->ReloadNow();
    v.reload_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    if (v.game->Online()) std::printf("F5 slot %u ", unsigned(v.game->link->Slot()));
    else std::printf("F5 offline ");
    std::printf("%s in %.2f ms\n", !v.reload_ok ? "failed" : fresh_match ? "match restarted" : "restored", v.reload_ms);
    std::fflush(stdout);
    if (!v.reload_ok && !fresh_match) v.ReportError("Core reload failed. Check bf_core and retry.");
}

static void RestartOffline(Viewer& v, const std::string& map) {
    if (v.game && v.current_map == map && v.game->ResetLocalMatch()) v.ClearMatchUi();
    else Enter(v, "", map, v.options.token);
}

// 结算页的“再来一局”要分三种情况。离线可原地重置，大厅需要重新排队，直连可复用地址。
void ApplyMenuAction(Viewer& v, MenuAction action) {
    const auto& opt = v.options;
    switch (action) {
    case MenuAction::Replay:
        if (!v.game->Online()) {
            RestartOffline(v, v.current_map);
        } else if (!v.game->infer_roster) {
            v.menu.open = true;
            v.platform.Find(v.menu.humans, v.menu.bots, v.content.CurrentMap().map_id,
                            v.content.CurrentMode().id, v.menu.squad_id);
        } else {
            Enter(v, v.game->endpoint, v.current_map, opt.token, 0, 2, -1, v.content.CurrentMode().id);
        }
        break;
    case MenuAction::Restart:
        RestartOffline(v, v.content.LocalPath(v.menu.map_index));
        break;
    case MenuAction::Connect: {
        // 直连没有大厅票据。显式的旧版路径和当前已选地图都要保留，握手时由服务器核对 CRC。
        std::string path;
        if (v.menu.direct_crc) {
            // 同名地图的新版、旧版不能混用。公开房间只提供地址，直连仍用命令行指定的令牌。
            path = v.content.TicketPath(v.menu.direct_crc);
            if (path.empty()) {
                v.ReportError(v.ui.label("Room map unavailable locally.", "本机没有对应版本的房间地图。"));
                break;
            }
        } else if (v.menu.direct_cooked) {
            path = v.content.LocalPath(v.menu.map_index);
            if (v.menu.direct_mode_id.empty() && !v.current_map.empty() &&
                (!v.content.current_index || *v.content.current_index == v.menu.map_index))
                path = v.current_map;
        }
        Enter(v, v.menu.endpoint, path, opt.token, v.menu.direct_crc, 2, -1, v.menu.direct_mode_id);
        break;
    }
    case MenuAction::Redeploy:
        // 和普通的“继续游戏”一样关闭菜单。确认位另存一帧，避免鼠标切换时被清掉。
        v.display.deploy.buttons = SIM_BTN_DEPLOY_CONFIRM;
        [[fallthrough]];
    case MenuAction::Resume:
        v.menu.open = false;
        v.suppress_buttons = true;
        break;
    case MenuAction::Reload: ReloadCore(v); break;
    case MenuAction::Quit: v.quit = true; break;
    case MenuAction::None: break;
    }
}


// 服务器第一次分配槽位时才调整窗口与朝向。双窗口验收中，两个角色需要面对面开始。
static void UpdateOnlineSlot(Viewer& v, bool tactical) {
    auto& game = *v.game;
    const auto* snapshot = game.link->LatestTactical();
    if (game.infer_roster && snapshot) game.teams.ObserveDirect(snapshot->base);
    const int slot = game.link->Slot();
    if (slot >= SIM_MAX_PLAYERS || slot == v.displayed_slot) return;
    if (!game.infer_roster) game.teams.SetTicket(slot, game.ticket_team, v.content.CurrentMode().squad_size);
    v.displayed_slot = slot;
    if (!tactical) v.orbit.yaw = slot == 1 ? -0.25f * kTurn : 0.25f * kTurn;
    const int monitor = GetCurrentMonitor();
    if (slot <= 1 && 2 * (GetScreenWidth() + 16) <= GetMonitorWidth(monitor)) {
        const auto origin = GetMonitorPosition(monitor);
        const int x = int(origin.x) + GetMonitorWidth(monitor) / 2 + (slot == 0 ? -GetScreenWidth() - 12 : 12);
        SetWindowPosition(x, int(origin.y) + (GetMonitorHeight(monitor) - GetScreenHeight()) / 2);
    }
    SetWindowTitle(TextFormat("BF UDP | slot %d | %s", slot, game.endpoint.c_str()));
    std::printf("UDP slot %d, MapCRC64 %016llx\n", slot,
                static_cast<unsigned long long>(game.core->Api().get_map_crc64(game.core->Context())));
    std::fflush(stdout);
}

// 如果核心或网络失效，这一帧没有可画的数据。返回空值，让主循环回到菜单或结束验收。
static std::optional<MatchFrame> DropSession(Viewer& v, const char* reason) {
    v.game.reset();
    v.ReportError(reason);
    return std::nullopt;
}

std::optional<MatchFrame> AdvanceGame(Viewer& v, const SimInputCmd& command) {
    auto& game = *v.game;
    auto& core = *game.core;
    if (!core.IsLoaded()) return DropSession(v, "Core unavailable. Restart the sandbox or reconnect.");

    // 拖动窗口或停在断点时可能积压很长时间。单帧最多算 0.25 秒，避免一次补太多步。
    // 离线打开菜单时暂停模拟。线上仍需收包和对时，菜单只拦截玩家操作。
    const float dt = std::min(GetFrameTime(), 0.25f);
    const float step_dt = v.menu.open && !game.Online() ? 0.f : dt;
    const auto* view = game.sandbox ? &game.sandbox->Frame(core, step_dt, command)
                                    : core.Api().tick_and_interpolate(core.Context(), step_dt, &command);
    if (!view) return DropSession(v, "The core could not produce a frame. Reconnect or restart.");
    if (view->submitted_input_count) {
        v.pending = {};
        if (command.button_mask & SIM_BTN_SELECT_WEAPON) v.initial_weapon = false;
    }

    if (game.Online()) {
        const auto state = game.link->Status();
        if (state == SIM_NET_REJECTED)
            return DropSession(v, "Server rejected handshake. Check token and map CRC.");
        if (state != SIM_NET_CONNECTED && Clock::now() - game.started > std::chrono::seconds(12))
            return DropSession(v, "Server did not respond. Check the address and port.");
    }

    // slot 是角色的固定编号，和本帧数组中的排列无关。战术模式下可以切换控制对象，要以 HUD 为准。
    const bool tactical = core.Api().get_match_hud && core.Api().get_match_hud(core.Context(), &v.hud);
    const auto extras = game.UiExtras();
    const int local_slot = tactical ? v.hud.local_slot_id : game.Online() ? game.link->Slot() : 0;
    if (game.Online()) UpdateOnlineSlot(v, tactical);
    if (tactical && v.ManualDeploy()) {
        viewer_ui::UpdateDeployment(v.display, v.hud, *view, extras, command.button_mask, step_dt);
    } else {
        v.display.deploy = {};
    }
    const MatchFrame frame{*view, tactical, extras, local_slot};
    UpdateFeedback(v, frame, step_dt);
    return frame;
}

} // namespace viewer
