#include "CoreMinimal.h"

// 仅在带开发自动化测试的编辑器编译。测试名 BfClient.PIE.VerticalLook，检查输入经 PlayerController、Pawn 到相机后的实际俯仰变化。
#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS

#include "BfContentCatalog.h"
#include "BfFirstPersonPawn.h"
#include "BfRenderDirectorActor.h"
#include "Camera/CameraComponent.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/PlayerController.h"
#include "InputKeyEventArgs.h"
#include "Misc/AutomationTest.h"
#include "Tests/AutomationEditorCommon.h"

namespace
{
// 此命令要跨帧执行。成员保存当前武器、测试组合和采样起点；测试系统每帧调用 Update，返回 false 时下帧继续。
class FBfSampleVerticalLook final : public IAutomationLatentCommand
{
public:
    // 保存自动化测试对象，以便稍后跨帧取样时将错误、角度和比较结果报告给同一个用例。
    explicit FBfSampleVerticalLook(FAutomationTestBase* InTest) : Test(InTest) {}

    bool Update() override
    {
        UWorld* World=GEditor ? GEditor->PlayWorld : nullptr;
        APlayerController* PC=World ? World->GetFirstPlayerController() : nullptr;
        // 数字键用完后，继续从上一项向下滚动一格，直到测试完本局所有可选装备。
        const FKey NumberKeys[]={EKeys::One,EKeys::Two,EKeys::Three,EKeys::Four,EKeys::Five,
                                 EKeys::Six,EKeys::Seven,EKeys::Eight,EKeys::Nine};
        const FKey SelectKey = Weapon < int32(UE_ARRAY_COUNT(NumberKeys)) ? NumberKeys[Weapon] : EKeys::MouseScrollDown;
        // 将一次按下或松开传给本地控制器，沿用游戏正常的输入处理路径；下面仍需等待核心反馈切换后的装备。
        auto Button=[PC](FKey Key,bool bDown)
        {
            if(PC)
                PC->InputKey(FInputKeyEventArgs::CreateSimulated(Key,bDown ? IE_Pressed : IE_Released,bDown ? 1.f : 0.f));
        };
        // 等待条件一直不成立时，记录卡住的武器、阶段和组合，松开模拟按键再结束本步骤，方便定位问题。
        if(GetCurrentRunTime()>90.)
        {
            Test->AddError(FString::Printf(TEXT("Vertical look verification timed out at weapon %d, phase %d, case %d/4"),Weapon,int32(Phase),Case+1));
            Button(SelectKey,false); Button(EKeys::RightMouseButton,false);
            return true;
        }
        if(!World || World->WorldType!=EWorldType::PIE || !PC) return false;
        auto* Pawn=Cast<ABfFirstPersonPawn>(PC->GetPawn());
        TActorIterator<ABfRenderDirectorActor> It(World);
        if(!Pawn || !It || PC->GetViewTarget()!=Pawn) return false;
        auto* Camera=Pawn->FindComponentByClass<UCameraComponent>();
        const auto& F=It->GetFrame();
        if(!Camera || !Camera->IsActive() || !F.has_hud || !F.last_ack_tick) return false;
        // 每种装备测四种组合：普通视角的向上、向下，以及按住右键瞄准时的向上、向下。Case 的奇偶选择轴增量的正负。
        const bool bADS=Case>=2;
        const int32 Sign=(Case%2)==0 ? 1 : -1;
        if(Phase==EPhase::Equip)
        {
            if(Weapon==0)
            {
                // 在这次试玩的内存副本里使用普通纵轴、按住开镜和基准视野，保留玩家磁盘上的个人偏好。
                auto& Settings=Pawn->GetUserSettings();
                Settings.bToggleAds=false;
                Settings.bInvertMouseY=false;
                Settings.BaseFov=90.f;
                Settings.AdsSensitivityScale=FBfUserSettings{}.AdsSensitivityScale;
                Settings.SniperAdsSensitivityScale=FBfUserSettings{}.SniperAdsSensitivityScale;
                if(!Test->TestTrue(TEXT("Live catalog includes the LMG"),It->GetWeaponCount()>=5)) return true;
            }
            Button(EKeys::LeftMouseButton,false);
            Button(EKeys::RightMouseButton,false);
            Button(SelectKey,true);
            Phase=EPhase::WaitForEquip;
            return false;
        }
        // 按了数字键只代表已请求换装。等 HUD 报告目标装备才能继续，否则采到的可能还是上一种装备的灵敏度。
        if(Phase==EPhase::WaitForEquip)
        {
            if(F.hud.weapon!=Weapon) return false;
            Button(SelectKey,false);
            Phase=EPhase::SetStance;
            return false;
        }
        if(Phase==EPhase::SetStance)
        {
            if(bADS!=bHoldingAim)
            {
                Button(EKeys::RightMouseButton,bADS);
                bHoldingAim=bADS;
            }
            Phase=EPhase::Settle;
            return false;
        }
        // 记录前同时检查核心状态和本机表现。核心必须有存活角色、无换弹和后坐，相机视野也需进入对应范围；尚未稳定时在下一帧重试。
        const bool bReady=F.hud.weapon==Weapon && F.hud.recoil_q16==0 && !F.hud.reload_ticks &&
            F.health[F.hud.local_slot_id]>0 && Pawn->IsAiming()==bADS &&
            (bADS ? Camera->FieldOfView<84.f : Camera->FieldOfView>88.f);
        if(!bReady)
        {
            // 暂时不符合条件时，稍后再取基准角，避免把换装过程算进鼠标位移。
            Phase=EPhase::Settle;
            return false;
        }
        // 先记下相机俯仰、弹药和模拟步号，再投递一次 MouseY 输入样本。先后的顺序保证比较两端夹住了这次输入。
        if(Phase==EPhase::Settle)
        {
            StartPitch=Camera->GetComponentRotation().Pitch;
            StartAmmo=F.hud.ammo;
            StartTick=F.local_pred_tick;
            // MouseY is the viewport's 1D axis: a physical upward movement has
            // positive delta. Pass one actual raw-axis sample through PlayerInput.
            PC->InputKey(FInputKeyEventArgs::CreateSimulated(EKeys::MouseY,IE_Axis,24.f*Sign,1));
            StartFrame=GFrameCounter;
            Phase=EPhase::Measure;
            return false;
        }
        // Give PlayerInput, the pawn, and its camera a full tick after injection.
        // 画面帧号与模拟步号是两种时钟。等两者都向前推进后再比较角度，避免把输入尚未消费时的相机位置误判为不动。
        if(GFrameCounter<StartFrame+3 || F.local_pred_tick==StartTick) return false;
        const double Pitch=Camera->GetComponentRotation().Pitch;
        // 按环绕角度求差，避免经过角度表示的边界时得出几百度的跳变。随后按输入正负判断方向，并用弹药和后坐值排除开火扰动。
        const double Delta=FMath::FindDeltaAngleDegrees(StartPitch,Pitch);
        const auto* Entry = BfContentCatalog::FindWeapon(Weapon);
        const FString Label=FString::Printf(TEXT("weapon %u (%s), %s, MouseY %+d"),
            uint32(F.hud.weapon),Entry ? *Entry->Slug : TEXT("unknown"),bADS ? TEXT("ADS") : TEXT("hip"),Sign*24);
        Test->AddInfo(FString::Printf(TEXT("%s: camera pitch %.3f -> %.3f, delta %+.3f degrees, FOV %.1f"),
                                      *Label,StartPitch,Pitch,Delta,Camera->FieldOfView));
        Test->TestTrue(Label+TEXT(" moves camera in the physical mouse direction"),Sign*Delta>.005);
        Test->TestTrue(Label+TEXT(" sample free of local firing or recoil"),F.hud.ammo==StartAmmo && F.hud.recoil_q16==0);
        ++Case;
        if(Case==4)
        {
            Case=0; ++Weapon;
            Button(EKeys::RightMouseButton,false); bHoldingAim=false;
            if(Weapon>=FMath::Min(32,It->GetWeaponCount())) return true;
            Phase=EPhase::Equip;
        }
        else Phase=EPhase::SetStance;
        return false;
    }

private:
    FAutomationTestBase* Test;
    enum class EPhase { Equip, WaitForEquip, SetStance, Settle, Measure };
    EPhase Phase=EPhase::Equip;
    int32 Weapon=0, Case=0, StartAmmo=0;
    bool bHoldingAim=false;
    uint32 StartTick=0;
    uint64 StartFrame=0;
    double StartPitch=0.;
};
}

// 该宏向 UE 自动化系统注册测试名称；RunTest 只负责排入开始试玩、采样、结束试玩三个异步步骤。
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBfVerticalLookTest,"BfClient.PIE.VerticalLook",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
bool FBfVerticalLookTest::RunTest(const FString& Parameters)
{
    // 只在编辑器未试玩时开始，这样测试创建并结束的就是自己管理的那一局。
    if(!GEditor || GEditor->PlayWorld)
    {
        AddError(TEXT("Run vertical look verification from an editor without an active Play session."));
        return false;
    }
    ADD_LATENT_AUTOMATION_COMMAND(FStartPIECommand(false));
    ADD_LATENT_AUTOMATION_COMMAND(FBfSampleVerticalLook(this));
    ADD_LATENT_AUTOMATION_COMMAND(FEndPlayMapCommand());
    return true;
}
#endif
