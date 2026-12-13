#include "CoreMinimal.h"
// PIE 即 Play In Editor，表示在编辑器内试玩。这份自动化测试只随启用开发测试的编辑器构建，验证真实客户端画面和输入是否接到模拟核心。
#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS

#include "BfFirstPersonPawn.h"
#include "BfLanguage.h"
#include "BfRenderDirectorActor.h"
#include "BfShellGameMode.h"
#include "BfTacticalHUD.h"
#include "BfUserSettings.h"
#include "Camera/CameraComponent.h"
#include "CoreGlobals.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Framework/Application/SlateApplication.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/GameUserSettings.h"
#include "InputKeyEventArgs.h"
#include "ImageUtils.h"
#include "HAL/FileManager.h"
#include "Layout/Children.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "PlayInEditorDataTypes.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "Tests/AutomationEditorCommon.h"
#include "UnrealClient.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/SViewport.h"

namespace
{
// The screenshot is requested on a real PIE viewport with the normal renderer.
// Read back the live game viewport before ending the session. A previous
// successful run can never satisfy this run's assertions.
// 这里的 Update 可以跨越多个画面帧：首次模拟按键，后续观察核心与 HUD 是否发生预期变化。返回 false 表示下帧再检查，返回 true 表示此步骤结束。
class FBfExerciseControls final : public IAutomationLatentCommand
{
public:
    // 保存当前测试的报告入口，跨帧模拟操作得到的移动、开火和面板状态由它统一断言。
    explicit FBfExerciseControls(FAutomationTestBase* InTest) : Test(InTest) {}
    bool Update() override
    {
        UWorld* W=GEditor ? GEditor->PlayWorld : nullptr;
        APlayerController* PC=W ? W->GetFirstPlayerController() : nullptr;
        ABfFirstPersonPawn* Pawn=PC ? Cast<ABfFirstPersonPawn>(PC->GetPawn()) : nullptr;
        ABfTacticalHUD* HUD=PC ? Cast<ABfTacticalHUD>(PC->GetHUD()) : nullptr;
        if(!HUD || !Pawn) {Test->AddError(TEXT("Lost the local player during PIE control verification")); return true;}
        TActorIterator<ABfRenderDirectorActor> It(W);
        if(!It) {Test->AddError(TEXT("Lost the match director during PIE control verification")); return true;}
        // 模拟按下和松开均经过玩家控制器。测量开始前保存角色位置和弹药数，再观察游戏自己的输入处理与渲染是否有后续反应。
        auto Send=[PC](FKey Key,bool Press) {
            PC->InputKey(FInputKeyEventArgs::CreateSimulated(Key,Press ? IE_Pressed : IE_Released, Press ? 1.f : 0.f));
        };
        const auto& F=It->GetFrame();
        if(!bSent)
        {
            bSent=true;
            Test->TestFalse(TEXT("F9 telemetry is initially collapsed"),HUD->IsTelemetryVisible());
            Start=Pawn->GetActorLocation();
            InitialAmmo=F.hud.ammo; FirstTick=F.local_pred_tick;
            Send(EKeys::RightMouseButton,true); Send(EKeys::W,true); Send(EKeys::LeftMouseButton,true); Send(EKeys::F9,true);
            return false;
        }
        // 四项表现出现的帧可以不同；用累积的布尔值保留已经观察到的结果，等全满足或超时再一次报告断言。
        bAimed |= Pawn->IsAiming();
        bMoved |= FVector::Dist2D(Start,Pawn->GetActorLocation())>15.0;
        bFired |= F.hud.ammo<InitialAmmo;
        bShowedTelemetry |= HUD->IsTelemetryVisible();
        if(!(bAimed && bMoved && bFired && bShowedTelemetry) && F.local_pred_tick-FirstTick<100 && GetCurrentRunTime()<20.) return false;
        Send(EKeys::RightMouseButton,false); Send(EKeys::W,false); Send(EKeys::LeftMouseButton,false); Send(EKeys::F9,false);
        Test->TestTrue(TEXT("Right mouse raised the first-person sights"),bAimed);
        Test->TestTrue(TEXT("Forward input moved the simulated pawn"),bMoved);
        Test->TestTrue(TEXT("Primary fire consumed live ammunition"),bFired);
        Test->TestTrue(TEXT("F9 expanded the HUD telemetry"),bShowedTelemetry);
        Test->AddInfo(FString::Printf(TEXT("Control sample: movement %.0f cm, magazine %d -> %d, ADS %d, F9 %d"),
            FVector::Dist2D(Start,Pawn->GetActorLocation()),InitialAmmo,int32(F.hud.ammo),int32(bAimed),int32(bShowedTelemetry)));
        return true;
    }
private:
    FAutomationTestBase* Test;
    FVector Start=FVector::ZeroVector;
    int32 InitialAmmo=0;
    uint32 FirstTick=0;
    bool bSent=false, bAimed=false, bMoved=false, bFired=false, bShowedTelemetry=false;
};

// 此步骤先等待试玩世界、玩家视口、相机和对局数据就绪，再从那个视口取像素。WaitingFor 记录当前在等什么，便于定位超时。
class FBfVerifyPIE final : public IAutomationLatentCommand
{
public:
    // 借用当前自动化测试对象，后续等待世界就绪、读取视口以及验证截图时都向它报告结果。
    explicit FBfVerifyPIE(FAutomationTestBase* InTest) : Test(InTest) {}
    bool Update() override
    {
        if (GetCurrentRunTime()>120.)
        {
            Test->AddError(FString::Printf(TEXT("PIE verification timed out waiting for %s"),*WaitingFor));
            return true;
        }
        UWorld* World=GEditor ? GEditor->PlayWorld : nullptr;
        if (!World || World->WorldType!=EWorldType::PIE) return false;
        WaitingFor=TEXT("the local player and viewport");
        APlayerController* PC=World->GetFirstPlayerController();
        UGameViewportClient* GameViewport=World->GetGameViewport();
        if (!PC || !GameViewport || !GameViewport->Viewport || GameViewport->Viewport->GetSizeXY().X<320) return false;
        WaitingFor=TEXT("a possessed first-person pawn, HUD, and director");
        auto* Pawn=Cast<ABfFirstPersonPawn>(PC->GetPawn());
        if (!Pawn || !PC->GetHUD()) return false;
        TActorIterator<ABfRenderDirectorActor> It(World);
        if (!It) return false;
        ABfRenderDirectorActor* Director=*It;
        const auto& F=Director->GetFrame();
        WaitingFor=TEXT("the first second of the authoritative match");
        // 至少推进 60 个本地预测步并收到输入确认，才检查烘焙场景的数量及默认角色，避免在空世界启动阶段截到假阳性画面。
        // The optional later capture shows the district after the squad leaves spawn.
        const uint32 CaptureTick = FParse::Param(FCommandLine::Get(), TEXT("BfHarborPreview")) ? 330u : 60u;
        if (!F.has_hud || F.local_pred_tick<CaptureTick || F.last_ack_tick==0) return false;
        if (!Test->TestTrue(TEXT("Default Rotterdam game mode"),World->GetAuthGameMode<ABfShellGameMode>()!=nullptr) ||
            !Test->TestTrue(TEXT("Actual tactical HUD"),PC->GetHUD()->IsA<ABfTacticalHUD>()) ||
            !Test->TestTrue(TEXT("Active first-person view target"),PC->GetViewTarget()==Pawn))
            return true;
        UCameraComponent* Camera=Pawn->FindComponentByClass<UCameraComponent>();
        Test->TestTrue(TEXT("Active camera at player eye height"),
                      Camera && Camera->IsActive() && Camera->GetComponentLocation().Z>Pawn->GetActorLocation().Z+60.);
        Test->TestEqual(TEXT("Cooked objectives"),int32(F.hud.flag_count),3);
        Test->TestEqual(TEXT("Destructible buildings"),int32(F.building_count),4);
        Test->TestTrue(TEXT("Soldiers in the live match"),F.player_count>1);
        Test->TestTrue(TEXT("Cooked footprints exist"),!Director->GetMapFootprints().IsEmpty());
        Test->AddInfo(FString::Printf(TEXT("Rendered tick %u, ACK %u, %u players, %u buildings, %d objectives"),
                                       F.local_pred_tick,F.last_ack_tick,F.player_count,F.building_count,int32(F.hud.flag_count)));
        const FString Dir=FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectSavedDir(),TEXT("Verification")));
        IFileManager::Get().MakeDirectory(*Dir,true);
        const FString FinalFile=FPaths::Combine(Dir,TEXT("Rotterdam-PIE.png"));
        auto* Viewport=GameViewport->Viewport;
        const FIntPoint Size=Viewport->GetSizeXY();
        TArray<FColor> Pixels;
        // Multiple viewports are drawing in an editor process. A global screenshot
        // request can be consumed by the level editor before the PIE window draws.
        // 同一编辑器进程可能有多个视口，这里显式重画并读取 GameViewport。由此排除截到编辑器主视口或旧图片的情况。
        Viewport->Draw(false);
        if(!GetViewportScreenShot(Viewport,Pixels) || Pixels.Num()!=Size.X*Size.Y)
        {
            Test->AddError(TEXT("Could not read pixels from this PIE viewport."));
            return true;
        }
        // Require the actual two HUD ticket bars in the readback. A black frame
        // or a successful capture of the editor's underlying map fails this test.
        const float Scale=FMath::Min(Size.X/1000.f,Size.Y/740.f);
        const int32 Mid=Size.X/2;
        // 按当前窗口的缩放在比分栏左右采样蓝、红像素。仅成功生成 PNG 还可能是一张黑图，因此还会断言两条颜色带均存在。
        int32 Friendly=0,Hostile=0;
        const int32 FirstY=FMath::Clamp(FMath::FloorToInt(51.f*Scale),0,Size.Y-1);
        const int32 EndY=FMath::Min(Size.Y,FMath::CeilToInt(54.f*Scale));
        const int32 NearX=FMath::CeilToInt(12.f*Scale);
        const int32 FarX=FMath::Min(Mid-1,FMath::FloorToInt(118.f*Scale));
        for(int32 Y=FirstY;Y<EndY;++Y)
            for(int32 Offset=NearX;Offset<=FarX;++Offset)
            {
                const auto& A=Pixels[Y*Size.X+Mid-Offset];
                const auto& B=Pixels[Y*Size.X+Mid+Offset];
                Friendly+=(int32(A.B)>int32(A.R)+42 && A.G>A.R);
                Hostile+=(int32(B.R)>int32(B.G)+42 && B.R>B.B);
            }
        if(!Test->TestTrue(TEXT("Both color-coded ticket bars appear in the PIE framebuffer"),Friendly>8 && Hostile>8))
            Test->AddInfo(FString::Printf(TEXT("Ticket sample pixel counts: %d blue, %d red"),Friendly,Hostile));
        // 将读取像素设为不透明，再按实际视口宽高编码 PNG。输出位于工程 Saved/Verification，供排查自动断言之外的画面细节。
        for(auto& Pixel:Pixels) Pixel.A=255;
        TArray64<uint8> Png;
        FImageUtils::PNGCompressImageArray(Size.X,Size.Y,Pixels,Png);
        if(Test->TestTrue(TEXT("Write the verified PIE capture"),Png.Num()>32 && FFileHelper::SaveArrayToFile(Png,*FinalFile)))
            Test->AddInfo(FString::Printf(TEXT("PIE capture %d x %d: %s"),Size.X,Size.Y,*FinalFile));
        return true;
    }
private:
    FAutomationTestBase* Test;
    FString WaitingFor=TEXT("Play In Editor");
};
}

// 注册真实场景集成测试 BfClient.PIE.Rotterdam。它需要编辑器和渲染视口，独立的 CMake 桥接测试只覆盖无编辑器的 DLL 调用。
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBfRotterdamPIE, "BfClient.PIE.Rotterdam",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
bool FBfRotterdamPIE::RunTest(const FString& Parameters)
{
    if (!GEditor || GEditor->PlayWorld)
    {
        AddError(TEXT("Run from an editor with no active Play session."));
        return false;
    }
    // 把试玩过程分成依次执行的命令。等待资源和场景就绪时，引擎可以继续渲染并推进模拟；完成画面检查后再发送按键。
    ADD_LATENT_AUTOMATION_COMMAND(FStartPIECommand(false));
    // 开始试玩后另等着色器编译完毕，再截取比分栏，以免用材质尚未就绪的帧做像素判断。
    ADD_LATENT_AUTOMATION_COMMAND(FWaitForShadersToFinishCompiling());
    ADD_LATENT_AUTOMATION_COMMAND(FBfVerifyPIE(this));
    ADD_LATENT_AUTOMATION_COMMAND(FBfExerciseControls(this));
    ADD_LATENT_AUTOMATION_COMMAND(FEndPlayMapCommand());
    return true;
}

namespace
{
// ESC 菜单是叠在游戏画面之上的 Slate 控件。只读场景的颜色缓冲区会漏掉这层界面。
// 指定这一局的 SViewport，让 Slate 把它和上面的菜单一起截下来，也避开编辑器的其他窗口。
const FIntPoint MenuResolution(1280, 720);
constexpr const TCHAR* MenuPages[] = {TEXT("Play"), TEXT("Lobby"), TEXT("Career"), TEXT("Settings")};
constexpr int32 MenuPageCount = UE_ARRAY_COUNT(MenuPages);

void SaveMenuCapture(FAutomationTestBase& Test, const TSharedRef<SViewport>& Viewport, const FString& FileName,
                     bool bPrimary)
{
    TArray<FColor> Pixels;
    FIntVector Size = FIntVector::ZeroValue;
    // Slate 取整个控件的外框时可能多出两行像素。直接指定要读的视口区域，避免缩放截图。
    const FIntRect Area(FIntPoint::ZeroValue, MenuResolution);
    if (!FSlateApplication::Get().TakeScreenshot(Viewport, Area, Pixels, Size) ||
        Size.X != MenuResolution.X || Size.Y != MenuResolution.Y || Pixels.Num() != int64(Size.X) * Size.Y)
    {
        Test.AddError(TEXT("Could not capture the live PIE viewport with Slate enabled."));
        return;
    }

    // 屏幕上已经合成了半透明卡片。把最终图像设为不透明，避免图片查看器再混合一次。
    for (FColor& Pixel : Pixels)
        Pixel.A = 255;
    TArray64<uint8> Png;
    FImageUtils::PNGCompressImageArray(Size.X, Size.Y, Pixels, Png);
    const FString Dir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("Verification"));
    if (Png.Num() <= 32 || !IFileManager::Get().MakeDirectory(*Dir, true))
    {
        Test.AddError(TEXT("Could not prepare the menu PNG or its destination directory."));
        return;
    }
    const auto Write = [&](const FString& Path)
    {
        if (Test.TestTrue(FString::Printf(TEXT("Write %s"), *Path), FFileHelper::SaveArrayToFile(Png, *Path)))
            Test.AddInfo(FString::Printf(TEXT("Menu capture %d x %d: %s"), Size.X, Size.Y, *Path));
    };
    if (bPrimary)
        Write(Dir / TEXT("Rotterdam-Menu-PIE.png"));
    if (!FileName.IsEmpty())
        Write(Dir / FileName);
}

// 只查找当前视口里已经排版的导航按钮。这样即使 Pawn 的开关为真，
// 菜单漏挂到视口上时也会报错，避免只有战场的截图通过检查。
void FindMenuButtons(SWidget& Widget, TArray<TSharedPtr<SButton>>& Buttons)
{
    if (!Widget.GetVisibility().IsVisible())
        return;
    if (Widget.GetTag() == TEXT("BfMenu.Nav") && Widget.GetType() == TEXT("SButton") &&
        Widget.GetCachedGeometry().GetLocalSize().X > 0)
    {
        Buttons.Add(StaticCastSharedRef<SButton>(Widget.AsShared()));
        return;
    }
    if (FChildren* Children = Widget.GetChildren())
    {
        for (int32 Index = 0; Index < Children->Num(); ++Index)
            FindMenuButtons(*Children->GetChildAt(Index), Buttons);
    }
}

class FBfVerifyMenuPIE final : public IAutomationLatentCommand
{
public:
    FBfVerifyMenuPIE(FAutomationTestBase* InTest, ULevelEditorPlaySettings* InSettings)
        : Test(InTest), PlaySettings(InSettings) {}

    bool Update() override
    {
        UWorld* World = GEditor ? GEditor->PlayWorld : nullptr;
        if (!World || World->WorldType != EWorldType::PIE || GetCurrentRunTime() > 120.)
        {
            Test->AddError(TEXT("PIE ended or timed out before menu capture."));
            return Finish();
        }

        APlayerController* PC = World->GetFirstPlayerController();
        auto* Pawn = PC ? Cast<ABfFirstPersonPawn>(PC->GetPawn()) : nullptr;
        UGameViewportClient* Client = World->GetGameViewport();
        TSharedPtr<SViewport> Viewport = Client ? Client->GetGameViewportWidget() : nullptr;
        if (!OpenedAt.IsSet())
        {
            // 预测步由模拟核心推进，和画面的刷新次数分开计数。先确认已经进入实时对局。
            auto* Director = Pawn ? Pawn->GetDirector() : nullptr;
            if (!Director || !Viewport || !Director->GetFrame().has_hud ||
                Director->GetFrame().local_pred_tick < 30)
                return false;
            if (!Test->TestFalse(TEXT("PIE starts with the menu closed"), Pawn->IsMenuOpen()))
                return true;
            Owner = Pawn;
            PausedTick = Director->GetFrame().local_pred_tick;
            bOriginalChinese = BfLanguage::IsChinese();
            Pawn->SetMenuOpen(true);
            OpenedAt = GFrameCounter;
            return false;
        }

        // 等八个引擎帧，给 Slate 留出排版和绘制背景模糊的时间，期间不阻塞游戏线程。
        if (GFrameCounter - OpenedAt.GetValue() < 8)
            return false;
        if (!Pawn || Pawn != Owner.Get() || !Viewport)
            Test->AddError(TEXT("Lost the PIE menu owner or viewport during capture."));
        else if (Test->TestTrue(TEXT("ESC menu remains open after eight frames"), Pawn->IsMenuOpen()))
        {
            if (!Pawn->GetDirector() || !Test->TestEqual(TEXT("Local simulation pauses in the menu"),
                    uint32(Pawn->GetDirector()->GetFrame().local_pred_tick), PausedTick))
                return Finish();
            TArray<TSharedPtr<SButton>> Buttons;
            FindMenuButtons(*Viewport, Buttons);
            if (!Test->TestEqual(TEXT("All menu tabs are laid out in the PIE viewport"), Buttons.Num(), MenuPageCount))
                return Finish();
            // 默认只截当前对局。加 -BfMenuGallery 时，再依次点击侧栏检查四页的中英文排版。
            // 只切换本次试玩的内存状态，不触发设置保存、登录或匹配。
            const bool bGallery = FParse::Param(FCommandLine::Get(), TEXT("BfMenuGallery"));
            const FString FileName = bGallery ? FString::Printf(TEXT("Menu-%s-%s.png"), MenuPages[Shot % MenuPageCount],
                BfLanguage::IsChinese() ? TEXT("zh") : TEXT("en")) : FString();
            SaveMenuCapture(*Test, Viewport.ToSharedRef(), FileName, Shot == 0);
            ++Shot;
            if (bGallery && Shot < 2 * MenuPageCount)
            {
                if (Shot == MenuPageCount)
                    BfLanguage::SetChinese(!bOriginalChinese);
                Buttons[Shot % MenuPageCount]->SimulateClick();
                OpenedAt = GFrameCounter;
                return false;
            }
        }
        return Finish();
    }

private:
    bool Finish()
    {
        if (OpenedAt.IsSet())
            BfLanguage::SetChinese(bOriginalChinese);
        if (auto* Pawn = Owner.Get())
        {
            Pawn->SetMenuOpen(false);
            Test->TestFalse(TEXT("Closed the menu before ending PIE"), Pawn->IsMenuOpen());
        }
        return true;
    }

    FAutomationTestBase* Test;
    // 启动命令会延后执行。强引用保住临时窗口设置，弱引用则允许关卡正常销毁角色。
    TStrongObjectPtr<ULevelEditorPlaySettings> PlaySettings;
    TWeakObjectPtr<ABfFirstPersonPawn> Owner;
    TOptional<uint64> OpenedAt;
    uint32 PausedTick = 0;
    bool bOriginalChinese = true;
    int32 Shot = 0;
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBfMenuPIE, "BfClient.PIE.Menu",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
bool FBfMenuPIE::RunTest(const FString& Parameters)
{
    if (!GEditor || GEditor->PlayWorld || !FSlateApplication::IsInitialized())
    {
        AddError(TEXT("Run menu verification in a Slate editor without an active Play session."));
        return false;
    }

    // 只给本次测试申请独立的 720p 试玩窗口，保留用户平常的编辑器布局和启动偏好。
    auto* Settings = NewObject<ULevelEditorPlaySettings>();
    Settings->NewWindowWidth = MenuResolution.X;
    Settings->NewWindowHeight = MenuResolution.Y;
    Settings->SetPlayNetMode(PIE_Standalone);
    Settings->SetPlayNumberOfClients(1);
    FRequestPlaySessionParams Request;
    Request.EditorPlaySettings = Settings;
    ADD_LATENT_AUTOMATION_COMMAND(FStartPIEForAutomationCommand(Request));
    ADD_LATENT_AUTOMATION_COMMAND(FWaitForShadersToFinishCompiling());
    ADD_LATENT_AUTOMATION_COMMAND(FBfVerifyMenuPIE(this, Settings));
    ADD_LATENT_AUTOMATION_COMMAND(FEndPlayMapCommand());
    return true;
}

#include "Input/Events.h"
#include "InputCoreTypes.h"
#include "SBfDeployMapWidget.h"

namespace
{
// 从本次试玩的窗口向下查找控件。父控件隐藏时整棵分支都不可见，即使子控件还留着上一帧的尺寸。
SWidget* FindDeployWidget(SWidget& Widget, FName Type, FName Tag = NAME_None)
{
    if (!Widget.GetVisibility().IsVisible())
        return nullptr;
    if (Widget.GetType() == Type && (Tag.IsNone() || Widget.GetTag() == Tag) &&
        Widget.GetCachedGeometry().GetLocalSize().GetMin() > 0.)
        return &Widget;
    if (FChildren* Children = Widget.GetChildren())
    {
        for (int32 I = 0; I < Children->Num(); ++I)
            if (auto* Found = FindDeployWidget(*Children->GetChildAt(I), Type, Tag))
                return Found;
    }
    return nullptr;
}

// 在刚刚画出的图标中心发送 Slate 鼠标事件。先转成屏幕坐标，可检查窗口缩放后的命中判断。
bool ClickDeployNode(SBfDeployMapWidget& Map, uint8 Id, bool bDouble)
{
    const auto Center = Map.GetNodeCenter(Id);
    if (!Center.IsSet()) return false;
    const FGeometry& Geometry = Map.GetCachedGeometry();
    const auto Screen = Geometry.LocalToAbsolute(Center.GetValue());
    const TSet<FKey> Held{ EKeys::LeftMouseButton };
    const FPointerEvent Click(0, Screen, Screen, Held, EKeys::LeftMouseButton, 0.f, FModifierKeysState());
    return bDouble ? Map.OnMouseButtonDoubleClick(Geometry, Click).IsEventHandled()
                   : Map.OnMouseButtonDown(Geometry, Click).IsEventHandled();
}

// 每帧只做当前一步。发送请求后先把控制权还给引擎，让模拟核心、相机和界面都有机会更新。
class FBfVerifyRedeployPIE final : public IAutomationLatentCommand
{
public:
    FBfVerifyRedeployPIE(FAutomationTestBase* InTest, ULevelEditorPlaySettings* InSettings)
        : Test(InTest), PlaySettings(InSettings) {}

    bool Update() override
    {
        if (GetCurrentRunTime() > 90.)
        {
            Test->AddError(FString::Printf(TEXT("Redeploy timed out waiting for %s"), WaitingFor));
            return true;
        }
        UWorld* World = GEditor ? GEditor->PlayWorld : nullptr;
        if (!World || World->WorldType != EWorldType::PIE)
            return false;
        APlayerController* PC = World->GetFirstPlayerController();
        auto* Pawn = PC ? Cast<ABfFirstPersonPawn>(PC->GetPawn()) : nullptr;
        auto* Director = Pawn ? Pawn->GetDirector() : nullptr;
        auto* Client = World->GetGameViewport();
        TSharedPtr<SViewport> Viewport = Client ? Client->GetGameViewportWidget() : nullptr;
        if (!Director || !Viewport || PC->GetViewTarget() != Pawn)
            return false;
        const auto& F = Director->GetFrame();
        if (!F.has_hud || !F.has_ui_extras || F.hud.local_slot_id >= SIM_MAX_PLAYERS ||
            F.local_pred_tick < 30 || F.last_ack_tick == 0)
            return false;
        const uint8 Health = F.health[F.hud.local_slot_id];
        const EBfDeployPhase Phase = Pawn->GetDeployPhase();

        if (Step == EStep::Start)
        {
            if (!Test->TestTrue(TEXT("PIE starts in combat without a deploy screen"),
                Health > 0 && Phase == EBfDeployPhase::Alive &&
                !FindDeployWidget(*Viewport, TEXT("SBfDeployOverlay"))))
                return true;
            Pawn->RequestVoluntaryRedeploy();
            Step = EStep::Killcam;
            WaitingFor = TEXT("the voluntary death and killcam");
            return false;
        }

        if (Step == EStep::Killcam)
        {
            if (Health || Phase == EBfDeployPhase::Alive)
                return false;
            if (!Test->TestTrue(TEXT("The voluntary death entered the killcam"),
                Phase == EBfDeployPhase::Killcam && Pawn->GetKillerRecap().bVoluntary))
                return true;
            // 主动重部署的回看很短。用模拟步数等约四分之一秒，低帧率下也能在切换前截图。
            if (!KillcamTick)
                KillcamTick = F.local_pred_tick;
            if (F.local_pred_tick - KillcamTick < 15)
                return false;
            if (!Test->TestTrue(TEXT("The killcam overlay is laid out in PIE"),
                FindDeployWidget(*Viewport, TEXT("SBfDeployOverlay")) != nullptr))
                return true;
            // 复用菜单测试的取图函数，把场景和 Slate 一起保存。最后一个参数为 false，不覆盖菜单截图。
            SaveMenuCapture(*Test, Viewport.ToSharedRef(), TEXT("Rotterdam-Killcam-PIE.png"), false);
            Pawn->SkipKillcamToOverview();
            Step = EStep::Select;
            WaitingFor = TEXT("the tactical overview");
            return false;
        }

        if (Step == EStep::Select)
        {
            if (Phase != EBfDeployPhase::Overview)
                return false;
            // 先试选队友，再回到大本营。这样即使默认选中大本营，也能发现选点按钮失效的问题。
            if (F.ui_extras.squad_next_slot < SIM_MAX_PLAYERS)
            {
                Pawn->SelectDeploySpawnPoint(7);
                Test->TestEqual(TEXT("Can select the living squad"), int32(Pawn->GetSelectedSpawnPoint()), 7);
            }
            Pawn->SelectDeploySpawnPoint(0);
            Pawn->SelectDeployWeapon(SIM_WEAPON_SNIPER);
            SelectedFrame = GFrameCounter;
            SelectedTick = F.local_pred_tick;
            Step = EStep::Overview;
            WaitingFor = TEXT("the overhead camera, cooldown and selected loadout");
            return false;
        }

        auto* Camera = Pawn->FindComponentByClass<UCameraComponent>();
        if (Step == EStep::Overview)
        {
            // 等镜头升到港区上空，且冷却归零后再多等几步，验证角色会停在地图里等待玩家确认。
            if (!Test->TestTrue(TEXT("Manual deployment holds until confirmed"),
                !Health && Phase == EBfDeployPhase::Overview))
                return true;
            if (F.ui_extras.respawn_ticks)
                return false;
            if (!ReadyTick)
                ReadyTick = F.local_pred_tick;
            if (GFrameCounter - SelectedFrame < 8 || F.local_pred_tick - SelectedTick < 54 ||
                F.local_pred_tick - ReadyTick < 6)
                return false;
            Test->TestTrue(TEXT("Overview camera looks down from above the harbor"), Camera &&
                Camera->GetComponentLocation().Z > 3000. && Camera->GetComponentRotation().Pitch < -40.);
            Test->TestTrue(TEXT("Interactive deployment map is visible with the cursor"),
                PC->ShouldShowMouseCursor() && FindDeployWidget(*Viewport, TEXT("SBfDeployMapWidget")));
            Test->TestTrue(TEXT("HQ selected and the core equipped the sniper before deployment"),
                Pawn->GetSelectedSpawnPoint() == 0 && Pawn->GetSelectedDeployWeapon() == SIM_WEAPON_SNIPER &&
                F.hud.weapon == SIM_WEAPON_SNIPER);
            SaveMenuCapture(*Test, Viewport.ToSharedRef(), TEXT("Rotterdam-Deploy-PIE.png"), false);
            // 菜单必须覆盖地图。就绪时也要阻止被遮住的按钮提交部署请求。
            Pawn->SetMenuOpen(true);
            Pawn->RequestDeploy(0, SIM_WEAPON_ASSAULT);
            SelectedFrame = GFrameCounter;
            Step = EStep::Menu;
            WaitingFor = TEXT("the ESC menu above the deployment map");
            return false;
        }
        if (Step == EStep::Menu)
        {
            if (GFrameCounter - SelectedFrame < 3) return false;
            SWidget* Button = FindDeployWidget(*Viewport, TEXT("SButton"), TEXT("BfMenu.Redeploy"));
            Test->TestTrue(TEXT("ESC owns the UI and redeploy is disabled while dead"),
                Pawn->IsMenuOpen() && PC->ShouldShowMouseCursor() && Button && !Button->IsEnabled() &&
                !Pawn->CanDeploy() && !FindDeployWidget(*Viewport, TEXT("SBfDeployOverlay")));
            Pawn->SetMenuOpen(false);
            // 可选的双语截图只改内存里的语言，不会覆盖玩家保存在磁盘上的设置。
            if (bGallery)
            {
                bOriginalChinese = BfLanguage::IsChinese();
                BfLanguage::SetChinese(!bOriginalChinese);
            }
            SelectedFrame = GFrameCounter;
            Step = EStep::Resume;
            WaitingFor = TEXT("the deployment map after closing ESC");
            return false;
        }
        if (Step == EStep::Resume)
        {
            if (GFrameCounter - SelectedFrame < 5) return false;
            if (bGallery)
            {
                SaveMenuCapture(*Test, Viewport.ToSharedRef(), TEXT("Rotterdam-Deploy-Alt-PIE.png"), false);
                BfLanguage::SetChinese(bOriginalChinese);
            }
            auto* Overlay = FindDeployWidget(*Viewport, TEXT("SBfDeployOverlay"));
            if (!Test->TestTrue(TEXT("Closing ESC restores deployment focus and keeps the selection"),
                Overlay && Overlay->HasAnyUserFocusOrFocusedDescendants() && !Health && Pawn->CanDeploy() &&
                Pawn->GetSelectedDeployWeapon() == SIM_WEAPON_SNIPER)) return true;
            if (bGallery)
            {
                // 先单击小队，再双击大本营。这里只发鼠标事件，确认指令必须由地图自己提交。
                auto* Map = static_cast<SBfDeployMapWidget*>(FindDeployWidget(*Viewport, TEXT("SBfDeployMapWidget")));
                if (!Test->TestTrue(TEXT("The active map receives pointer input"), Map != nullptr)) return true;
                if (Pawn->CanTakeOverSquad())
                    Test->TestTrue(TEXT("Single click selects the squad node"),
                        ClickDeployNode(*Map, 7, false) && Pawn->GetSelectedSpawnPoint() == 7);
                if (!Test->TestTrue(TEXT("Double click selects HQ and requests deployment"),
                    ClickDeployNode(*Map, 0, true) && Pawn->GetSelectedSpawnPoint() == 0)) return true;
            }
            else Pawn->RequestDeploy(Pawn->GetSelectedSpawnPoint(), Pawn->GetSelectedDeployWeapon());
            Step = EStep::Spawn;
            WaitingFor = TEXT("the core to confirm deployment");
            return false;
        }

        if (Step == EStep::Spawn)
        {
            // 在核心首次返回存活时检查满血。落地之后可能再次受到伤害，不能把检查拖到那时。
            if (!Health || (Phase != EBfDeployPhase::DeploySwoop && Phase != EBfDeployPhase::Alive))
                return false;
            Test->TestEqual(TEXT("Deployed with full health"), int32(Health), 100);
            Test->TestEqual(TEXT("Deployed with the selected weapon"), int32(F.hud.weapon), int32(SIM_WEAPON_SNIPER));
            Test->TestFalse(TEXT("Cursor hidden on deployment"), PC->ShouldShowMouseCursor());
            Test->TestFalse(TEXT("Deployment overlay removed"), FindDeployWidget(*Viewport, TEXT("SBfDeployOverlay")) != nullptr);
            Step = EStep::Landing;
            WaitingFor = TEXT("the return to first person");
        }
        if (Step == EStep::Landing)
        {
            if (Phase != EBfDeployPhase::Alive) return false;
            Test->TestTrue(TEXT("Landed back at first-person eye height"), Camera && Camera->IsActive() &&
                Camera->GetRelativeLocation().Z > 60. && Camera->GetRelativeLocation().Z < 220.);
            if (!bGallery) return true;
            // 加 -BfDeployGallery 时再走一次真正的菜单按钮和 Q 键，检查连续两次进出部署界面。
            Pawn->SetMenuOpen(true);
            SelectedFrame = GFrameCounter;
            Step = EStep::ClickRedeploy;
            WaitingFor = TEXT("another redeployment using the ESC menu");
            return false;
        }
        if (Step == EStep::ClickRedeploy)
        {
            if (GFrameCounter - SelectedFrame < 3) return false;
            SWidget* Button = FindDeployWidget(*Viewport, TEXT("SButton"), TEXT("BfMenu.Redeploy"));
            if (!Test->TestTrue(TEXT("Redeploy button enabled after landing"), Button && Button->IsEnabled())) return true;
            static_cast<SButton*>(Button)->SimulateClick();
            Step = EStep::Takeover;
            WaitingFor = TEXT("the Q shortcut during cooldown");
            return false;
        }
        if (Step == EStep::Takeover)
        {
            if (Phase != EBfDeployPhase::Killcam) return false;
            if (!Test->TestTrue(TEXT("Menu click closed ESC and started another cooldown"),
                !Pawn->IsMenuOpen() && Pawn->GetRespawnTicks() && Pawn->CanTakeOverSquad())) return true;
            OriginalSlot = F.hud.local_slot_id;
            const FKeyEvent Key(EKeys::Q, FModifierKeysState(), 0u, false, 0, 0);
            FSlateApplication::Get().ProcessKeyDownEvent(Key);
            FSlateApplication::Get().ProcessKeyUpEvent(Key);
            Step = EStep::Squad;
            WaitingFor = TEXT("a living squadmate after Q");
            return false;
        }
        if (F.hud.local_slot_id == OriginalSlot || Phase != EBfDeployPhase::Alive) return false;
        Test->TestTrue(TEXT("Q switched to a living squadmate"), Health && !PC->ShouldShowMouseCursor());
        return true;
    }

private:
    enum class EStep { Start, Killcam, Select, Overview, Menu, Resume, Spawn, Landing, ClickRedeploy, Takeover, Squad };
    EStep Step = EStep::Start;
    FAutomationTestBase* Test;
    // 试玩窗口稍后才创建，用强引用把临时设置保留到测试结束。
    TStrongObjectPtr<ULevelEditorPlaySettings> PlaySettings;
    const TCHAR* WaitingFor = TEXT("the live PIE viewport and first acknowledged inputs");
    uint32 KillcamTick = 0, SelectedTick = 0, ReadyTick = 0;
    uint64 SelectedFrame = 0;
    uint8 OriginalSlot = 0;
    const bool bGallery = FParse::Param(FCommandLine::Get(), TEXT("BfDeployGallery"));
    bool bOriginalChinese = true;
};
}

// 单独开一个和菜单测试同尺寸的真实试玩窗口，结束时一起销毁，不改用户的默认设置。
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBfRedeployPIE, "BfClient.PIE.Redeploy",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
bool FBfRedeployPIE::RunTest(const FString& Parameters)
{
    if (!GEditor || GEditor->PlayWorld || !FSlateApplication::IsInitialized())
    {
        AddError(TEXT("Run redeployment verification in a Slate editor without an active Play session."));
        return false;
    }
    auto* Settings = NewObject<ULevelEditorPlaySettings>();
    Settings->NewWindowWidth = MenuResolution.X;
    Settings->NewWindowHeight = MenuResolution.Y;
    Settings->SetPlayNetMode(PIE_Standalone);
    Settings->SetPlayNumberOfClients(1);
    FRequestPlaySessionParams Request;
    Request.EditorPlaySettings = Settings;
    ADD_LATENT_AUTOMATION_COMMAND(FStartPIEForAutomationCommand(Request));
    ADD_LATENT_AUTOMATION_COMMAND(FWaitForShadersToFinishCompiling());
    ADD_LATENT_AUTOMATION_COMMAND(FBfVerifyRedeployPIE(this, Settings));
    ADD_LATENT_AUTOMATION_COMMAND(FEndPlayMapCommand());
    return true;
}
#endif





#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS
#include "BfContentCatalog.h"
#include "BfHudCanvas.h"
#include "Components/InstancedStaticMeshComponent.h"

namespace
{
// 直接读本局游戏视口。只看中间一半的画面，避免黑屏时仅靠四周的 HUD 亮点通过检查。
void SaveRangeCapture(FAutomationTestBase& Test, FViewport& Viewport, const TCHAR* MapName)
{
    Viewport.Draw(false);
    // Slate 有时会在窗口边缘多留两行。按本次请求的大小取游戏区域，避免缩放图像。
    const FIntPoint Size = Viewport.GetSizeXY().ComponentMin(MenuResolution);
    TArray<FColor> Pixels;
    if (!Test.TestTrue(FString::Printf(TEXT("读取 %s 的实时画面"), MapName),
        Size.X >= 320 && Size.Y >= 180 && GetViewportScreenShot(&Viewport, Pixels, FIntRect(FIntPoint::ZeroValue, Size)) &&
        Pixels.Num() == int64(Size.X) * Size.Y)) return;

    int32 Lit = 0;
    int32 Darkest = 255, Brightest = 0;
    for (int32 Y = Size.Y / 4; Y < 3 * Size.Y / 4; ++Y) {
        for (int32 X = Size.X / 4; X < 3 * Size.X / 4; ++X) {
            const FColor& Pixel = Pixels[Y * Size.X + X];
            const int32 Light = (Pixel.R + 2 * Pixel.G + Pixel.B) / 4;
            Lit += Light > 24;
            Darkest = FMath::Min(Darkest, Light);
            Brightest = FMath::Max(Brightest, Light);
        }
    }
    Test.TestTrue(TEXT("Training area is lit and has contrast"), Lit > Pixels.Num() / 16 && Brightest - Darkest > 50);
    for (auto& Pixel : Pixels) Pixel.A = 255;
    TArray64<uint8> Png;
    FImageUtils::PNGCompressImageArray(Size.X, Size.Y, Pixels, Png);
    const FString Dir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("Verification"));
    const FString Path = Dir / FString::Printf(TEXT("%s-PIE.png"), MapName);
    if (Test.TestTrue(FString::Printf(TEXT("保存 %s 的本次截图"), MapName), Png.Num() > 32 &&
        IFileManager::Get().MakeDirectory(*Dir, true) && FFileHelper::SaveArrayToFile(Png, *Path)))
        Test.AddInfo(FString::Printf(TEXT("%s %dx%d, %d lit center pixels: %s"), MapName, Size.X, Size.Y, Lit, *Path));
}

// 每次按键后都让引擎继续更新。等待的是核心确认的结果，不假设每个画面帧只推进一步模拟。
class FBfVerifyMultiMap final : public IAutomationLatentCommand
{
public:
    FBfVerifyMultiMap(FAutomationTestBase* InTest, ULevelEditorPlaySettings* Settings)
        : Test(InTest), PlaySettings(Settings) {}

    bool Update() override
    {
        if (GetCurrentRunTime() > 90.) {
            Test->AddError(FString::Printf(TEXT("MultiMapAndWeapon timed out waiting for %s"), WaitingFor));
            return true;
        }
        UWorld* World = GEditor ? GEditor->PlayWorld : nullptr;
        if (!World || World->WorldType != EWorldType::PIE) return false;
        auto* PC = World->GetFirstPlayerController();
        auto* Pawn = PC ? Cast<ABfFirstPersonPawn>(PC->GetPawn()) : nullptr;
        auto* Director = Pawn ? Pawn->GetDirector() : nullptr;
        auto* Client = World->GetGameViewport();
        if (!Director || !Client || !Client->Viewport || PC->GetViewTarget() != Pawn) return false;
        const auto& F = Director->GetFrame();
        if (!F.has_hud || F.last_ack_tick == 0 || F.local_pred_tick < 30) return false;
        const auto Send = [PC](FKey Key, bool bPress) {
            PC->InputKey(FInputKeyEventArgs::CreateSimulated(Key, bPress ? IE_Pressed : IE_Released, bPress ? 1.f : 0.f));
        };

        if (Step == EStep::Start) {
            if (!Test->TestEqual(TEXT("地图目录包含四张地图"), BfContentCatalog::GetMaps().Num(), 4) ||
                !Test->TestEqual(TEXT("装备目录包含八种装备"), BfContentCatalog::GetWeaponCount(), 8) ||
                !Test->TestEqual(TEXT("开局核心已加载八种装备"), Director->GetWeaponCount(), 8)) return true;
            // 菜单从 JSON 读取名称，核心从二进制文件读取参数。逐槽比对可以发现只更新了一边的情况。
            for (const auto& Entry : BfContentCatalog::GetWeapons()) {
                SimWeaponInfo Info{};
                if (!Test->TestTrue(FString::Printf(TEXT("核对第 %d 槽的编号、名称和参数"), Entry.Id + 1),
                    Director->GetWeaponInfo(Entry.Id, Info) && Info.id == Entry.Id && Entry.Slug == UTF8_TO_TCHAR(Info.slug) &&
                    Info.ammo == Entry.Ammo && Info.reload_ticks == Entry.ReloadTicks)) return true;
            }
            Test->TestEqual(TEXT("Default battlefield"), Director->GetCurrentMapId(), FString(TEXT("rotterdam_greybox")));
            Test->TestEqual(TEXT("Initial theme"), Director->GetCurrentThemeId(), FString(TEXT("rotterdam_harbor")));
            Send(EKeys::Five, true);
            Step = EStep::Select;
            WaitingFor = TEXT("slot 5, full magazine and visible model");
            return false;
        }
        if (Step == EStep::Select) {
            if (F.hud.weapon != 4 || F.hud.ammo != 60 || !Pawn->IsWeaponModelVisible(4)) return false;
            Send(EKeys::Five, false);
            Test->TestEqual(TEXT("Slot 5 selected by keyboard"), int32(F.hud.weapon), 4);
            Test->TestEqual(TEXT("Initial magazine"), int32(F.hud.ammo), 60);
            Test->TestTrue(TEXT("LMG is visible and previous mesh hidden"),
                           Pawn->IsWeaponModelVisible(4) && !Pawn->IsWeaponModelVisible(0));
            Send(EKeys::LeftMouseButton, true);
            Step = EStep::Fire;
            WaitingFor = TEXT("primary fire to consume ammunition");
            return false;
        }
        if (Step == EStep::Fire) {
            if (F.hud.weapon != 4 || F.hud.ammo >= 60) return false;
            Send(EKeys::LeftMouseButton, false);
            Test->TestTrue(TEXT("Primary input consumed LMG ammunition"), F.hud.ammo < 60);
            Test->AddInfo(FString::Printf(TEXT("Slot 5 confirmed at tick %u, magazine 60 -> %d"),
                                          F.local_pred_tick, int32(F.hud.ammo)));
            // 先确认无效地图不会替换当前对局，再检查真正切图后旧帧已经清空。
            const uint64 Generation = Director->GetCoreGeneration();
            Test->TestFalse(TEXT("Reject missing map"), Director->SwitchLocalMap(TEXT("missing_pie_map")));
            Test->TestEqual(TEXT("Keep previous match on failure"), Director->GetCoreGeneration(), Generation);
            if (!Test->TestTrue(TEXT("Start proving ground"), Director->SwitchLocalMap(TEXT("proving_ground")))) return true;
            Test->TestEqual(TEXT("New map id"), Director->GetCurrentMapId(), FString(TEXT("proving_ground")));
            Test->TestEqual(TEXT("Training theme"), Director->GetCurrentThemeId(), FString(TEXT("training_range")));
            Test->TestTrue(TEXT("New core starts with no previous frame"),
                           Director->GetCoreGeneration() > Generation && !Director->GetFrame().has_hud);
            Step = EStep::Range;
            WaitingFor = TEXT("acknowledged proving ground simulation and camera");
            return false;
        }
        if (Step == EStep::Range) {
            if (F.local_pred_tick < 45) return false;
            Test->TestEqual(TEXT("Range objectives"), int32(F.hud.flag_count), 3);
            Test->TestEqual(TEXT("Range buildings"), int32(F.building_count), 2);
            Test->TestEqual(TEXT("靶场有八种装备"), Director->GetWeaponCount(), 8);
            Test->TestTrue(TEXT("Range soldiers"), F.player_count > 1);
            // 不仅检查是否生成了组件，也要让靶面与旁边的普通墙体得到不同反馈。
            Test->TestTrue(TEXT("Range target and plain wall have different impact responses"),
                Director->IsRangeMetalImpact(FVector(3560,0,149)) &&
                !Director->IsRangeMetalImpact(FVector(3560,300,149)));
            Test->TestTrue(TEXT("Local equipment starts with a ready frag grenade"),
                Pawn->GetGadgetId() == 2 && Pawn->GetGadgetCooldownDuration() == 12.f &&
                Pawn->GetGadgetCooldownRemaining() == 0.f);
            Test->TestTrue(TEXT("No canal or bridge footprints"), Director->GetBridgeBounds().IsEmpty() &&
                           Director->GetBankBounds().Num() == 1);
            Test->TestTrue(TEXT("Range geometry replaced the canal and clock tower"),
                           HasBatch(*Director, TEXT("RangeSlab")) && !HasBatch(*Director, TEXT("NieuweMaas")) &&
                           !HasBatch(*Director, TEXT("ClockFace")));
            Test->AddInfo(FString::Printf(TEXT("Proving ground tick %u, ACK %u, %u players, %u buildings, %d flags"),
                F.local_pred_tick, F.last_ack_tick, F.player_count, F.building_count, int32(F.hud.flag_count)));
            // 新对局从默认装备开始。直接请求带第五槽回大本营，不能把装备的高位误当成据点 1。
            Pawn->RequestVoluntaryRedeploy();
            Step = EStep::Overview;
            WaitingFor = TEXT("manual deployment on the new map");
            return false;
        }
        if (Step == EStep::Overview) {
            if (Pawn->GetDeployPhase() == EBfDeployPhase::Killcam) Pawn->SkipKillcamToOverview();
            if (!Pawn->CanDeploy()) return false;
            Pawn->RequestDeploy(0, 4);
            Step = EStep::Deploy;
            WaitingFor = TEXT("the fifth slot after deployment at HQ");
            return false;
        }
        if (Step == EStep::Deploy) {
            if (F.hud.local_slot_id >= SIM_MAX_PLAYERS || !F.health[F.hud.local_slot_id] ||
                Pawn->GetDeployPhase() != EBfDeployPhase::Alive) return false;
            Test->TestTrue(TEXT("HQ deployment retained slot 5 and its full magazine"),
                           F.hud.weapon == 4 && F.hud.ammo == 60 && Pawn->IsWeaponModelVisible(4));
            Test->TestTrue(TEXT("Spawn choice remained HQ"),
                           Pawn->GetSelectedSpawnPoint() == 0 &&
                           FVector::Dist2D(Pawn->GetActorLocation(), Pawn->GetSpawnPosition(0)) < 300.);
            Test->AddInfo(FString::Printf(TEXT("HQ deployment at tick %u, equipment %d, ammo %d"),
                F.local_pred_tick, int32(F.hud.weapon), int32(F.hud.ammo)));
            // 再画几帧，让镜头从俯视切回第一人称后稍微稳定下来。
            CaptureFrame = GFrameCounter + 4;
            Step = EStep::Capture;
            WaitingFor = TEXT("the first-person range view");
            return false;
        }
        if (Step == EStep::Capture) {
            if (GFrameCounter < CaptureFrame) return false;
            SaveRangeCapture(*Test, *Client->Viewport, TEXT("ProvingGround"));
            // 靶场与货场共用主题。等新对局确认输入后，用地图编号和实时据点数区分两张地图。
            if (!Test->TestTrue(TEXT("Start Dockyard Depot"), Director->SwitchLocalMap(TEXT("dockyard_depot")))) return true;
            Step = EStep::Dockyard;
            WaitingFor = TEXT("the acknowledged Dockyard Depot match");
            return false;
        }
        if (Step == EStep::Dockyard) {
            Test->TestEqual(TEXT("Dockyard map id"), Director->GetCurrentMapId(), FString(TEXT("dockyard_depot")));
            Test->TestEqual(TEXT("Dockyard objectives"), int32(F.hud.flag_count), 5);
            Test->TestTrue(TEXT("Dockyard target follows the wider perimeter"),
                Director->IsRangeMetalImpact(FVector(5560,0,148)));
            Test->TestEqual(TEXT("Dockyard buildings"), int32(F.building_count), 4);
            Test->TestEqual(TEXT("货场有八种装备"), Director->GetWeaponCount(), 8);
            CheckRangeGeometry(*Director, false);
            SaveRangeCapture(*Test, *Client->Viewport, TEXT("DockyardDepot"));
            Test->AddInfo(FString::Printf(TEXT("Dockyard Depot tick %u, ACK %u, %u buildings, %d flags, %d weapons"),
                F.local_pred_tick, F.last_ack_tick, F.building_count, int32(F.hud.flag_count), Director->GetWeaponCount()));
            if (!Test->TestTrue(TEXT("进入战壕前哨"), Director->SwitchLocalMap(TEXT("trench_outpost")))) return true;
            Step = EStep::Trench;
            WaitingFor = TEXT("the acknowledged Trench Outpost match");
            return false;
        }
        if (Step == EStep::Trench) {
            Test->TestEqual(TEXT("战壕前哨地图编号"), Director->GetCurrentMapId(), FString(TEXT("trench_outpost")));
            Test->TestEqual(TEXT("战壕前哨据点数"), int32(F.hud.flag_count), 4);
            Test->TestEqual(TEXT("战壕前哨可破坏建筑数"), int32(F.building_count), 3);
            Test->TestEqual(TEXT("战壕前哨有八种装备"), Director->GetWeaponCount(), 8);
            CheckRangeGeometry(*Director, true);
            // 槽位从 0 编号。按下数字 8 后等待核心返回编号 7，再读实际显示的模型和余量。
            Send(EKeys::Eight, true);
            Step = EStep::Eighth;
            WaitingFor = TEXT("the eighth slot on Trench Outpost");
            return false;
        }
        if (Step == EStep::Eighth) {
            if (F.hud.weapon != 7 || !Pawn->IsWeaponModelVisible(7)) return false;
            Send(EKeys::Eight, false);
            Test->TestEqual(TEXT("第八槽初始余量"), int32(F.hud.ammo), 6);
            SaveRangeCapture(*Test, *Client->Viewport, TEXT("TrenchOutpost"));
            Test->AddInfo(FString::Printf(TEXT("Trench Outpost tick %u, ACK %u, %u buildings, %d flags, %d weapons, slot %d"),
                F.local_pred_tick, F.last_ack_tick, F.building_count, int32(F.hud.flag_count), Director->GetWeaponCount(),
                int32(F.hud.weapon) + 1));
            // 再次搭建原地图，检查反复切图没有重名组件、残余灯光或旧地板。
            if (!Test->TestTrue(TEXT("Return to Rotterdam"), Director->SwitchLocalMap(TEXT("rotterdam_greybox")))) return true;
            Step = EStep::Return;
            WaitingFor = TEXT("the restored harbor match");
            return false;
        }
        Test->TestEqual(TEXT("Restored map id"), Director->GetCurrentMapId(), FString(TEXT("rotterdam_greybox")));
        Test->TestEqual(TEXT("Restored harbor objectives"), int32(F.hud.flag_count), 3);
        Test->TestFalse(TEXT("Range impact volumes cleared on map switch"),
                        Director->IsRangeMetalImpact(FVector(5560,0,148)));
        Test->TestEqual(TEXT("返回港区后仍有八种装备"), Director->GetWeaponCount(), 8);
        Test->TestTrue(TEXT("Only harbor scenery remains after the round trip"),
            F.building_count == 4 && HasBatch(*Director, TEXT("NieuweMaas")) && HasBatch(*Director, TEXT("ClockFace")) &&
            !HasBatch(*Director, TEXT("RangeSlab")) && !HasBatch(*Director, TEXT("SmapWedges")));
        return true;
    }

private:
    static const UInstancedStaticMeshComponent* FindBatch(const ABfRenderDirectorActor& Director, const TCHAR* Label)
    {
        TInlineComponentArray<UInstancedStaticMeshComponent*> Batches;
        Director.GetComponents(Batches);
        for (const auto* Batch : Batches)
            if (Batch->IsRegistered() && Batch->GetName().StartsWith(Label) && Batch->GetInstanceCount() > 0) return Batch;
        return nullptr;
    }

    static bool HasBatch(const ABfRenderDirectorActor& Director, const TCHAR* Label)
    {
        return FindBatch(Director, Label) != nullptr;
    }

    // 直接查场景里已经注册的实例。以下坐标按两张烘焙图中的实测顶点换算，单位为厘米。
    void CheckRangeGeometry(const ABfRenderDirectorActor& Director, bool bTrench) const
    {
        Test->TestEqual(TEXT("只有场地底板算作地面"), Director.GetBankBounds().Num(), 1);
        const auto* Slab = FindBatch(Director, TEXT("RangeSlab"));
        const auto* Wedges = FindBatch(Director, TEXT("SmapWedges"));
        if (!Test->TestTrue(TEXT("斜坡和方块使用不同的网格"), Slab && Wedges && Wedges->GetStaticMesh() &&
                            Wedges->GetStaticMesh() != Slab->GetStaticMesh())) return;
        Test->TestEqual(TEXT("六顶点斜坡实例数"), Wedges->GetInstanceCount(), bTrench ? 10 : 6);

        // 标准楔形沿局部 X 轴上升。把两端的中点变换到场景，检查上坡方向和高度，也检查坡宽。
        const auto HasRamp = [Wedges](FVector Low, FVector High) {
            for (int32 I = 0; I < Wedges->GetInstanceCount(); ++I) {
                FTransform T;
                if (Wedges->GetInstanceTransform(I, T) && T.TransformPosition({-50, 0, -50}).Equals(Low, .1) &&
                    T.TransformPosition({50, 0, 50}).Equals(High, .1) && FMath::IsNearlyEqual(T.GetScale3D().Y, 3., .001))
                    return true;
            }
            return false;
        };
        Test->TestTrue(TEXT("两条互相垂直的坡道都从地面接到平台"), bTrench
            ? HasRamp({-1950, 1275, 0}, {-2550, 1275, 150}) && HasRamp({0, 1350, 0}, {0, 450, 300})
            : HasRamp({-3400, 2300, 0}, {-2400, 2300, 320}) && HasRamp({0, 730, 0}, {0, 1090, 120}));

        // 模拟坐标绕 +Z 转 30 度后，原本向右的单位向量会向上抬半个单位。负角度则向下。
        const FVector Positive = bTrench ? FVector(-2300, 2109.02, 92.94) : FVector(-2100, 930, 136.60);
        const FVector Negative = bTrench ? FVector(-2300, 2250.98, 92.94) : FVector(2100, 930, 136.60);
        bool bPositive = false, bNegative = false;
        int32 Tilted = 0;
        for (int32 I = 0; I < Slab->GetInstanceCount(); ++I) {
            FTransform T;
            if (!Slab->GetInstanceTransform(I, T)) continue;
            const double Rise = T.TransformVectorNoScale(FVector::RightVector).Z;
            if (FMath::IsNearlyEqual(FMath::Abs(Rise), .5, .001)) {
                ++Tilted;
                bPositive |= T.GetLocation().Equals(Positive, .1) && Rise > 0.;
                bNegative |= T.GetLocation().Equals(Negative, .1) && Rise < 0.;
            }
        }
        Test->TestEqual(TEXT("斜放掩体数"), Tilted, bTrench ? 8 : 4);
        Test->TestTrue(TEXT("正负角度的掩体与烘焙朝向一致"), bPositive && bNegative);
    }

    enum class EStep { Start, Select, Fire, Range, Overview, Deploy, Capture, Dockyard, Trench, Eighth, Return };
    uint64 CaptureFrame = 0;
    EStep Step = EStep::Start;
    FAutomationTestBase* Test;
    TStrongObjectPtr<ULevelEditorPlaySettings> PlaySettings;
    const TCHAR* WaitingFor = TEXT("the first acknowledged local match");
};
}

// 使用独立的真实试玩窗口，保留用户的编辑器窗口设置。
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBfMultiMapAndWeaponPIE, "BfClient.PIE.MultiMapAndWeapon",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
bool FBfMultiMapAndWeaponPIE::RunTest(const FString& Parameters)
{
    if (!GEditor || GEditor->PlayWorld) {
        AddError(TEXT("Run multi-map verification with no active Play session."));
        return false;
    }
    auto* Settings = NewObject<ULevelEditorPlaySettings>();
    Settings->NewWindowWidth = 1280;
    Settings->NewWindowHeight = 720;
    Settings->SetPlayNetMode(PIE_Standalone);
    Settings->SetPlayNumberOfClients(1);
    FRequestPlaySessionParams Request;
    Request.EditorPlaySettings = Settings;
    ADD_LATENT_AUTOMATION_COMMAND(FStartPIEForAutomationCommand(Request));
    ADD_LATENT_AUTOMATION_COMMAND(FWaitForShadersToFinishCompiling());
    ADD_LATENT_AUTOMATION_COMMAND(FBfVerifyMultiMap(this, Settings));
    ADD_LATENT_AUTOMATION_COMMAND(FEndPlayMapCommand());
    return true;
}

// 音频用实际混音器合成并比较采样，不需要修改电脑的音量或录制系统声音。
void BfVerifyAudioMix(FAutomationTestBase& Test);
// 先验证据点、轮盘和连杀计时，再用真实按键验证输入与显示。
void BfVerifyCombatState(FAutomationTestBase& Test);
void BfVerifyLobbyData(FAutomationTestBase& Test);

namespace
{
// 用与游戏相同的读写函数，临时文件放在工程的 Saved 目录，避免覆盖玩家自己的偏好。
void CheckPreferences(FAutomationTestBase& Test, ABfFirstPersonPawn& Pawn)
{
    const FString Folder = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir());
    const FString Path = FPaths::CreateTempFilename(*Folder, TEXT("BfUserSettings-"), TEXT(".ini"));
    FBfUserSettings Settings;
    Settings.AmbienceVolume = .37f;
    Settings.SfxVolume = 0.f;
    Settings.bInvertMouseY = Settings.bToggleAds = Settings.bToggleCrouch = Settings.bVSync = true;
    Settings.CrosshairStyle = 2;
    Settings.CrosshairColorIndex = 3;
    Settings.CrosshairThickness = 1.75f;
    Settings.FrameRateLimit = 144;
    Settings.WindowMode = 1;
    Test.TestTrue(TEXT("可写入独立设置文件"), FBfUserSettings::Save(Settings, Path));
    Settings.ServerUrl = TEXT("http://lobby.invalid:18442");
    Settings.DirectEndpoint = TEXT("game.invalid:27018");
    Settings.LastUsername = TEXT("测试玩家");
    Settings.AmbienceVolume = .91f;
    // 预览新颜色时自动保存连接信息，磁盘里的准星仍应保持上次主动保存的琥珀色。
    Settings.CrosshairColorIndex = 4;
    Settings.CrosshairThickness = .5f;
    Test.TestTrue(TEXT("自动保存联机信息"), FBfUserSettings::SaveConnection(Settings, Path));
    const auto Saved = FBfUserSettings::Load(Path);
    Test.TestTrue(TEXT("自动保存不覆盖音量，环境与音效各自持久化"),
        FMath::IsNearlyEqual(Saved.AmbienceVolume, .37f) && Saved.SfxVolume == 0.f);
    Test.TestTrue(TEXT("重新读取鼠标、开镜和蹲伏偏好"), Saved.bInvertMouseY && Saved.bToggleAds && Saved.bToggleCrouch);
    Test.TestTrue(TEXT("重新读取帧率、窗口、垂直同步与准星"),
        Saved.FrameRateLimit == 144 && Saved.WindowMode == 1 && Saved.bVSync && Saved.CrosshairStyle == 2);
    Test.TestTrue(TEXT("自动保存联机信息不会覆盖准星颜色与粗细"),
        Saved.CrosshairColorIndex == 3 && Saved.GetCrosshairColor() == FBfUserSettings::CrosshairColors[3] &&
        FMath::IsNearlyEqual(Saved.CrosshairThickness, 1.75f));
    Test.TestTrue(TEXT("自动保存的地址与账号能读回"), Saved.ServerUrl == Settings.ServerUrl &&
        Saved.DirectEndpoint == Settings.DirectEndpoint && Saved.LastUsername == Settings.LastUsername);
    // 模拟手工编辑越界的数值，只覆盖本测试创建的临时文件。
    Test.TestTrue(TEXT("写入越界的测试配置"), FFileHelper::SaveStringToFile(
        TEXT("[Player]\nCrosshairColorIndex=-1\nCrosshairThickness=6.0\n"), *Path));
    const auto Bounded = FBfUserSettings::Load(Path);
    Test.TestTrue(TEXT("未知色号回退为白色，过粗的线限制在滑块上限"),
        Bounded.CrosshairColorIndex == 0 && Bounded.GetCrosshairColor() == FBfUserSettings::CrosshairColors[0] &&
        Bounded.CrosshairThickness == FBfUserSettings::MaxCrosshairThickness);
    IFileManager::Get().Delete(*Path);

    // 只修改此局内存。确认引擎已经收到显示设置，而且试玩窗口仍由编辑器管理。
    Pawn.GetUserSettings() = Saved;
    if (auto* Display = GEngine->GetGameUserSettings())
    {
        const auto Before = Display->GetFullscreenMode();
        Pawn.ApplyUserSettings();
        Test.TestTrue(TEXT("帧率与垂直同步已应用，试玩窗口模式保持原样"),
            Display->GetFrameRateLimit() == 144.f && Display->IsVSyncEnabled() && Display->GetFullscreenMode() == Before);
    }
    else Test.AddError(TEXT("无法读取引擎画面设置"));
}

// 只读右下角道具栏的文字区，避开进度条和左边的 G 键。就绪是绿色，剩余秒数是冰蓝色。
// 两种语言的字宽不同，按颜色数像素，这样也能发现计时器在走、画面却没更新的问题。
void CheckGadgetBadge(FAutomationTestBase& Test, FViewport& Viewport, float HudScale, bool bReady)
{
    Viewport.Draw(false);
    const FIntPoint Size = Viewport.GetSizeXY();
    const float Scale = HudScale * FMath::Min(Size.X / 1000.f, Size.Y / 740.f);
    // 从装备栏底边往上依次扣除快捷槽、名称、余量和道具栏的高度，与 DrawKit 排版对应。
    const float Right = Size.X - BfHud::SideMargin * Scale;
    const float Top = Size.Y - (BfHud::BottomMargin + 26.f + 35.f + 66.f + 43.f) * Scale;
    const FIntRect Area(FMath::FloorToInt(Right - 62.f * Scale), FMath::FloorToInt(Top + 5.f * Scale),
                        FMath::CeilToInt(Right - 8.f * Scale), FMath::CeilToInt(Top + 26.f * Scale));
    TArray<FColor> Pixels;
    if (!Test.TestTrue(TEXT("读取当前试玩窗口的道具提示"), GetViewportScreenShot(&Viewport, Pixels, Area) &&
                       Pixels.Num() == Area.Width() * Area.Height())) return;
    int32 Green = 0, Blue = 0;
    for (const FColor& Pixel : Pixels) {
        Green += Pixel.G > 128 && Pixel.G > Pixel.B + 40 && Pixel.G > Pixel.R + 25;
        Blue += Pixel.B > 128 && Pixel.B > Pixel.R + 50 && Pixel.B > Pixel.G + 15;
    }
    Test.AddInfo(FString::Printf(TEXT("道具栏文字区有 %d 个绿色像素、%d 个冰蓝色像素"), Green, Blue));
    if (bReady) Test.TestTrue(TEXT("按 G 前显示绿色就绪提示"), Green > 4 && Green > Blue);
    else Test.TestTrue(TEXT("按 G 后显示冰蓝色倒计时"), Blue > 4 && Blue > Green);
}

class FBfCheckOverlays final : public IAutomationLatentCommand
{
public:
    explicit FBfCheckOverlays(FAutomationTestBase* InTest) : Test(InTest) {}

    bool Update() override
    {
        if (GetCurrentRunTime() > 90.)
        {
            Test->AddError(FString::Printf(TEXT("界面与输入测试在第 %d 步超时"), int32(Step)));
            return true;
        }
        UWorld* W = GEditor ? GEditor->PlayWorld : nullptr;
        auto* PC = W ? W->GetFirstPlayerController() : nullptr;
        auto* Pawn = PC ? Cast<ABfFirstPersonPawn>(PC->GetPawn()) : nullptr;
        auto* HUD = PC ? Cast<ABfTacticalHUD>(PC->GetHUD()) : nullptr;
        auto* Director = Pawn ? Pawn->GetDirector() : nullptr;
        auto* Client = W ? W->GetGameViewport() : nullptr;
        if (!Director || !HUD || !Client || !Client->Viewport || !Client->GetGameViewportWidget()) return false;
        const auto& F = Director->GetFrame();
        if (!F.has_hud || F.local_pred_tick < 20 || !F.last_ack_tick || GFrameCounter < NextFrame) return false;
        const auto Send = [PC](FKey Key, bool bDown)
        {
            PC->InputKey(FInputKeyEventArgs::CreateSimulated(Key, bDown ? IE_Pressed : IE_Released, bDown ? 1.f : 0.f));
        };
        // 每次发键后至少让输入、角色和画布各走一帧，再查看真实控件状态。
        NextFrame = GFrameCounter + 2;
        switch (Step)
        {
        case EStep::Start:
            Test->TestTrue(TEXT("进入对局时三层界面均收起"),
                !HUD->IsScoreboardOpen() && !HUD->IsFullMapOpen() && !HUD->IsCommoRoseOpen());
            Test->TestTrue(TEXT("本地道具已就绪，冷却时长为 12 秒"), Pawn->GetGadgetId() == 2 &&
                Pawn->GetGadgetCooldownDuration() == 12.f && Pawn->GetGadgetCooldownRemaining() == 0.f);
            CheckGadgetBadge(*Test, *Client->Viewport, Pawn->GetUserSettings().HudScale, true);
            Send(EKeys::G, true);
            Step = EStep::Gadget;
            break;
        case EStep::Gadget:
            Send(EKeys::G, false);
            CooldownStart = Pawn->GetGadgetCooldownRemaining();
            Test->TestTrue(TEXT("通过控制器按 G 触发道具冷却"), CooldownStart > 0.f && CooldownStart <= 12.f);
            GadgetTick = F.local_pred_tick;
            Step = EStep::Cooldown;
            break;
        case EStep::Cooldown:
        {
            // 画面刷新率和模拟步频不同。松键后等模拟再走几步，确认倒计时继续减少。
            if (F.local_pred_tick - GadgetTick < 3) return false;
            const float Remaining = Pawn->GetGadgetCooldownRemaining();
            Test->TestTrue(TEXT("松开 G 后冷却继续倒数"), Remaining > 0.f && Remaining < CooldownStart);
            CheckGadgetBadge(*Test, *Client->Viewport, Pawn->GetUserSettings().HudScale, false);
            Test->AddInfo(FString::Printf(TEXT("G 键道具冷却从 %.2f 秒降至 %.2f 秒"), CooldownStart, Remaining));
            Send(EKeys::Tab, true);
            Step = EStep::Board;
            break;
        }
        case EStep::Board:
            Test->TestTrue(TEXT("按住 Tab 展开计分板"), HUD->IsScoreboardOpen());
            Send(EKeys::Tab, false);
            Send(EKeys::M, true);
            Step = EStep::Map;
            break;
        case EStep::Map:
            Test->TestTrue(TEXT("松开 Tab 并按 M 打开战术地图"), !HUD->IsScoreboardOpen() && HUD->IsFullMapOpen());
            Send(EKeys::M, false);
            Step = EStep::MapHeld;
            break;
        case EStep::MapHeld:
            Test->TestTrue(TEXT("松开 M 后地图仍打开"), HUD->IsFullMapOpen());
            Send(EKeys::M, true);
            Step = EStep::CloseMap;
            break;
        case EStep::CloseMap:
            Test->TestFalse(TEXT("再次按 M 关闭地图"), HUD->IsFullMapOpen());
            Send(EKeys::M, false);
            Send(EKeys::V, true);
            Step = EStep::Rose;
            break;
        case EStep::Rose:
            Test->TestTrue(TEXT("按住 V 展开通讯轮盘"), HUD->IsCommoRoseOpen());
            Send(EKeys::V, false);
            Step = EStep::CloseRose;
            break;
        case EStep::CloseRose:
            Test->TestFalse(TEXT("松开 V 收起通讯轮盘"), HUD->IsCommoRoseOpen());
            Send(EKeys::One, true);
            Step = EStep::First;
            break;
        case EStep::First:
            if (F.hud.weapon != 0) return false;
            Send(EKeys::One, false);
            Send(EKeys::MouseScrollUp, true);
            Step = EStep::Last;
            break;
        case EStep::Last:
        {
            const int32 Last = FMath::Min(32, Director->GetWeaponCount()) - 1;
            if (F.hud.weapon != Last) return false;
            Test->TestTrue(TEXT("向上滚动从第一项回到目录尾部，模型同步切换"), Last >= 4 && Pawn->IsWeaponModelVisible(Last));
            Send(EKeys::MouseScrollUp, false);
            Send(EKeys::MouseScrollDown, true);
            Step = EStep::Wrap;
            break;
        }
        case EStep::Wrap:
            if (F.hud.weapon != 0) return false;
            Test->TestTrue(TEXT("向下滚动回到第一项"), Pawn->IsWeaponModelVisible(0));
            Send(EKeys::MouseScrollDown, false);
            Original = Pawn->GetUserSettings();
            CheckPreferences(*Test, *Pawn);
            Send(EKeys::Two, true);
            Step = EStep::Scope;
            break;
        case EStep::Scope:
            if (F.hud.weapon != SIM_WEAPON_SNIPER) return false;
            Send(EKeys::Two, false);
            Send(EKeys::RightMouseButton, true);
            Step = EStep::Aim;
            break;
        case EStep::Aim:
            Send(EKeys::RightMouseButton, false);
            Step = EStep::Aimed;
            break;
        case EStep::Aimed:
            if (!Pawn->IsScopeReady()) return false;
            Test->TestFalse(TEXT("切换开镜后松键仍在镜内，三维模型已隐藏"), Pawn->IsWeaponModelVisible(SIM_WEAPON_SNIPER));
            Send(EKeys::RightMouseButton, true);
            Step = EStep::Return;
            break;
        case EStep::Return:
            if (Pawn->IsAiming()) return false;
            Send(EKeys::RightMouseButton, false);
            Test->TestTrue(TEXT("再次点击后模型恢复"), Pawn->IsWeaponModelVisible(SIM_WEAPON_SNIPER));
            Pawn->SetMenuOpen(true);
            Step = EStep::Settings;
            break;
        case EStep::Settings:
        {
            TArray<TSharedPtr<SButton>> Nav;
            FindMenuButtons(*Client->GetGameViewportWidget(), Nav);
            if (Nav.Num() != MenuPageCount) return false;
            Nav.Last()->SimulateClick();
            Step = EStep::Reset;
            break;
        }
        case EStep::Reset:
        {
            // 点击真正的 Slate 按钮，防止重置函数本身正确、菜单却仍然覆盖了整个设置对象。
            auto* Reset = FindDeployWidget(*Client->GetGameViewportWidget(), TEXT("SButton"), TEXT("BfMenu.ResetDefaults"));
            if (!Reset) return false;
            const auto Before = Pawn->GetUserSettings();
            static_cast<SButton*>(Reset)->SimulateClick();
            const auto& After = Pawn->GetUserSettings();
            Test->TestTrue(TEXT("恢复默认保留平台地址、直连地址和账号"), After.ServerUrl == Before.ServerUrl &&
                After.DirectEndpoint == Before.DirectEndpoint && After.LastUsername == Before.LastUsername);
            Test->TestTrue(TEXT("其他偏好已恢复默认"), !After.bToggleAds && !After.bInvertMouseY &&
                !After.bToggleCrouch && After.AmbienceVolume == .85f && !After.bVSync && After.FrameRateLimit == 0);
            Test->TestTrue(TEXT("恢复默认重置准星样式、颜色与粗细"), After.CrosshairStyle == 0 &&
                After.CrosshairColorIndex == 0 && After.CrosshairThickness == 1.f);
            Pawn->GetUserSettings() = Original;
            Pawn->ApplyUserSettings();
            Pawn->SetMenuOpen(false);
            return true;
        }
        }
        return false;
    }
private:
    enum class EStep { Start, Gadget, Cooldown, Board, Map, MapHeld, CloseMap, Rose, CloseRose, First, Last, Wrap,
                       Scope, Aim, Aimed, Return, Settings, Reset };
    EStep Step = EStep::Start;
    FAutomationTestBase* Test;
    uint64 NextFrame = 0;
    uint32 GadgetTick = 0;
    float CooldownStart = 0.f;
    FBfUserSettings Original;
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBfOverlaysAndControlsPIE, "BfClient.PIE.OverlaysAndControls",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
bool FBfOverlaysAndControlsPIE::RunTest(const FString& Parameters)
{
    if (!GEditor || GEditor->PlayWorld || !FSlateApplication::IsInitialized())
    {
        AddError(TEXT("请先结束正在运行的试玩，再启动界面与输入测试。"));
        return false;
    }
    BfVerifyAudioMix(*this);
    BfVerifyCombatState(*this);
    BfVerifyLobbyData(*this);
    ADD_LATENT_AUTOMATION_COMMAND(FStartPIECommand(false));
    ADD_LATENT_AUTOMATION_COMMAND(FBfCheckOverlays(this));
    ADD_LATENT_AUTOMATION_COMMAND(FEndPlayMapCommand());
    return true;
}
#endif
