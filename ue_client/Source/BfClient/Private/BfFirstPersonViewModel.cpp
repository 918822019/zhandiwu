#include "BfFirstPersonViewModel.h"
#include "BfDeployController.h"
#include "BfRenderDirectorActor.h"
#include "Components/SceneComponent.h"
#include "GameFramework/PlayerController.h"
#include "UObject/UObjectGlobals.h"
#include "BfFirstPersonPawn.h"
#include "BfContentCatalog.h"
#include "BfTailoring.h"
#include "BfWeaponRegistry.h"
#include "Camera/CameraComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "Materials/MaterialInstanceDynamic.h"

// 这里绘制本地玩家在第一人称视角下看到的手臂和道具。模型跟随相机移动，不参与场景碰撞。
// Original viewmodel, built from reusable contour meshes. All calculations in
// this file are local to the camera and have no effect on the simulated match.
// 先为各种表面准备材质，再把可见的模型挂到能单独转动的节点上。
void FBfFirstPersonViewModel::BuildViewModel()
{
    using namespace BfWeaponRegistry;
    using Pattern = BfTailoring::EPattern;
    using BfTailoring::Mesh;
    auto* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
    auto* Tube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));
    auto* Ball = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Sphere.Sphere"));
    auto* Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/Harbor/M_Painted.M_Painted"));
    if (!Base) Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
    auto* Glow = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/Harbor/M_Glow.M_Glow"));
    auto* Detail = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/Harbor/M_Prop.M_Prop"));
    auto* Oak = LoadObject<UTexture2D>(nullptr, TEXT("/Game/Harbor/Maps/T_worn_planks_Base.T_worn_planks_Base"));
    auto* Patina = LoadObject<UTexture2D>(nullptr, TEXT("/Game/Harbor/Maps/T_rusty_metal_03_Base.T_rusty_metal_03_Base"));
    auto* ClothGrain = LoadObject<UTexture2D>(nullptr, TEXT("/Game/Harbor/Maps/T_concrete_wall_004_Base.T_concrete_wall_004_Base"));
    if (!ensure(Cube && Tube && Ball && Base)) return;
    // 每种表面在颜色表和材质表中占据相同的位置，多个模型可以共用一份材质。
    const FLinearColor Colors[] = {
        {.073f,.09f,.095f}, {.204f,.22f,.216f}, {.215f,.076f,.031f}, {.066f,.042f,.027f},
        {.107f,.125f,.089f}, {.57f,.34f,.09f}, {.024f,.029f,.030f}, {7.f,2.85f,.43f},
        {.119f,.037f,.015f}, {.217f,.159f,.092f}, {.058f,.068f,.046f}, {.68f,.62f,.43f}
    };
    UMaterialInstanceDynamic* Mats[FinishCount]{};
    for (int32 I=0; I<FinishCount; ++I)
    {
        const bool bMetal = I==Steel || I==Edge || I==Brass;
        UTexture2D* Texture = I==Walnut || I==Grain ? Oak :
            I==Steel || I==Edge ? Patina : I==Leather || I==Cloth || I==Webbing ? ClothGrain : nullptr;
        UMaterialInterface* Surface = Detail && Texture ? Detail : Base;
        Mats[I] = UMaterialInstanceDynamic::Create(I==Bright && Glow ? Glow : Surface, &Pawn);
        if (Detail && Texture) Mats[I]->SetTextureParameterValue(TEXT("Albedo"),Texture);
        Mats[I]->SetVectorParameterValue(TEXT("Color"), Colors[I]);
        Mats[I]->SetScalarParameterValue(TEXT("Roughness"), bMetal ? (I==Steel ? .41f : .30f) :
                                         I==Cloth || I==Webbing ? .92f : I==Leather ? .61f : .48f);
        Mats[I]->SetScalarParameterValue(TEXT("Metallic"), bMetal ? .73f : .012f);
    }
    // 空节点本身看不见。转动它时，挂在下面的模型会一起转动。
    const auto Bone = [&](USceneComponent* Parent) {
        auto* C = NewObject<USceneComponent>(&Pawn);
        C->SetupAttachment(Parent);
        C->SetMobility(EComponentMobility::Movable);
        Pawn.AddInstanceComponent(C);
        C->RegisterComponent();
        return C;
    };
    Pawn.Exchange = Bone(Pawn.Weapon);
    // 道具、手套和闪光都只给本机玩家看，不影响核心的碰撞判断。
    const auto Part = [&](UStaticMesh* Shape, EFinish Finish, FVector At, FVector Size,
                          FRotator R = FRotator::ZeroRotator, USceneComponent* Parent = nullptr)
    {
        auto* C = NewObject<UStaticMeshComponent>(&Pawn);
        C->SetupAttachment(Parent ? Parent : Pawn.Weapon.Get());
        C->SetMobility(EComponentMobility::Movable);
        C->SetCollisionEnabled(ECollisionEnabled::NoCollision);
        C->SetGenerateOverlapEvents(false);
        C->SetCanEverAffectNavigation(false);
        C->SetCastShadow(false);
        C->SetReceivesDecals(false);
        C->SetOnlyOwnerSee(true);
        C->SetFirstPersonPrimitiveType(EFirstPersonPrimitiveType::FirstPerson);
        C->SetStaticMesh(Shape ? Shape : Cube);
        C->SetMaterial(0,Mats[Finish]);
        C->SetRelativeTransform(FTransform(R,At,Size/100.));
        Pawn.AddInstanceComponent(C);
        C->RegisterComponent();
        return C;
    };
    auto* Block = Mesh(Pattern::Chamfer);
    const auto ShapeFor = [&](EShape Shape) -> UStaticMesh* {
        switch (Shape)
        {
            case EShape::Block: return Block;
            case EShape::Shell: return Mesh(Pattern::Casing);
            case EShape::Barrel: return Mesh(Pattern::Ribbed);
            case EShape::Stock: return Mesh(Pattern::Stock);
            case EShape::ForeEnd: return Mesh(Pattern::ForeEnd);
            case EShape::Tube: return Tube;
            default: return Cube;
        }
    };
    // 同一外观的组件连续存放。记住每组的起点和最后一组的终点，切换时只改显隐。
    for (const FVisual& Visual : Visuals())
    {
        PartStarts.Add(Pawn.Parts.Num());
        for (const FPart& Item : Visual.Parts)
        {
            auto* C = Part(ShapeFor(Item.Shape), Item.Finish, Item.Offset, Item.Size, Item.Rotation,
                           Item.bExchange ? Pawn.Exchange.Get() : Pawn.Weapon.Get());
            C->SetVisibility(false);
            Pawn.Parts.Add(C);
        }
    }
    PartStarts.Add(Pawn.Parts.Num());

    // Left and right gloves have distinct thumb placement. The finger root
    // opens as the supporting hand leaves the prop; cuff and watch follow the
    // forearm instead of rotating through the palm.
    // 从肩到肘、腕、手指逐级连接。袖口和手表挂在肘部，转动手腕时它们仍贴着前臂。
    for (int32 I=0; I<2; ++I)
    {
        FViewArm& A = Arms[I];
        const double Side = I ? 1. : -1.;
        A.Shoulder = Bone(Pawn.Camera);
        A.Elbow = Bone(A.Shoulder);
        A.Wrist = Bone(A.Elbow);
        A.Fingers = Bone(A.Wrist);
        const auto Wear = [&](USceneComponent* Joint, UStaticMesh* Shape, EFinish Mat, FVector At,
                              FVector Size, FRotator R = FRotator::ZeroRotator) {
            Pawn.ArmParts.Add(Part(Shape, Mat, At, Size, R, Joint));
        };
        Wear(A.Shoulder,Mesh(Pattern::Sleeve),Cloth,{15,0,0},{35,14,15});
        Wear(A.Elbow,Mesh(Pattern::Sleeve),Cloth,{11.5,0,0},{28,13.4,13.9});
        Wear(A.Elbow,Mesh(Pattern::Cuff),Webbing,{23.3,0,0},{6.9,11,11.6});
        Wear(A.Elbow,Mesh(Pattern::Cuff),Leather,{26.1,0,0},{4.8,9.6,9.3});
        Wear(A.Elbow,Mesh(Pattern::Cuff),Welt,{25.3,0,0},{.35,9.95,9.8});
        Wear(A.Elbow,Block,Webbing,{21,Side*3.7,2.2},{6.1,2.7,3.4},FRotator(5,0,Side*15));
        if (!I)
        {
            Wear(A.Elbow,Mesh(Pattern::Cuff),Leather,{20.4,0,0},{2.65,12.7,12.6});
            Wear(A.Elbow,Tube,Edge,{20.35,0,6.1},{4.52,4.52,.91});
            Wear(A.Elbow,Tube,Black,{20.35,0,6.59},{3.97,3.97,.15});
            for (int32 Index=0; Index<12; ++Index)
            {
                const double Arc = UE_DOUBLE_PI*Index/6.;
                Wear(A.Elbow,Block,Dial,{20.35+1.59*FMath::Cos(Arc),1.59*FMath::Sin(Arc),6.69},
                     {Index%3==0 ? .49 : .28,.117,.08},FRotator(0,Index*30.,0));
            }
            Wear(A.Elbow,Block,Dial,{20.94,.34,6.71},{1.47,.15,.1},FRotator(0,30,0));
            Wear(A.Elbow,Block,Dial,{20.6,-.43,6.75},{1.07,.22,.11},FRotator(0,-60,0));
            // 把旋转中心放在表盘中央，秒针就能绕着中心走，表盘本身保持不动。
            Pawn.WatchSweep = Bone(A.Elbow);
            Pawn.WatchSweep->SetRelativeLocation({20.35,0,6.82});
            Wear(Pawn.WatchSweep,Block,Brass,{.61,0,0},{1.94,.073,.07});
            Wear(Pawn.WatchSweep,Tube,Brass,{0,0,.04},{.34,.34,.1});
        }
        Wear(A.Wrist,Mesh(Pattern::Glove),Leather,{3.47,0,.7},{10.3,5.1,6.7},FRotator(11,0,0));
        Wear(A.Wrist,Mesh(Pattern::Glove),Webbing,{3.4,Side*1.52,1.29},{6.52,2.74,5.17},FRotator(12,0,0));
        Wear(A.Wrist,Mesh(Pattern::Digit),Leather,{5.48,I ? 1.04 : .28,3.64},{6.3,2.6,2.49},FRotator(26,-Side*18.,0));
        Wear(A.Wrist,Mesh(Pattern::Digit),Leather,{8.62,I ? .08 : 1.95,4.79},{3.67,2.27,2.06},FRotator(-7,-Side*30.,0));
        Wear(A.Wrist,Mesh(Pattern::Digit),Welt,{5.35,I ? 2.05 : -.77,4.29},{4.26,.24,.23},FRotator(27,-Side*18.,0));
        for (int32 Finger=0; Finger<4; ++Finger)
        {
            const double X = 2.17+Finger*1.76;
            const double Y = -Side*(2.68+.12*Finger);
            Wear(A.Fingers,Mesh(Pattern::Digit),Leather,{X,Y,-1.09}, {6.45,1.76,2.3},FRotator(-3,-Side*86.,0));
            Wear(A.Fingers,Mesh(Pattern::Digit),Leather,{X,Y*1.9,.67}, {4.56,1.77,1.94},FRotator(73,-Side*85.,0));
            Wear(A.Fingers,Mesh(Pattern::Digit),Welt,{X,Side*1.93,-.62}, {1.51,.35,.42},FRotator(11,0,0));
        }
    }
    Pawn.Flash = Part(Ball, Bright, Visuals()[0].MuzzleOffset, {7.5,3.3,3.3});
    Pawn.Flash->SetVisibility(false);
}

// 核心确认了装备编号后才查外观。手臂和手表是共用的，不参与这次切换。
void FBfFirstPersonViewModel::ShowWeapon(int32 Id)
{
    if (ShownWeapon == Id) return;
    Equip = ShownWeapon == INDEX_NONE ? 0.f : 1.f;
    Kick = FlashTime = Bloom = 0.f;
    ShownWeapon = Id;
    ShownModel = BfWeaponRegistry::VisualIndex(Id);
    if (!PartStarts.IsValidIndex(ShownModel + 1)) return;
    for (int32 I=0; I<Pawn.Parts.Num(); ++I)
        Pawn.Parts[I]->SetVisibility(PartStarts[ShownModel] <= I && I < PartStarts[ShownModel + 1]);
    if (Pawn.Flash) Pawn.Flash->SetRelativeLocation(BfWeaponRegistry::Visuals()[ShownModel].MuzzleOffset);
}

// 给自动化测试检查真实的网格组件，避免只看 HUD 编号而漏掉模型没有切换的问题。
bool FBfFirstPersonViewModel::IsWeaponModelVisible(int32 Id) const
{
    if (Id < 0 || ShownWeapon != Id || bArmsHidden || !PartStarts.IsValidIndex(ShownModel + 1)) return false;
    const auto* Entry = BfContentCatalog::FindWeapon(Id);
    const auto& Visual = BfWeaponRegistry::Visuals()[ShownModel];
    if (!Entry || Entry->VisualArchetype != Visual.Archetype || Visual.Parts.IsEmpty()) return false;
    for (int32 I=0; I<Pawn.Parts.Num(); ++I)
    {
        const bool bExpected = PartStarts[ShownModel] <= I && I < PartStarts[ShownModel + 1];
        const auto* C = Pawn.Parts[I].Get();
        if (!C || !C->IsRegistered() || !C->GetStaticMesh() || C->IsVisible() != bExpected) return false;
    }
    return PartStarts[ShownModel + 1] - PartStarts[ShownModel] == Visual.Parts.Num();
}

// 倒地和完全开镜时一起隐藏手臂和道具。只改游戏内的显隐，切换外观选中的零件仍然保留。
void FBfFirstPersonViewModel::PoseArms(float ReloadPhase, bool bVisible)
{
    if (!Arms[0].Shoulder || !Arms[1].Shoulder) return;
    if (bArmsHidden == bVisible)
    {
        bArmsHidden = !bVisible;
        Pawn.Weapon->SetHiddenInGame(bArmsHidden,true);
        for (const auto& A : Arms) A.Shoulder->SetHiddenInGame(bArmsHidden,true);
    }
    if (!bVisible) return;
    if (Pawn.WatchSweep)
        Pawn.WatchSweep->SetRelativeRotation(FRotator(0, FMath::Fmod(Pawn.GetWorld()->GetTimeSeconds()*6.f,360.f), 0));

    // 两条先后升高的平滑曲线相减，就能让动作逐渐开始、保持片刻，再逐渐复原。
    const auto Curve = [ReloadPhase](float A, float B) { return FMath::SmoothStep(A,B,ReloadPhase); };
    const float Release = Curve(.04f,.23f) - Curve(.76f,.98f);
    const float Drop = Curve(.28f,.49f) - Curve(.54f,.76f);
    const float Open = Curve(.035f,.12f) - Curve(.17f,.26f) + Curve(.73f,.80f) - Curve(.84f,.98f);
    const FVector Arc(-3.*Drop, -7.*Drop, -19.*Drop);
    Pawn.Exchange->SetRelativeLocationAndRotation(Arc,FRotator(-18.*Drop,13.*Drop,-9.*Drop));
    const FTransform Prop = Pawn.Weapon->GetRelativeTransform();
    const auto& Model = BfWeaponRegistry::Visuals()[ShownModel];
    for (int32 I=0; I<2; ++I)
    {
        const auto& A = Arms[I];
        const double Side = I ? 1. : -1.;
        const FVector Shoulder(-5,Side*18.,-21.);
        FVector LocalGoal = I ? Model.RightGrip : Model.LeftGrip;
        if (!I)
        {
            // 手掌和可动零件共用一次旋转与位移。握点离旋转中心较远时，也能跟着零件移动。
            const FVector Grip = Pawn.Exchange->GetRelativeTransform().TransformPosition(Model.ReloadTarget);
            LocalGoal = FMath::Lerp(LocalGoal, Grip, double(Release));
            LocalGoal.Y -= Open*3.6;
        }
        // 先把手的目标位置从道具坐标换到相机坐标，才能和同一坐标系下的肩膀一起推算肘的位置。
        const FVector Goal = Prop.TransformPosition(LocalGoal);
        const FVector Elbow = BfTailoring::Joint(Shoulder, Goal, FVector(0,Side*1.25,-1.),31.,28.);
        const FQuat Upper = (Elbow-Shoulder).Rotation().Quaternion();
        const FQuat Fore = (Goal-Elbow).Rotation().Quaternion();
        const FQuat Hand = Prop.GetRotation()*FRotator(I ? -9. : -6.-Drop*16., I ? -5. : 2.-Drop*12., I ? 9. : -9.-Open*23.).Quaternion();
        // 子节点会继承父节点的转动，所以设置肘和腕之前，要先扣掉上一级已经转过的角度。
        A.Shoulder->SetRelativeLocationAndRotation(Shoulder,Upper);
        A.Elbow->SetRelativeLocationAndRotation(Upper.UnrotateVector(Elbow-Shoulder),Upper.Inverse()*Fore);
        A.Wrist->SetRelativeLocationAndRotation(Fore.UnrotateVector(Goal-Elbow),Fore.Inverse()*Hand);
        if (!I) A.Fingers->SetRelativeRotation(FRotator(0,0,Open*25.));
    }
}

// 部署控制器只报告阶段变化。动画在这里清理自己的状态，避免上一个角色的镜头晃动带到下一个角色。
void FBfFirstPersonViewModel::ApplyDeployment(const FBfDeployUpdate& Update)
{
    using EChange = FBfDeployUpdate::EChange;
    if (Update.bRoundBoundary) BreathWeight = BreathPhase = 0.f;
    if (Update.bResetPlayer || Update.Change == EChange::Downed)
        Flinch = Tremor = Bloom = Kick = FlashTime = 0.f;
    if (Update.bResetPlayer || Update.Change == EChange::Respawned) bHasFeet = false;
    if (Update.Change == EChange::Downed) Aim = 0.f;
    if (Update.Change == EChange::Respawned) Movement = VerticalLag = Aim = 0.f;
    if (Update.Change == EChange::Landed) Equip = 1.f;
}

bool FBfFirstPersonViewModel::HasScope() const
{
    return BfWeaponRegistry::Visuals()[ShownModel].bScoped;
}

float FBfFirstPersonViewModel::UpdateAim(float Dt, bool bAds)
{
    Aim = FMath::FInterpTo(Aim, bAds ? 1.f : 0.f, Dt, 18.f);
    return Aim;
}

FBfFirstPersonLook FBfFirstPersonViewModel::ApplyBreathing(float Dt, bool bSteady, FBfFirstPersonLook Look)
{
    // 开镜时先稳住视角，再慢慢进入呼吸节奏。移动鼠标微调时保持当前偏移，
    // 避免小幅的垂直输入被相反方向的呼吸运动抵消。停止微调后从同一相位继续。
    if (!HasScope() || Aim < .01f)
    {
        BreathPhase = BreathWeight = 0.f;
    }
    else if (!Pawn.IsMenuOpen() && (bSteady || !Look.bAds || (Look.DX == 0.f && Look.DY == 0.f)))
    {
        const float Target = Look.bAds && !bSteady && IsScopeReady() ? 1.f : 0.f;
        BreathWeight = FMath::FInterpConstantTo(BreathWeight, Target, Dt, Target > 0.f ? 1.6f : 4.5f);
        BreathPhase = FMath::Fmod(BreathPhase + Dt * 1.78f, 4.f * PI);
    }
    Look.Yaw += .065f * BreathWeight * FMath::Sin(1.5f * BreathPhase);
    Look.Pitch = FMath::Clamp(Look.Pitch + .09f * BreathWeight * FMath::Sin(BreathPhase), -86.f, 86.f);
    return Look;
}

void FBfFirstPersonViewModel::UpdateMovement(float Dt, const FVector& Feet, const bf::shell::BfFrame& F,
                                              const FBfFirstPersonLook& Look, bool bAlive)
{
    const bool bReload = F.has_hud && F.hud.reload_ticks > 0;
    // 用连续两帧脚下位置的水平距离除以帧间隔，估计步幅。单帧跳变过大时略过，以免重生或切人引发剧烈的镜头摆动。
    const double Dist = bHasFeet ? FVector::Dist2D(Feet, PreviousFeet) : 0;
    const float Speed = Dist < 180.0 ? static_cast<float>(Dist / Dt) : 0.f;
    const float Rise = bHasFeet && Dist < 180. ? float(Feet.Z-PreviousFeet.Z) : 0.f;
    VerticalLag = FMath::FInterpTo(VerticalLag, FMath::Clamp(Rise/FMath::Max(Dt,.004f)*.004f,-2.4f,2.4f),Dt,10.f);
    PreviousFeet = Feet;
    bHasFeet = true;
    Movement = FMath::FInterpTo(Movement, bAlive ? FMath::Clamp(Speed / 560.f, 0.f, 1.f) : 0.f, Dt, 11.f);
    // Phase 是脚步摆动的周期位置，Movement 提供幅度。Sway 平滑鼠标变化带来的持械偏移，它们都只改变渲染姿态。
    const bool Running = F.has_hud && (F.hud.stance==SIM_STANCE_SPRINT || F.hud.stance==SIM_STANCE_CROUCH_SPRINT);
    const bool Low = F.has_hud && (F.hud.stance==SIM_STANCE_SLIDE || F.hud.stance==SIM_STANCE_VAULT);
    Sprint = FMath::FInterpTo(Sprint, Running && !Look.bAds && !bReload ? Movement : 0.f,Dt,10.f);
    Tuck = FMath::FInterpTo(Tuck, Low && !Look.bAds ? 1.f : 0.f,Dt,13.f);
    Phase = FMath::Fmod(Phase + FMath::Min(35.f,Speed*Dt)*(.036f-.009f*Sprint), 2.f*PI);
    const float Rate = (1.f/60.f)/FMath::Max(Dt,.004f);
    Sway = FMath::Vector2DInterpTo(Sway, FVector2D(FMath::Clamp(Look.DX*Rate, -14.f, 14.f), FMath::Clamp(Look.DY*Rate, -14.f, 14.f)), Dt, 12.f);
}

void FBfFirstPersonViewModel::UpdateEffects(float Dt, const FVector& Feet, const bf::shell::BfFrame& F,
                                             int32 Slot, bool bPlayEvents, float KickScale)
{
    // 第一人称闪光由本槽位的核心事件触发。即使一直按着鼠标，核心没有给出本次事件，画面就不会重新开始这 52 毫秒的闪光。
    Bloom = FMath::FInterpTo(Bloom, 0.f, Dt, 5.f);
    Flinch = FMath::FInterpTo(Flinch, 0.f, Dt, 14.f);
    Tremor = FMath::FInterpTo(Tremor, 0.f, Dt, 7.f);
    for (uint32 I = 0; bPlayEvents && I < F.fx_count; ++I)
    {
        const SimFxEvent& Event = F.fx[I];
        if (Event.fx_type == SIM_FX_MUZZLE_FLASH && Event.shooter_slot == Slot)
        {
            Kick = KickScale;
            Bloom = FMath::Min(1.f, Bloom + .54f * KickScale);
            FlashTime = 0.052f;
        }
        else if (Event.fx_type == SIM_FX_IMPACT_PLAYER && Event.target_slot == Slot)
            Flinch = Event.hit_zone == 1 ? 1.f : .65f;
        else if (Event.fx_type == SIM_FX_BUILDING_BREAK)
        {
            // 渲染事件的坐标已经是厘米，距离超过 30 米就感觉不到震动。多块墙同时倒塌只取最强的一次。
            const FVector Origin(Event.pos[0], Event.pos[1], Event.pos[2]);
            Tremor = FMath::Max(Tremor, 1.f - float(FVector::Dist(Feet, Origin)) / 3000.f);
        }
    }
    if (Pawn.Flash) Pawn.Flash->SetVisibility(FlashTime > 0);
}

void FBfFirstPersonViewModel::UpdateVisuals(float Dt, int32 Slot, bool bFreshFrame, const FBfFirstPersonLook& Look,
                                             APlayerController& PC, const ABfRenderDirectorActor& Director)
{
    const auto& F = Director.GetFrame();
    const auto& Model = BfWeaponRegistry::Visuals()[ShownModel];
    const bool bAlive = F.health[Slot] != 0;
    const FVector Feet(F.camera_position[0], F.camera_position[1], F.camera_position[2]);
    UpdateMovement(Dt, Feet, F, Look, bAlive);
    UpdateEffects(Dt, Feet, F, Slot, bFreshFrame && bAlive, Model.KickScale);

    // 核心输出在此作为脚底坐标使用。相机再叠加站姿或低姿的眼高，视觉上的后坐和视野缩放都只作用于这一层。
    const float EyeTarget = F.stance[Slot] ? 102.f : 162.f;
    Eye = FMath::FInterpTo(Eye, EyeTarget, Dt, 20.f);
    Pawn.SetActorLocationAndRotation(Feet, FRotator(0,Look.Yaw,0));
    const float Hip = 1.f-Aim;
    const float Step = FMath::Sin(Phase)*Movement;
    const float Bob = FMath::Cos(2.f*Phase)*Movement;
    Pawn.Camera->SetRelativeLocation(FVector(0,Step*.41f*Hip,Eye+Bob*.42f*Hip));
    // Yaw 已经加在父节点（Pawn）的世界旋转上。相机这里只加相对俯仰，再让控制器记录完整方向，避免子相机把水平转角重复加一遍。
    const float RecoilDeg = F.has_hud ? F.hud.recoil_q16 * (360.f / 65536.f) : Kick * .9f;
    // 受击和坍塌让画面侧倾、手臂下沉。把俯仰轴留给真实输入、呼吸和核心后坐，
    // 即使从高处受到攻击，准星也能跟随鼠标向下移动。
    const float Shake = Tremor * FMath::Sin(Pawn.GetWorld()->GetTimeSeconds() * 52.f);
    Pawn.Camera->SetRelativeRotation(FRotator(Look.Pitch + RecoilDeg, 0, .64f * Flinch - .32f * Shake));
    PC.SetControlRotation(FRotator(Look.Pitch + RecoilDeg,Look.Yaw,0));
    // 场景视野和第一人称零件视野分别插值，按住瞄准时两者平滑过渡。这里的参数用于呈现，不修改核心里的角色位置。
    Pawn.Camera->SetFieldOfView(Pawn.GetUserSettings().BaseFov * FMath::Lerp(1.f, Model.bScoped ? 37.f/90.f : 66.f/90.f, Aim));
    Pawn.Camera->SetFirstPersonFieldOfView(FMath::Lerp(84.f, 72.f, Aim));

    // 与 HUD 共用核心给出的总步数。旧版核心缺少查询接口时取目录值，防止新编号越界。
    float ReloadPhase = 0.f;
    if (F.has_hud && F.hud.reload_ticks > 0)
    {
        SimWeaponInfo Info{};
        int32 Ticks = 0;
        if (Director.GetWeaponInfo(ShownWeapon, Info)) Ticks = Info.reload_ticks;
        else if (const auto* Entry = BfContentCatalog::FindWeapon(ShownWeapon)) Ticks = Entry->ReloadTicks;
        if (Ticks > 0) ReloadPhase = FMath::Clamp(1.f-F.hud.reload_ticks/float(Ticks),0.f,1.f);
    }
    const float Present = FMath::SmoothStep(0.f,.20f,ReloadPhase) - FMath::SmoothStep(.76f,1.f,ReloadPhase);
    Lowering = FMath::FInterpTo(Lowering,Present,Dt,20.f);
    const float Breath = FMath::Sin(Pawn.GetWorld()->GetTimeSeconds()*1.93f)*(1.f-Movement)*Hip;
    FVector Offset = FMath::Lerp(FVector(34.8,11.6,-9.85), Model.AdsOffset, double(Aim));
    Offset.X -= Kick*2.7f + Sprint*3.f + Tuck*4.f + Equip*3.f;
    Offset.Y += Hip*(Step*(.83f+Sprint*.63f) - Sway.X*.054) - Lowering*3.4f - Sprint*2.f;
    Offset.Z += Hip*(Bob*(.56f+Sprint*.51f) - Sway.Y*.041 - VerticalLag*.72f) + Breath*.14f
                + Lowering*1.2f - Tuck*5.f - Equip*14.f - Sprint*1.9f;
    const FRotator GunRot(Kick*1.75f+Lowering*8.f-Tuck*8.f+Hip*(.7f-Sway.Y*.065f)-Equip*14.f,
                          Hip*(-7.7f - Sway.X*.075f) - Sprint*19.f - Lowering*6.f,
                          Hip*(Step*1.35f+2.f) - Lowering*32.f - Sprint*15.f - Tuck*17.f + Equip*20.f);
    Offset.Z -= .86f*Flinch + .42f*Shake;
    Pawn.Weapon->SetRelativeLocationAndRotation(Offset, GunRot);
    // 镜内由二维标线接管。松镜时沿用逐帧插值的瞄准位置，让模型从当前姿态平滑退回。
    PoseArms(ReloadPhase, bAlive && Pawn.GetDeployPhase() == EBfDeployPhase::Alive && !(Model.bScoped && IsScopeReady()));
    Equip = FMath::Max(0.f,Equip-Dt*4.6f);
    Kick = FMath::Max(0.f, Kick - Dt * 8.f * Model.KickScale);
    FlashTime -= Dt;
}
