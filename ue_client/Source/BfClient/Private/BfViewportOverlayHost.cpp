#include "BfViewportOverlayHost.h"
#include "BfFirstPersonPawn.h"
#include "BfLanguage.h"
#include "BfRenderDirectorActor.h"
#include "BfTacticalHUD.h"
#include "SBfGameMenuOverlay.h"
#include "SBfDeployOverlay.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "Framework/Application/IInputProcessor.h"
#include "Framework/Application/SlateApplication.h"
#include "Input/Events.h"
#include "InputCoreTypes.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Widgets/SViewport.h"

namespace
{
// Slate 是 UE 的界面框架。在编辑器内试玩（PIE）时，先让下面的处理器接收 Esc，
// 这样即使光标在菜单的输入框里，也能返回游戏，避免一次按键直接结束试玩。
class FBfMenuKeys final : public IInputProcessor
{
public:
    // 快捷键处理器记录所属的本机 Pawn、视口及菜单的弱引用，不延长这些对象的寿命。
    FBfMenuKeys(ABfFirstPersonPawn* InPawn, UGameViewportClient* InViewport,
                const TSharedPtr<SBfGameMenuOverlay>& InMenu, const TSharedPtr<SBfDeployOverlay>& InDeploy)
        : Pawn(InPawn), Viewport(InViewport), Menu(InMenu), Deploy(InDeploy) {}

    // Slate 的输入处理器接口要求提供逐帧回调；此处理器只响应按键事件，没有需要每帧推进的状态。
    void Tick(float, FSlateApplication&, TSharedRef<ICursor>) override {}

    // Keep Escape available while sprinting (Shift) or crouching (Ctrl).
    // 只接管本机视口和菜单的快捷键。PIE 中为编辑器保留 F8（弹出玩家控制）。
    bool HandleKeyDownEvent(FSlateApplication&, const FKeyEvent& Event) override
    {
        const FKey Key = Event.GetKey();
        if (!Pawn.IsValid() || !Viewport.IsValid() || !Pawn->IsLocallyControlled()) return false;
        const bool bMenuKey = Key == EKeys::Escape || Key == EKeys::F5 || Key == EKeys::F8;
        if (!bMenuKey && (Pawn->IsMenuOpen() || Pawn->GetDeployPhase() == EBfDeployPhase::Alive)) return false;
        if (Key == EKeys::F8 && Pawn->GetWorld()->WorldType == EWorldType::PIE) return false;
        const auto HasFocus = [&Event](const TSharedPtr<SWidget>& Widget) {
            return Widget && (Widget->HasUserFocus(Event.GetUserIndex()).IsSet() ||
                              Widget->HasUserFocusedDescendants(Event.GetUserIndex()));
        };
        if (!HasFocus(Viewport->GetGameViewportWidget()) && !HasFocus(Menu.Pin()) && !HasFocus(Deploy.Pin())) return false;
        // 在按钮收到空格之前先处理部署。否则刚点完一张卡片，再按空格会重复点击那张卡片。
        if (!bMenuKey) return Pawn->HandleDeployKey(Key, Event.IsRepeat());
        // 长按键产生的重复事件仍被接收，但仅首次按下才开关菜单或请求重载。返回 true 告诉 Slate，此按键已处理。
        if (!Event.IsRepeat())
        {
            if (Key == EKeys::Escape) Pawn->SetMenuOpen(!Pawn->IsMenuOpen());
            else if (Key == EKeys::F8) Pawn->SetChinese(!BfLanguage::IsChinese());
            else if (auto* D = Pawn->GetDirector()) D->ReloadCore();
        }
        return true;
    }

private:
    TWeakObjectPtr<ABfFirstPersonPawn> Pawn;
    TWeakObjectPtr<UGameViewportClient> Viewport;
    TWeakPtr<SBfGameMenuOverlay> Menu;
    TWeakPtr<SBfDeployOverlay> Deploy;
};
}

void FBfViewportOverlayHost::InitializeMenu()
{
    // 只有显式传入 -BfMainMenu 才在启动时展开菜单。普通试玩会安装菜单控件，初始仍可直接操控角色。
    bMenuOpen = FParse::Param(FCommandLine::Get(), TEXT("BfMainMenu"));
}

// 取得本机游戏视口后将 Slate 菜单叠在其上，再注册优先处理菜单快捷键的对象。BeginPlay 和控制器重新接管都可能走到这里，用已有 MenuOverlay 防止重复安装。
void FBfViewportOverlayHost::Attach(APlayerController& PC)
{
    if (MenuOverlay || !PC.IsLocalController() || !FSlateApplication::IsInitialized()) return;
    UGameViewportClient* Viewport = Pawn.GetWorld()->GetGameViewport();
    if (!Viewport) return;
    MenuViewport = Viewport;
    // 同一局只安装一次。平时折叠部署层，ESC 菜单始终位于它上面。
    SAssignNew(DeployOverlay, SBfDeployOverlay).Pawn(&Pawn);
    DeployOverlay->SetVisibility(EVisibility::Collapsed);
    Viewport->AddViewportWidgetContent(DeployOverlay.ToSharedRef(), 40);
    SAssignNew(MenuOverlay, SBfGameMenuOverlay).OwnerPawn(&Pawn);
    Viewport->AddViewportWidgetContent(MenuOverlay.ToSharedRef(), 50);
    MenuKeys = MakeShared<FBfMenuKeys>(&Pawn, Viewport, MenuOverlay, DeployOverlay);
    FSlateApplication::Get().RegisterInputPreProcessor(MenuKeys, 0);
    Pawn.ApplyUserSettings();
    UpdateInputMode(PC);
}

void FBfViewportOverlayHost::UpdateLobby(APlayerController& PC)
{
    if (!MenuOverlay) Attach(PC);
    if (MenuOverlay) MenuOverlay->UpdateLobby();
}

// Pawn 失去控制权或关卡结束时均会清理。先注销按键回调并移出视口控件，再释放缓存引用，防止旧 Pawn 的菜单继续响应新玩家输入。
bool FBfViewportOverlayHost::Detach()
{
    if (MenuKeys && FSlateApplication::IsInitialized())
        FSlateApplication::Get().UnregisterInputPreProcessor(MenuKeys);
    MenuKeys.Reset();
    if (DeployOverlay && MenuViewport.IsValid())
        MenuViewport->RemoveViewportWidgetContent(DeployOverlay.ToSharedRef());
    DeployOverlay.Reset();
    if (MenuOverlay && MenuViewport.IsValid())
        MenuViewport->RemoveViewportWidgetContent(MenuOverlay.ToSharedRef());
    // 返回值告诉 Pawn 是否还需要取消未发送的部署请求、恢复游戏输入。
    const bool bRestore = MenuOverlay && (bMenuOpen || bMatchOver || Pawn.GetDeployPhase() != EBfDeployPhase::Alive);
    if (bRestore) bMenuOpen = bMatchOver = false;
    MenuOverlay.Reset();
    MenuViewport.Reset();
    return bRestore;
}

// 倒地横幅只供观看。只有总览地图可接收点击，打开菜单会暂时收起地图。
bool FBfViewportOverlayHost::SyncDeployOverlayVisibility()
{
    const auto DeployPhase = Pawn.GetDeployPhase();
    const bool bMenu = bMenuOpen || bMatchOver;
    const bool bMap = !bMenu && DeployPhase == EBfDeployPhase::Overview;
    if (DeployOverlay)
        DeployOverlay->SetVisibility(bMap ? EVisibility::Visible :
            !bMenu && DeployPhase == EBfDeployPhase::Killcam ? EVisibility::HitTestInvisible : EVisibility::Collapsed);
    return bMap;
}

// 菜单或结算时切到 GameAndUI 模式，让游戏和界面都能接收输入，显示光标并把焦点交给已有菜单。回到游戏时切为 GameOnly，鼠标继续用于转向。
void FBfViewportOverlayHost::UpdateInputMode(APlayerController& PC)
{
    const bool bMenu = bMenuOpen || bMatchOver;
    const bool bMap = SyncDeployOverlayVisibility();
    if (bMenu || bMap)
    {
        FInputModeGameAndUI Mode;
        Mode.SetHideCursorDuringCapture(false);
        Mode.SetLockMouseToViewportBehavior(EMouseLockMode::DoNotLock);
        if (bMap && DeployOverlay) Mode.SetWidgetToFocus(DeployOverlay);
        else if (MenuOverlay) Mode.SetWidgetToFocus(MenuOverlay);
        PC.SetInputMode(Mode);
    }
    else
    {
        FInputModeGameOnly Mode;
        Mode.SetConsumeCaptureMouseDown(false);
        PC.SetInputMode(Mode);
    }
    PC.SetShowMouseCursor(bMenu || bMap);
}

void FBfViewportOverlayHost::SetMatchOver(bool bEnded, APlayerController& PC)
{
    if (bMatchOver == bEnded) return;
    bMatchOver = bEnded;
    PC.FlushPressedKeys();
    UpdateInputMode(PC);
}

void FBfViewportOverlayHost::OnDeployPhaseChanged()
{
    if (auto* PC = Cast<APlayerController>(Pawn.GetController()); PC && !bMenuOpen && !bMatchOver)
    {
        // 清掉旧阶段还按着的键。ESC 菜单有自己的焦点，等关菜单时再由它恢复输入模式。
        PC->FlushPressedKeys();
        UpdateInputMode(*PC);
    }
}

void FBfViewportOverlayHost::SetMenuOpen(bool bOpen, ABfTacticalHUD* AppliedHUD)
{
    bMenuOpen = bOpen;
    if (auto* PC = Cast<APlayerController>(Pawn.GetController()))
    {
        // F9 可能已直接在 HUD 上切换调试面板。打开菜单先取它的当前值，再应用设置，避免用旧的偏好把刚才的选择覆盖掉。
        if (bOpen && AppliedHUD && PC->GetHUD() == AppliedHUD)
            Pawn.GetUserSettings().bShowTelemetry = AppliedHUD->IsTelemetryVisible();
        Pawn.ApplyUserSettings();
        PC->FlushPressedKeys();
        UpdateInputMode(*PC);
    }
}
