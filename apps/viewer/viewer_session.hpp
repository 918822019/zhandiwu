#pragma once

// 会话持有地图、动态库和网络连接。其他模块每帧只借用一次渲染视图。
#include "../ffi_sandbox.hpp"
#include "core_dll_hot_reloader.hpp"
#include "udp_client_link.hpp"
#include "bf_format/smap_format.hpp"
#include "viewer_hud.hpp"

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace viewer {

using Clock = std::chrono::steady_clock;
using viewer_ui::ViewerContent;
using viewer_ui::ViewerTeams;

// 启动参数只在进窗口前读一次。之后玩家修改菜单不会改变自动验收使用的预期值。
struct ViewerOptions {
    bool window_check = false, startup_check = false, start_menu = false;
    std::string endpoint, lobby, user = "player1", password, map_path, map_id, anim_path;
    unsigned weapon = 0;
    bool weapon_requested = false;
    uint64_t token = SIM_DEFAULT_CONNECT_TOKEN;
    std::filesystem::path app;
    std::string default_map;
    ViewerContent content;
    std::vector<std::byte> weapons;

    bool Testing() const { return window_check || startup_check; }
};

ViewerOptions ParseOptions(int argc, char** argv);

// Session 只管一场对局。关闭或更换它以后，核心借给窗口的所有指针也随之失效。
struct Session {
    sim::WorldConfig config;
    bf_format::SmapData cooked{};
    ViewerTeams teams;
    int ticket_team = -1; // 只有个人入场票可以确认本人的阵营，直连时仍按槽位推算。
    bool infer_roster = false;
    std::string endpoint;
    std::vector<std::byte> map, anim;
    std::span<const std::byte> weapons;
    SimMapInfo map_info{};
    // C++ 按声明的逆序释放成员。先卸掉会调用网络回调的核心，再销毁回调需要的 link。
    std::unique_ptr<bf::net::UdpClientLink> link;
    std::unique_ptr<bf::net::CoreDllHotReloader> core;
    std::unique_ptr<FfiSandbox> sandbox;
    // 大厅房票确认后冻结本局道具。进入军械库修改下一局配装时，当前对局仍使用旧值。
    unsigned gadget_id = 0;
    Clock::time_point started;
    // 会话存在网络链路就进入联网流程。这只能区分运行模式，握手是否完成还要检查链路状态。
    bool Online() const { return bool(link); }
    bool CoreLocalMatch() const { return !link && !sandbox; }

    Session(const ViewerOptions& opt, const std::string& map_path, const std::string& anim_path,
            std::string address, uint64_t token, uint64_t expected_crc, int humans, int bots);
    void ReadWeapons(std::vector<viewer_ui::ViewerWeapon>& entries) const;
    void SetOptions(bool smooth, bool interpolate, bool jitter);
    SimLocalUiExtras UiExtras() const;
    bool ResetLocalMatch() const;

private:
    void StartOffline();
    void Connect(uint64_t token, uint64_t expected_crc, int humans, int bots);
};

// view 引用核心内存，下一次推进或更换核心后就不能再用。所以只在本帧使用，不存进 Viewer。
struct MatchFrame {
    const SimRenderView& view;
    bool tactical;
    SimLocalUiExtras extras;
    int local_slot;
};

struct Viewer;
void StartViewer(Viewer& v);
void PollLobby(Viewer& v);
std::optional<MatchFrame> AdvanceGame(Viewer& v, const SimInputCmd& command);

} // namespace viewer
