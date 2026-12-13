#pragma once

// 大厅数据通道。后台一次只跑一个 HTTP 请求，所有按钮状态和返回数据都由窗口线程在 Poll 中更新。
// 如果想跟着走一遍自动匹配，可以依次读 Login、Save、Find、ReadTicket。
#include "../viewer_content.hpp"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace viewer_ui {

struct RoomTicket {
    std::string endpoint;
    uint64_t token{}, crc{};
    int humans{}, bots{};
    std::string mode_id;
    int team_id = -1;
};

struct CareerData {
    // 先保存原始记录。切换语言时用当前目录重新查名字，不必再向平台请求一次。
    struct Match {
        std::string map, mode_id;
        bool won;
        unsigned duration_sec, kills, deaths, headshots, captures, buildings;
    };
    uint64_t matches{}, wins{}, kills{}, deaths{}, headshots{}, captures{}, buildings{};
    std::vector<Match> recent;
};

struct Ranking {
    std::string name;
    unsigned rank, matches, wins, kills, deaths, captures;
    double kd;
};

// 房间列表能提供直连地址，但没有个人入场票。是否允许直连由该房间的服务器决定。
struct RoomList {
    struct Row {
        std::string map, mode_id, endpoint;
        unsigned port, humans, bots;
        uint64_t crc{};
    };
    unsigned queued{};
    std::vector<Row> active;
};

// 刷新目录只核对平台支持哪些内容。文件路径仍由本机清单提供，不能让网络响应指定本机要打开的文件。
struct LobbyCatalog {
    std::vector<std::string> weapon_slugs, map_ids;
    std::vector<ViewerMode> modes;
    std::optional<ViewerFactions> factions;
    std::optional<ViewerItems> gadgets, perks;

    bool HasWeapon(std::size_t id, std::string_view slug) const;
    bool HasMap(std::string_view id) const;
    bool HasMode(std::string_view id) const;
    bool HasGadget(unsigned id, std::string_view slug) const;
    bool HasPerk(unsigned mask, std::string_view slug) const;
};

// 大厅 HTTP 与局内 UDP 各自负责不同阶段。这里登录、存配装、排队并领取入场票，真正的对局连接随后交给 Viewer 主循环建立。
class LobbyClient {
    enum class Request { Login, Logout, Save, Enqueue, Ticket, Cancel, Leave, History, Rooms, Leaderboard, Catalog };
    using Clock = std::chrono::steady_clock;
    std::future<std::string> response;
    Request request = Request::Login;
    Clock::time_point next_poll{};
    std::string base_url, login_name, session;
    std::string catalog_address, requested_mode;
    LobbyCatalog catalog;
    std::size_t catalog_index{};
    bool catalog_partial{};
    int min_humans{}, fill_bots{};
    bool cancelling{};

    // 后台任务只收发字节。下面的函数都在窗口线程解析和更新状态。
    const char* label(const char* en, const char* zh) const { return chinese ? zh : en; }

    static bool Public(Request kind);
    void Send(Request kind, const std::string& route, std::string method, std::string body = {});
    bool Available(bool need_session = true);
    void ReadLoadout(const std::string& json);
    void ReadTicket(const std::string& json);
    void SendCancel();
    void ReadCatalog(std::string_view json);
    void NextCatalog();
    void ClearSession();

public:
    // 只有 Poll 收到响应后，这些供菜单读取的字段才换成平台返回的新值。
    bool busy{}, queued{}, authenticated{}, chinese{}, left_match{};
    std::string rooms_address, leaderboard_address;
    std::optional<RoomList> rooms;
    int weapon{}, gadget{}, perks{};
    std::string status, error;
    CareerData career;
    std::vector<Ranking> leaderboard;
    std::optional<RoomTicket> ticket;

    bool MatchesLogin(std::string_view address, std::string_view user) const;

    ~LobbyClient();
    void Login(std::string base, const std::string& name, const std::string& password);
    void Leave();
    void Logout();
    void Save(int selected);
    void Save(int selected, int selected_gadget, int selected_perks);
    void Find(int humans, int bots, std::string map_id = {}, std::string mode_id = {}, std::string squad_id = {});
    void Cancel();
    void FetchRooms(std::string address);
    void FetchCatalog(std::string address);
    const LobbyCatalog* CatalogFor(std::string_view address) const;
    void SetRoomMode(ViewerContent& content, std::string_view address, std::string_view id) const;
    void Leaderboard(std::string address, std::string_view sort = "kills");
    void History();

    // 每帧调用一次。请求尚未返回时立刻让主循环继续画图。
    void Poll();
};

} // namespace viewer_ui
