#pragma once

// ============================================================================
// 文件导读：UE 视口全屏覆盖层（主菜单与战术部署地图）与输入焦点管理器
// ----------------------------------------------------------------------------
// 小白理解：Esc 游戏菜单与阵亡后的战术部署界面都贴在同一个游戏视口上。
//   本控制器统一管理它们的挂载、显隐切换以及鼠标光标/键盘焦点模式，
//   防止菜单和部署地图互相抢按键或退出菜单后鼠标卡死。
// ============================================================================

#include "CoreMinimal.h"
#include "Templates/SharedPointer.h"
#include "UObject/WeakObjectPtr.h"

class ABfFirstPersonPawn;
class ABfTacticalHUD;
class APlayerController;
class IInputProcessor;
class SBfDeployOverlay;
class SBfGameMenuOverlay;
class UGameViewportClient;

// 由 ABfFirstPersonPawn 持有的视口覆盖层宿主。
class FBfViewportOverlayHost final
{
public:
    explicit FBfViewportOverlayHost(ABfFirstPersonPawn& InPawn) : Pawn(InPawn) {}

    void InitializeMenu();                                      // 预初始化 Esc 游戏菜单控件与大厅状态
    void Attach(APlayerController& PC);                         // 将菜单和部署界面挂入当前视口并注册快捷键拦截器
    bool Detach();                                              // 退出对局或销毁时安全卸载全部 Slate 覆盖层
    void UpdateLobby(APlayerController& PC);                    // 每帧推进大厅 HTTP 异步回调与自动入房检查
    void SetMenuOpen(bool bOpen, ABfTacticalHUD* AppliedHUD);   // 打开或关闭 Esc 菜单，并通知 HUD 应用系统设置
    void SetMatchOver(bool bEnded, APlayerController& PC);      // 胜负结算时弹出或收起结算视图并释放鼠标
    void UpdateInputMode(APlayerController& PC);                // 按当前 UI 状态在“纯游戏锁鼠标”与“界面可点击”间切换
    void OnDeployPhaseChanged();                                // 阵亡/复活阶段切换时同步部署界面的可见性
    bool IsMenuOpen() const { return bMenuOpen; }               // 当前 Esc 菜单是否处于打开状态
    bool IsMatchOver() const { return bMatchOver; }             // 当前对局是否已进入结算画面

private:
    bool SyncDeployOverlayVisibility();                         // 仅在处于部署总览且菜单未遮挡时显示部署界面
    ABfFirstPersonPawn& Pawn;
    TSharedPtr<SBfDeployOverlay> DeployOverlay;                 // 战术部署总览 Slate 控件
    TSharedPtr<SBfGameMenuOverlay> MenuOverlay;                 // Esc 主菜单（本地试玩/大厅/生涯/设置）Slate 控件
    TSharedPtr<IInputProcessor> MenuKeys;                       // 全局键盘预处理器（负责拦截 Esc/F8 等快捷键）
    TWeakObjectPtr<UGameViewportClient> MenuViewport;           // 当前挂载所在的视口弱引用
    bool bMenuOpen = false;
    bool bMatchOver = false;
};
