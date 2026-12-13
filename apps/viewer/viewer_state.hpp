#pragma once

// ============================================================================
// 文件导读：Raylib 调试查看器的全局状态容器（struct Viewer）
// ----------------------------------------------------------------------------
// 小白理解：查看器各模块（输入、会话、世界渲染、HUD、菜单、大厅、音效）全部共用
//   这一个 Viewer 结构体。一个窗口只持有一份状态：设置与测试进度随窗口保留，而
//   镜头、按键缓存与战斗提示在每次切地图或重开对局时通过 ClearMatchUi() 清空。
// ============================================================================
#include "viewer_audio.hpp"
#include "viewer_input.hpp"
#include "viewer_session.hpp"
#include "viewer_menu.hpp"
#include "viewer_world_render.hpp"
#include "viewer_feedback.hpp"
#include "../viewer_window_check.hpp"

namespace viewer {

using viewer_ui::MenuAction;
using viewer_ui::FromSoA;
using viewer_ui::TacticalDisplay;
using viewer_ui::TacticalAction;

// 自动匹配/大厅启动流程的状态机：空闲 -> 登录 -> 保存配装 -> 轮询房票。
enum class Launch { Idle, Login, Save, Ticket };

// 查看器主状态：按职责分为“窗口持久配置”、“大厅与对局会话”、“调试开关与镜头”、“本局战斗 UI”。
struct Viewer {
    // --- 1. 窗口级持久状态（换图、重开时保留） ---
    const ViewerOptions& options;    // 命令行启动参数（地图、武器、直连地址等）
    const bool testing;              // 是否处于自动化窗口验证模式
    ViewerContent content;           // 从 cooked_sim_data 加载的地图、武器、模式、道具目录
    viewer_ui::UiText ui;            // 中英文双语界面文案
    viewer_ui::Menu menu;            // Esc 菜单与设置页面状态
    ViewerAudio audio;               // 本地音频设备与合成音效池
    int fps_cap = -1;                // 当前已生效的帧率上限缓存（-1 表示尚未设置）
    float wheel_fraction = 0;        // 鼠标滚轮小数累计（用于平滑切枪或缩放）
    CameraMotion motion;             // 第一/第三人称镜头抖动与后坐力平滑状态

    // --- 2. 大厅联机与对局会话 ---
    viewer_ui::LobbyClient platform; // HTTP 大厅客户端（登录、配装、排队、战绩）
    Launch launch = Launch::Idle;    // 命令行一键大厅联机时的阶段状态
    Clock::time_point lobby_deadline;// 大厅请求或排队的超时截止时间
    std::unique_ptr<Session> game;   // 当前正在运行的对局会话（单机 DLL / 联机 UDP / 沙盘）
    std::string current_map;         // 当前加载的地图 ID（例如 rotterdam_greybox）
    bool initial_weapon = false;     // 是否已经应用过命令行 --weapon 指定的开局槽位

    // --- 3. 调试开关、热重载读数与窗口控制 ---
    bool smooth = true;              // F1：是否平滑吸收回滚位置误差
    bool interpolate = true;         // F3：是否启用远端玩家位置插值
    bool jitter = false;             // 是否启用本地模拟网络抖动测试
    bool show_authority = true;      // F2：沙盘模式下是否显示半透明红色权威角色
    bool quit = false;               // 退出主循环标志
    bool captured = false;           // 鼠标是否已被游戏窗口锁定（进入视角控制）
    bool suppress_buttons = false;   // 关闭菜单后的首帧抑制左键误触开火
    double reload_ms = 0;            // 最近一次 F5 热重载 bf_core.dll 的耗时（毫秒）
    bool reload_ok = true;           // 最近一次热重载是否成功

    // --- 4. 本局镜头、输入缓存与战斗 UI 状态（切图/重开时清空） ---
    int displayed_slot = -1;         // 上一帧显示的主视角玩家槽号（用于检测小队换人）
    Orbit orbit;                     // 第三人称环绕镜头角度与距离
    PendingButtons pending;          // 跨渲染帧暂存的短按按键（确保 60 Hz 模拟步不丢键）
    ViewerFeedback feedback;         // 屏幕上的命中准星、击杀播报、受击红框等反馈状态
    GadgetFeedback gadgets;          // G 键战术道具冷却估算与烟雾落地追踪
    TacticalDisplay display;         // 战术小地图与部署总览界面状态
    SimMatchHudState hud{};          // 最近一帧从核心读出的兵力票、旗点与计分板数据
    ViewerWindowCheck checker;       // 自动化窗口回归检查器
    unsigned startup_frames = 0;     // 窗口启动后累计渲染帧数

    // 是否启用阵亡后的手动部署确认界面（自动化检查或非战术靶场模式保持自动复活）。
    bool ManualDeploy() const { return !testing && game && game->config.tactical_gameplay; }

    explicit Viewer(const ViewerOptions& options);
    ~Viewer();
    void ApplySettings();            // 将菜单中的音量、帧率上限、中英文等设置立即生效
    void ReportError(std::string message); // 在菜单状态栏显示最近一次错误提示
    void ClearMatchUi();             // 切图或重开对局前清理本局残留的反馈与镜头状态
};

// 采集本帧键鼠输入并生成给模拟核心的 FrameInput，同时返回菜单触发动作。
FrameInput SampleInput(Viewer& v, MenuAction& action);
// 执行用户在 Esc 菜单中点击的操作（切图、重开、进房、退出等）。
void ApplyMenuAction(Viewer& v, MenuAction action);

} // namespace viewer
