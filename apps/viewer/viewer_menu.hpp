#pragma once

// ESC 菜单。Menu 记住跨帧的选择，MenuPanel 负责把面板坐标换成屏幕像素。
// 每帧由 Menu::Draw 分派给当前页。需要切换对局时，按钮只向主循环交回一个动作。
#include "viewer_lobby.hpp"
#include "../viewer_theme.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace viewer_ui {

enum class MenuAction { None, Resume, Redeploy, Restart, Replay, Connect, Reload, Quit };

struct Settings {
    // 滑条和文件共用同一套范围。0 表示不限帧，模拟仍按每秒 60 步运行。
    static constexpr std::array fps_choices{60,120,144,240,0};
    static constexpr float sensitivity_min=.00075f, sensitivity_max=.009f;
    static constexpr float zoom_min=1.25f, zoom_max=6.f, fov_min=40.f, fov_max=100.f;
    float sensitivity = 0.003f;
    float ads_zoom = 2.0f;
    float fov = 55.0f;
    bool rotate_map = false;
    bool debug = false;
    bool chinese = true;
    bool invert_y = false;
    float master_volume = .8f;
    float sfx_volume = .8f;
    int fps_cap = 144;

    bool operator==(const Settings&) const = default;

    // 只持久化本机偏好。账号、密码、对局令牌不会随设置保存。
    bool Load(const std::filesystem::path& path="viewer_settings.ini");
    bool Save(const std::filesystem::path& path="viewer_settings.ini") const;
};

// 面板的像素换算和绘制细节留在实现文件，外部只需要操作 Menu。
struct MenuPanel;

struct Menu {
    bool open = false;
    bool direct_cooked = true;
    std::string endpoint = "127.0.0.1:27015", error;
    std::string base = "http://127.0.0.1:18080", user = "player1", password;
    // 直连时使用房间自己的模式和地图校验值，不能混用下一次排队的设置。
    std::string direct_mode_id, mode_id, squad_id;
    std::uint64_t direct_crc{};
    int humans=1, bots=24, weapon=0, gadget=0, perks=0;
    // 菜单选中的地图可以和正在玩的不同。新对局创建成功后，主循环才会更新当前地图。
    std::size_t map_index=0;
    Settings settings;

    // 登录后同步一次，随后菜单草稿与已保存配装分开保留。
    void SyncLoadout(const LobbyClient& lobby);

    // 按钮只返回动作，画完当前帧后再让会话模块处理换图和重载。
    MenuAction Draw(const UiText& ui, LobbyClient& lobby, double reload_ms,
                    bool reload_ok, bool can_resume=true, bool reload_restarts=false, bool can_redeploy=false);

private:
    enum class Field { None, Endpoint, Base, User, Password, Squad };
    // 页面决定分派给哪个绘制函数，field 决定哪个输入框收字符。两个状态分开保存，切页时不丢已填的内容。
    enum Page { Play, Lobby, Armory, Rooms, Career, Options, PageCount };
    Page tab=Play;
    int history_start=0, room_start=0, board_start=0, sort=0;
    int weapon_page=-1, map_page=-1;
    Field field=Field::None;
    int drag_slider=-1;
    bool select_all=false, awaiting_login=false, show_board=false;

    void edit(const MenuPanel& p,float x,float y,float w,const char* caption,
              Field id,std::string& value,size_t limit,bool enabled=true);
    bool map_buttons(const MenuPanel& p,float y,bool enabled=true,const LobbyCatalog* catalog=nullptr);
    MenuAction play(const MenuPanel& p,double ms,bool ok,bool can_resume,bool reload_restarts,bool can_redeploy);
    static void stepper(const MenuPanel& p,float x,float y,const char* caption,int& value,int lo,int hi,bool idle);
    void weapon_cards(const MenuPanel& p,bool idle,const LobbyCatalog* catalog);
    bool supported_loadout(const ViewerContent& content,const LobbyCatalog* catalog) const;
    bool saved_loadout(const LobbyClient& lobby) const;
    void armory(const MenuPanel& p,LobbyClient& lobby);
    const char* mode_name(const MenuPanel& p,const LobbyCatalog* catalog,const std::string& id) const;
    void mode_buttons(const MenuPanel& p,bool idle,const LobbyCatalog* catalog);
    void matchmaking(const MenuPanel& p,LobbyClient& lobby);
    static void pages(const MenuPanel& p,int& start,int count,int rows,float y,float height);
    std::string_view address() const;
    MenuAction rooms(const MenuPanel& p,LobbyClient& lobby);
    void refresh_board(LobbyClient& lobby);
    void leaderboard(const MenuPanel& p,LobbyClient& lobby);
    void career(const MenuPanel& p,LobbyClient& lobby);
    void slider(const MenuPanel& p,int id,float y,const char* label,float& value,float lo,float hi,
                float display_scale,const char* format);
    void options(const MenuPanel& p);
};

} // namespace viewer_ui
