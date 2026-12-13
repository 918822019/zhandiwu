#pragma once

#include "CoreMinimal.h"
#include "Widgets/SCompoundWidget.h"

class ABfFirstPersonPawn;
namespace bf::shell { struct BfFrame; }

// 同一个视口控件有两页，倒地时只露出底部横幅，升空后才展开整张地图。
// Pawn 负责相机、计时和输入，界面只显示它给出的状态，把点击交回去处理。
class BFCLIENT_API SBfDeployOverlay : public SCompoundWidget
{
public:
    SLATE_BEGIN_ARGS(SBfDeployOverlay) {}
        SLATE_ARGUMENT(ABfFirstPersonPawn*, Pawn)
    SLATE_END_ARGS()

    void Construct(const FArguments& Args);
    // 打开总览时，角色可以把键盘焦点交给这个控件，玩家就能按空格确认部署。
    bool SupportsKeyboardFocus() const override { return true; }

private:
    TSharedRef<SWidget> BuildKillcam();
    // 总览页把地图放在中间，左边选出生点，右边选配装。
    TSharedRef<SWidget> BuildOverview();
    TSharedRef<SWidget> BuildHeader();
    TSharedRef<SWidget> BuildSpawns();
    TSharedRef<SWidget> BuildSquad();
    TSharedRef<SWidget> BuildLegend();
    TSharedRef<SWidget> BuildLoadout();
    // 同一块区域先显示倒计时，等角色可以部署时再换成确认按钮。
    TSharedRef<SWidget> BuildConfirm();

    // 两页共用同一份复盘和倒计时。只借用当前帧，绝不把整帧拷贝进控件。
    const bf::shell::BfFrame* Frame() const;
    TSharedRef<SWidget> Identity();
    TSharedRef<SWidget> KillerHealth();
    TSharedRef<SWidget> Cooldown();
    // 两栏共用一种选项卡片。bWeapon 为真时，编号指向武器，否则指向出生点。
    TSharedRef<SWidget> Choice(uint8 Id, bool bWeapon);

    // 关卡切换时 Pawn 可能先销毁。用弱引用检查它还在不在，避免读取旧地址。
    TWeakObjectPtr<ABfFirstPersonPawn> Pawn;
};
