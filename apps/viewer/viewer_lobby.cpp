// 大厅客户端只接触 HTTP 数据。入场票交给会话模块，再由它建立 UDP 连接。
#include "viewer_lobby.hpp"

#include "../room_control.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace viewer_ui {
namespace {
// 六份目录按顺序请求。缺少其中一份时，继续读取后面的目录，尤其要兼容没有道具、技能接口的旧平台。
struct CatalogRoute { const char* path; const char* format; };
constexpr std::array<CatalogRoute,6> catalogs{{
    {"catalog/weapons", "SWEP_CATALOG v1"}, {"catalog/maps", "MAPS_MANIFEST v1"},
    {"catalog/modes", "MODES_CATALOG v1"}, {"catalog/factions", "FACTIONS_CATALOG v1"},
    {"catalog/gadgets", "GADGETS_CATALOG v1"}, {"catalog/perks", "PERKS_CATALOG v1"}
}};
} // namespace

// 一个响应中可能有两个 matches，分别是生涯总场数和逐场列表。按层读取才能分清它们。
// string_view 只是指向原文的窗口，离开 Poll 前要把需要长期保存的字段复制出来。
namespace lobby_json {
// 旧版房间列表没有服务器地址。只借用平台网址里的主机部分，端口必须取房间自己的。
static std::string PlatformHost(std::string_view address) {
    if (const auto scheme = address.find("://"); scheme != address.npos) address.remove_prefix(scheme+3);
    address = address.substr(0, address.find_first_of("/?#"));
    if (address.starts_with('[')) return std::string(address.substr(0, address.find(']')+1));
    return std::string(address.substr(0, address.find(':')));
}

static std::string Endpoint(std::string host, unsigned port) {
    if (host.empty() || !port || port > 65535) return {};
    if (host.find(':') != host.npos && !host.starts_with('[')) host = "[" + host + "]";
    return host + ":" + std::to_string(port);
}

// 平台把正在排队的人数和已开局的房间分开返回。同一份回复解析完成后再整体交给菜单。
static RoomList Rooms(std::string_view json, std::string_view address) {
    RoomList data;
    data.queued = room::Number<unsigned>(Member(json, "queued_players"));
    const auto fallback_host = PlatformHost(address);
    ForEachRow(Member(json, "active_rooms"), [&](std::string_view row) {
        const auto number = [&](const char* key) { return room::Number<unsigned>(Member(row, key)); };
        const auto port = number("port");
        auto host = OptionalText(row, "server_ip");
        if (host.empty() || host == "0.0.0.0" || host == "::") host = fallback_host;
        const auto crc = OptionalText(row, "map_crc64");
        data.active.push_back({Text(row, "map_name"), OptionalText(row, "mode_id", "conquest_standard"),
                               Endpoint(host, port), port, number("humans"), number("bots"),
                               crc.empty() ? 0 : room::Number<uint64_t>(crc, 16)});
    });
    return data;
}

// 先读账号累计统计，再读逐场记录。平台用模拟步计时，每 60 步换算成一秒。
static CareerData Career(std::string_view json) {
    const auto summary = Member(json, "career");
    const auto count = [&](const char* key) { return room::Number<uint64_t>(Member(summary, key)); };
    CareerData data{count("matches"), count("wins"), count("kills"), count("deaths"),
                    count("headshots"), count("captures"), count("buildings_broken"), {}};
    ForEachRow(Member(json, "matches"), [&](std::string_view row) {
        const auto number = [&](const char* key) { return room::Number<unsigned>(Member(row, key)); };
        data.recent.push_back({Text(row, "map_name"), OptionalText(row, "mode_id", "conquest_standard"),
                               Member(row, "won") == "true", number("duration_ticks")/60, number("kills"),
                               number("deaths"), number("headshots"), number("captures"), number("buildings_broken")});
    });
    return data;
}

// 直接保留平台给出的名次，避免同分时各台电脑排出不同顺序。零死亡时与平台一样按 1 计算。
static std::vector<Ranking> Leaderboard(std::string_view json) {
    std::vector<Ranking> result;
    ForEachRow(Member(json, "players"), [&](std::string_view row) {
        const auto number = [&](const char* key) { return room::Number<unsigned>(Member(row, key)); };
        const auto kills = number("kills"), deaths = number("deaths");
        result.push_back({Text(row, "username"), number("rank"), number("matches"), number("wins"),
                          kills, deaths, number("captures"), double(kills)/std::max(1u, deaths)});
    });
    return result;
}
} // namespace lobby_json

bool LobbyCatalog::HasWeapon(std::size_t id, std::string_view slug) const {
    return id < weapon_slugs.size() && weapon_slugs[id] == slug;
}

bool LobbyCatalog::HasMap(std::string_view id) const {
    return std::find(map_ids.begin(), map_ids.end(), id) != map_ids.end();
}

// 旧平台缺少新增目录时，仍然可以使用本地选项。
bool LobbyCatalog::HasMode(std::string_view id) const {
    return modes.empty() || std::any_of(modes.begin(), modes.end(), [&](const auto& item) { return item.id == id; });
}

bool LobbyCatalog::HasGadget(unsigned id, std::string_view slug) const {
    return !gadgets || (id < gadgets->size() && (*gadgets)[id].slug == slug);
}

bool LobbyCatalog::HasPerk(unsigned mask, std::string_view slug) const {
    return !perks || std::any_of(perks->begin(), perks->end(), [&](const auto& item) {
        return item.id == mask && item.slug == slug;
    });
}

// 目录和房间列表都能在登录前刷新。这些请求不带登录令牌，也不会因返回 401 而清除其他平台的登录状态。
bool LobbyClient::Public(Request kind) {
    return kind == Request::Rooms || kind == Request::Leaderboard || kind == Request::Catalog;
}

// 把本次请求的地址、正文和会话令牌按值交给后台任务，绘制线程用 future 检查结果，从而能在平台回复前继续刷新窗口。
void LobbyClient::Send(Request kind, const std::string& route, std::string method, std::string body) {
    request = kind;
    busy = true;
    try {
        const bool guest = Public(kind);
        const auto& address = kind == Request::Rooms ? rooms_address :
                              kind == Request::Leaderboard ? leaderboard_address :
                              kind == Request::Catalog ? catalog_address : base_url;
        response = std::async(std::launch::async,
            [url = address + "/api/v1/" + route, method = std::move(method),
             body = std::move(body), token = guest ? std::string{} : session] {
                return room::Http(url, method, body, token);
            });
    } catch (const std::exception& e) {
        busy = queued = cancelling = false;
        status.clear();
        error = e.what();
    }
}

// 发起新请求前先检查是否已有请求在途。登录不需要旧会话，配装和生涯查询则要等到登录成功。
bool LobbyClient::Available(bool need_session) {
    if (busy) return false;
    error.clear();
    if (need_session && !authenticated) {
        error = label("Sign in to the lobby first.", "请先登录大厅。");
        return false;
    }
    return true;
}

// 提取平台已经保存的武器、装备和技能编号。只改主武器时仍要回传其余两项，避免把其他配置抹掉。
void LobbyClient::ReadLoadout(const std::string& json) {
    // 三个字段都读成功后再更新。响应中途出错时，继续显示上次完整保存的配装。
    const auto saved_weapon = room::Number<int>(room::Field(json, "primary_weapon_id"));
    const auto saved_gadget = room::Number<int>(room::Field(json, "gadget_id"));
    const auto saved_perks = room::Number<int>(room::Field(json, "perk_flags"));
    weapon = saved_weapon;
    gadget = saved_gadget;
    perks = saved_perks;
}

// queued 表示仍在等人，稍后再查票；ready 才从响应取服务器地址、端口、入场令牌和地图校验值，交给连接流程。
void LobbyClient::ReadTicket(const std::string& json) {
    const auto state = room::Field(json, "status");
    if (state == "queued") {
        status = label("Waiting for players...", "正在等待玩家...");
        next_poll = Clock::now() + std::chrono::milliseconds(300);
        return;
    }
    if (state != "ready")
        throw std::runtime_error("Matchmaking returned " + std::string(state));
    // 旧版入场票不含模式和队伍。模式可沿用入队选择，队伍由查看器根据槽位推断。
    const auto team = lobby_json::FindMember(json, "team_id");
    const int team_id = team == "0" ? 0 : team == "1" ? 1 : -1;
    const auto host = lobby_json::OptionalText(json, "server_ip", lobby_json::PlatformHost(base_url));
    const auto endpoint = lobby_json::Endpoint(host, room::Number<unsigned>(room::Field(json, "server_port")));
    if (endpoint.empty()) throw std::runtime_error("Invalid room address");
    ticket = RoomTicket{endpoint,
                        room::Number<uint64_t>(room::Field(json, "connect_token"), 16),
                        room::Number<uint64_t>(room::Field(json, "map_crc64"), 16),
                        min_humans, fill_bots, lobby_json::OptionalText(json, "mode_id", requested_mode), team_id};
    queued = false;
    status = label("Room ready.", "房间已就绪。");
}

// 在原会话上向平台发出退队请求，和其他大厅操作走同一异步请求及错误处理流程。
void LobbyClient::SendCancel() {
    Send(Request::Cancel, "matchmaking/cancel", "POST", "{}");
}

// 目录只提供可选编号、名称和显示规则。绝不使用网络回复中的文件路径打开本机文件。
void LobbyClient::ReadCatalog(std::string_view json) {
    using namespace lobby_json;
    if (Text(json, "format") != catalogs[catalog_index].format)
        throw std::runtime_error("Unknown catalog format");
    switch (catalog_index) {
    case 0: {
        std::vector<std::string> slugs;
        ForEachRow(Member(json, "weapons"), [&](std::string_view row) {
            const auto id = room::Number<std::size_t>(Member(row, "id"));
            const auto slug = Text(row, "slug");
            if (slug.empty() || id != slugs.size() || id >= SIM_MAX_WEAPONS)
                throw std::runtime_error("Invalid catalog weapon ID");
            slugs.push_back(slug);
        });
        if (slugs.empty()) throw std::runtime_error("Empty weapon catalog");
        catalog.weapon_slugs = std::move(slugs);
        break;
    }
    case 1: {
        std::vector<std::string> ids;
        ForEachRow(Member(json, "maps"), [&](std::string_view row) {
            const auto id = Text(row, "map_id");
            if (id.empty()) throw std::runtime_error("Invalid catalog map ID");
            ids.push_back(id);
        });
        if (ids.empty()) throw std::runtime_error("Empty map catalog");
        catalog.map_ids = std::move(ids);
        break;
    }
    case 2: catalog.modes = Modes(json); break;
    case 3: catalog.factions = Factions(json); break;
    case 4: catalog.gadgets = Items(json, false); break;
    case 5: catalog.perks = Items(json, true); break;
    }
}

void LobbyClient::NextCatalog() {
    if (++catalog_index < catalogs.size()) {
        Send(Request::Catalog, catalogs[catalog_index].path, "GET");
        return;
    }
    busy = false;
    status = catalog_partial ? label("Catalog incomplete. Using local defaults.", "平台目录不全，缺失部分使用本地数据。")
                             : label("Catalog updated.", "目录已更新。");
}

// 清掉账号相关数据，避免下一个登录者看到旧战绩和房票。公共目录仍可在登录前使用。
void LobbyClient::ClearSession() {
    authenticated = false;
    session.clear();
    login_name.clear();
    career = {};
    weapon = gadget = perks = 0;
    ticket.reset();
}

// 比较已登录账号与平台地址前先忽略地址末尾的斜杠。便于确认当前登录状态对应的是界面里选定的账号。
bool LobbyClient::MatchesLogin(std::string_view address, std::string_view user) const {
    while (address.ends_with('/')) address.remove_suffix(1);
    return authenticated && address == base_url && user == login_name;
}

// 关闭窗口时若仍在排队，先等待上一个请求结束，再尽量通知平台退队。析构阶段忽略网络异常，避免阻止对象释放。
LobbyClient::~LobbyClient() {
    if (!queued) return;
    if (response.valid()) response.wait();
    if (request != Request::Cancel) {
        try { room::Http(base_url + "/api/v1/matchmaking/cancel", "POST", "{}", session); }
        catch (...) { /* 正在关闭窗口，无需再弹出错误提示。 */ }
    }
}

// 更换账号或平台前先清旧令牌、历史和房间票据。新会话令牌只有在 Poll 接到成功的登录响应后才会保存。
void LobbyClient::Login(std::string base, const std::string& name, const std::string& password) {
    if (!Available(false)) return;
    while (base.ends_with('/')) base.pop_back();
    if (base.empty() || name.empty() || password.empty()) {
        error = label("Enter a platform address, account and password.", "请输入平台地址、账号和密码。");
        return;
    }
    try {
        auto body = "{\"username\":" + room::Quote(name) + ",\"password\":" + room::Quote(password) + "}";
        ClearSession();
        base_url = std::move(base);
        login_name = name;
        status = label("Signing in...", "正在登录...");
        Send(Request::Login, "auth/login", "POST", std::move(body));
    } catch (const std::exception& e) {
        error = e.what();
    }
}

// 离开匹配仍保留账号。退出登录会单独撤销本次登录的令牌。
void LobbyClient::Leave() {
    if (!Available()) return;
    status = label("Leaving match...", "正在离开匹配...");
    Send(Request::Leave, "matchmaking/leave", "POST", "{}");
}

void LobbyClient::Logout() {
    if (!Available()) return;
    status = label("Signing out...", "正在退出登录...");
    Send(Request::Logout, "auth/logout", "POST", "{}");
}

// 自动检查只换主武器，仍保留平台原有的道具和技能。手动保存时一次提交三项。
void LobbyClient::Save(int selected) { Save(selected, gadget, perks); }

void LobbyClient::Save(int selected, int selected_gadget, int selected_perks) {
    if (!Available()) return;
    status = label("Saving loadout...", "正在保存配装...");
    Send(Request::Save, "loadout", "PUT", "{\"primary_weapon_id\":" + std::to_string(selected) +
         ",\"gadget_id\":" + std::to_string(selected_gadget) + ",\"perk_flags\":" + std::to_string(selected_perks) + "}");
}

// humans 是匹配所需的最少真人数，bots 是补入房间的机器人数。先清掉旧票并进入等待状态，再异步提交匹配。
void LobbyClient::Find(int humans, int bots, std::string map_id, std::string mode_id, std::string squad_id) {
    if (!Available()) return;
    // 老的自动匹配不传地图，继续使用平台默认值。界面选图后只发地图编号，具体版本以入场票上的校验值为准。
    auto body = "{\"min_human_players\":" + std::to_string(humans) + ",\"fill_bots\":" + std::to_string(bots);
    try {
        if (!map_id.empty()) body += ",\"map_id\":" + room::Quote(map_id);
        if (!mode_id.empty()) body += ",\"mode_id\":" + room::Quote(mode_id);
        if (!squad_id.empty()) body += ",\"squad_id\":" + room::Quote(squad_id);
    } catch (const std::exception& e) {
        error = e.what();
        return;
    }
    min_humans = humans;
    fill_bots = bots;
    requested_mode = std::move(mode_id);
    ticket.reset();
    queued = true;
    status = label("Joining queue...", "正在加入队列...");
    Send(Request::Enqueue, "matchmaking/enqueue", "POST", body + "}");
}

// 已有入队或查票请求在途时只记下取消意图。等它完成才发取消请求，避免平台以相反顺序处理两次操作。
void LobbyClient::Cancel() {
    if (!queued || cancelling) return;
    cancelling = true;
    status = label("Leaving queue...", "正在退出队列...");
    if (!response.valid()) SendCancel();
}

// 此处只读公开列表。保留地址是为了避免切换平台后把旧平台的房间误画到新地址下。
void LobbyClient::FetchRooms(std::string address) {
    if (!Available(false)) return;
    while (address.ends_with('/')) address.pop_back();
    if (address.empty()) {
        error = label("Enter a platform address.", "请输入平台地址。");
        return;
    }
    rooms_address = std::move(address);
    rooms.reset();
    status = label("Loading rooms...", "正在查询房间...");
    Send(Request::Rooms, "rooms", "GET");
}

// 登录成功和手动刷新共用这条路径。由 Poll 逐个取回六份目录，不阻塞窗口绘制。
void LobbyClient::FetchCatalog(std::string address) {
    if (!Available(false)) return;
    while (address.ends_with('/')) address.pop_back();
    if (address.empty()) {
        error = label("Enter a platform address.", "请输入平台地址。");
        return;
    }
    catalog_address = std::move(address);
    catalog = {};
    catalog_index = 0;
    catalog_partial = false;
    status = label("Loading catalog...", "正在读取目录...");
    Send(Request::Catalog, catalogs.front().path, "GET");
}

// 整轮请求结束才启用目录。最少需要平台提供武器和地图编号，否则沿用本地目录。
const LobbyCatalog* LobbyClient::CatalogFor(std::string_view address) const {
    while (address.ends_with('/')) address.remove_suffix(1);
    if (catalog_index != catalogs.size() || address != catalog_address ||
        catalog.weapon_slugs.empty() || catalog.map_ids.empty()) return nullptr;
    return &catalog;
}

// 进入新房间后才启用服务器的规则。若平台未提供模式，沿用这张地图的本地默认模式。
void LobbyClient::SetRoomMode(ViewerContent& content, std::string_view address, std::string_view id) const {
    content.SetMode(id);
    if (const auto* source = CatalogFor(address)) {
        if (id.empty()) id = content.CurrentMode().id;
        for (const auto& mode : source->modes) {
            if (mode.id == id) {
                content.current_mode = mode;
                break;
            }
        }
        content.room_factions = source->factions;
    }
}

// 排行榜是公开信息。只允许平台约定的排序字段，不给这个请求附带登录令牌。
void LobbyClient::Leaderboard(std::string address, std::string_view sort) {
    if (!Available(false)) return;
    while (address.ends_with('/')) address.pop_back();
    if (address.empty()) {
        error = label("Enter a platform address.", "请输入平台地址。");
        return;
    }
    if (sort != "kills" && sort != "wins" && sort != "captures" && sort != "kd") sort = "kills";
    leaderboard_address = std::move(address);
    leaderboard.clear();
    status = label("Loading leaderboard...", "正在读取排行榜...");
    Send(Request::Leaderboard, "leaderboard?sort=" + std::string(sort) + "&limit=20", "GET");
}

// 请求使用当前账号的会话令牌。成功后由绘制线程替换生涯数据，网络线程不会直接操作菜单。
void LobbyClient::History() {
    if (!Available()) return;
    status = label("Loading match history...", "正在读取对局记录...");
    Send(Request::History, "profile/history", "GET");
}

// 在窗口逐帧更新时调用。无请求时按时间检查是否该查票，有请求时只查看是否已完成，完成后依据请求种类更新对应的 UI 状态。
void LobbyClient::Poll() {
    if (!response.valid()) {
        if (queued && Clock::now() >= next_poll)
            Send(Request::Ticket, "matchmaking/ticket", "GET");
        return;
    }
    // 等待时间为零表示只检查响应是否就绪，未就绪立即交还窗口主循环。后台请求仍在进行，下一帧再来查询。
    if (response.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    try {
        const auto json = response.get();
        // 如果用户在旧请求进行中点了取消，先取走已完成的响应，再发取消请求并返回。此处跳过旧响应，避免它把已经关闭的排队界面重新变成可入场状态。
        if (cancelling && request != Request::Cancel) {
            SendCancel();
            return;
        }
        switch (request) {
        case Request::Login:
            ReadLoadout(json);
            session = std::string(room::Field(json, "session_token"));
            authenticated = true;
            // 只有六份目录都尝试过，才让后续自动保存和手动操作继续。
            busy = false;
            FetchCatalog(base_url);
            return;
        case Request::Logout:
            ClearSession();
            left_match = true;
            status = label("Signed out.", "已退出登录。");
            break;
        case Request::Leave:
            ticket.reset();
            left_match = true;
            status = label("Left match.", "已离开匹配。");
            break;
        case Request::Save:
            ReadLoadout(json);
            status = label("Loadout saved.", "配装已保存。");
            break;
        case Request::Enqueue: case Request::Ticket:
            ReadTicket(json);
            break;
        case Request::Cancel:
            queued = cancelling = false;
            status = label("Queue closed.", "已退出队列。");
            break;
        case Request::Rooms:
            rooms = lobby_json::Rooms(json, rooms_address);
            status = label("Room list updated.", "房间列表已更新。");
            break;
        case Request::Catalog:
            ReadCatalog(json);
            NextCatalog();
            return;
        case Request::Leaderboard:
            leaderboard = lobby_json::Leaderboard(json);
            status = label("Leaderboard updated.", "排行榜已更新。");
            break;
        case Request::History:
            career = lobby_json::Career(json);
            status = label("Match history updated.", "对局记录已更新。");
            break;
        }
    } catch (const std::exception& e) {
        if (request == Request::Catalog) {
            // 目录错误只影响对应选项，不应打断已成功的登录或让旧服务器无法自动进房。
            std::fprintf(stderr, "Viewer %s fallback: %s\n", catalogs[catalog_index].path, e.what());
            catalog_partial = true;
            NextCatalog();
            return;
        }
        // 排队期间查询出错时，还要向平台尝试取消队列，否则本地已显示失败，后台可能仍在为该用户匹配。取消请求本身出错则进入下面的错误处理。
        if (queued && request != Request::Cancel) {
            error = e.what();
            cancelling = true;
            SendCancel();
            return;
        }
        status.clear();
        error = e.what();
        queued = cancelling = false;
        if (request == Request::Logout) {
            // 即使旧平台没有退出接口，也要允许清除本机账号并登录其他平台。
            ClearSession();
            left_match = true;
            error = label("Signed out locally. Server did not confirm.", "本机已退出登录，平台未确认。");
        } else if (!Public(request) && error.find("401") != error.npos) {
            ClearSession();
            error = request == Request::Login ? label("Sign-in failed. Check your account and password.", "登录失败，请检查账号和密码。")
                                              : label("Session expired. Sign in again.", "登录已过期，请重新登录。");
        }
    }
    busy = queued;
}

} // namespace viewer_ui
