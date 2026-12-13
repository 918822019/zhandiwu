#include "BfSoldierFigurePool.h"
#include "BfBattlefield.h"
#include "BfContentCatalog.h"
#include "BfShellCoreBridge.h"
#include "BfSoldierAnimInstance.h"
#include "BfTailoring.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "UObject/UObjectGlobals.h"

namespace
{
FLinearColor TeamColor(int32 Team)
{
    return FLinearColor::FromSRGBColor(BfContentCatalog::GetFaction(Team).Uniform);
}
}

FBfSoldierFigurePool::FBfSoldierFigurePool(AActor& InOwner, TArray<TObjectPtr<UMaterialInstanceDynamic>>& InPaint,
                                           TObjectPtr<UMaterialInterface>& InFadeSurface)
    : Owner(InOwner), FigurePaint(InPaint), FadeSurface(InFadeSurface)
{
}

// 蓝图还可以为某个槽位绑定自己的骨骼动画。弱引用允许它随原网格一起销毁。
void FBfSoldierFigurePool::BindSoldierAnimation(int32 Slot, UBfSoldierAnimInstance* Instance)
{
    if (Slot >= 0 && Slot < SIM_MAX_PLAYERS) AnimInstances[Slot] = Instance;
}

void FBfSoldierFigurePool::ResetPresentation()
{
    for (FFigure& Figure : Figures) {
        if (Figure.bVisible) Figure.Pivot->SetVisibility(false, true);
        Figure.bVisible = false;
        Figure.Health = 0;
        Figure.Phase = Figure.FlashUntil = Figure.FallSeconds = 0.f;
    }
}

// 每个玩家编号对应一套模型。首次需要显示时才创建，后续直接移动这套模型。
void FBfSoldierFigurePool::MakeFigure(int32 Slot, const FAssets& Assets)
{
    using namespace BfBattlefield;
    using Pattern = BfTailoring::EPattern;
    using BfTailoring::Mesh;
    UStaticMesh* const CylinderMesh = Assets.CylinderMesh;
    UStaticMesh* const SphereMesh = Assets.SphereMesh;
    FFigure& F = Figures[Slot];
    // 关节只负责定位和转动，尺寸单独设在可见的模型上。这样加长裤腿也不会拉长靴子。
    const auto Bone = [&](USceneComponent* Parent, FVector At) {
        auto* Node = Component<USceneComponent>(Owner, Parent);
        Node->SetRelativeLocation(At);
        Node->RegisterComponent();
        return Node;
    };
    // 士兵和地图分别挂在导演根节点下面。切换地图时，清理地图不会删掉这里的组件。
    F.Pivot = Bone(Owner.GetRootComponent(), FVector::ZeroVector);
    F.Chest = Bone(F.Pivot, {0,0,85});
    const FVector ShoulderAxis(0,0,39);
    F.Shoulders = Bone(F.Chest, ShoulderAxis);
    F.Neck = Bone(F.Chest, {2,0,52});
    const auto MakePaint = [&](const FLinearColor& Color) {
        auto* Paint = UMaterialInstanceDynamic::Create(Assets.SurfaceMaterial, &Owner);
        if (Paint) Paint->SetVectorParameterValue(TEXT("Color"), Color);
        return Paint;
    };
    // 大部分材质都能跨人物复用。只有受击变色的布料、倒地淡出的半透明材质需要各自调节。
    if (FigurePaint.IsEmpty())
    {
        FigurePaint = {
            MakePaint({.070f,.099f,.116f}), MakePaint({.139f,.096f,.070f}),
            MakePaint({.126f,.105f,.068f}), MakePaint({.35f,.195f,.118f}), MakePaint({.19f,.096f,.056f}),
            MakePaint({.029f,.032f,.029f}), MakePaint(TeamColor(0)), MakePaint(TeamColor(1)),
            MakePaint({.078f,.087f,.079f}), MakePaint({.046f,.111f,.112f})
        };
        FigurePaint[8]->SetScalarParameterValue(TEXT("Metallic"),.52f);
        FigurePaint[8]->SetScalarParameterValue(TEXT("Roughness"),.43f);
        FigurePaint[9]->SetScalarParameterValue(TEXT("Metallic"),.58f);
        FigurePaint[9]->SetScalarParameterValue(TEXT("Roughness"),.19f);
        FadeSurface = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/Harbor/M_Smoke.M_Smoke"));
    }
    const FLinearColor Uniform = TeamColor(Slot&1)*.25f + FLinearColor(.043f,.045f,.039f);
    F.Fabric = MakePaint(Uniform);
    FigurePaint.Add(F.Fabric);
    if (FadeSurface)
    {
        F.Fade = UMaterialInstanceDynamic::Create(FadeSurface, &Owner);
        F.Fade->SetVectorParameterValue(TEXT("Color"), Uniform);
        FigurePaint.Add(F.Fade);
    }
    auto* Cloth = FigurePaint[Slot&1].Get();
    auto* Webbing = FigurePaint[2].Get();
    auto* Skin = FigurePaint[Slot%3 ? 3 : 4].Get();
    auto* Dark = FigurePaint[5].Get();
    auto* Band = FigurePaint[6+(Slot&1)].Get();
    auto* Steel = FigurePaint[8].Get();
    auto* Lens = FigurePaint[9].Get();
    F.Parts.Reserve(76);
    // 把形状和材质挂到指定关节上。细小的装饰不投影，离镜头太远时也会停止绘制。
    const auto Part = [&](USceneComponent* Parent, UStaticMesh* Shape, UMaterialInterface* Mat,
                          FVector At, FVector Size, FRotator R = FRotator::ZeroRotator, bool bDetail = false) {
        auto* C = Component<UStaticMeshComponent>(Owner, Parent);
        C->SetStaticMesh(Shape ? Shape : Assets.CubeMesh);
        C->SetMaterial(0, Mat);
        F.Parts.Emplace(C, Mat);
        NoPhysics(*C);
        C->SetRelativeTransform(Box(At, Size, R));
        if (bDetail) { C->SetCastShadow(false); C->SetCullDistance(3000.f); }
        C->RegisterComponent();
    };
    auto* Trim = Mesh(Pattern::Chamfer);
    Part(F.Chest, Mesh(Pattern::Jacket), F.Fabric, {0,0,21}, {32,46,62});
    Part(F.Chest, Trim, Webbing, {-16,0,24}, {15,33,35}, FRotator(-5,0,0));
    Part(F.Chest, Mesh(Pattern::Ribbed), Cloth, {-16,0,43}, {37,12,13}, FRotator(0,90,0));
    Part(F.Chest, Trim, Dark, {0,0,6}, {30,43,6});
    Part(F.Chest, Trim, Steel, {15,0,6}, {2,8,5}, {}, true);
    Part(F.Chest, CylinderMesh, Cloth, {2,0,50}, {24,24,11});
    Part(F.Neck, Mesh(Pattern::Head), Skin, {3,0,12}, {23,19,26});
    Part(F.Neck, Mesh(Pattern::Helmet), Cloth, {2.3,0,22}, {31,28,14});
    Part(F.Neck, CylinderMesh, Band, {2,0,19}, {27,25,3});
    Part(F.Neck, Trim, Dark, {13.2,0,13}, {3.2,17,4.7}, FRotator(5,0,0), true);
    Part(F.Neck, SphereMesh, Skin, {14.3,0,10}, {3.2,3.7,5.4}, {}, true);
    Part(F.Neck, Mesh(Pattern::Cuff), Cloth, {4.4,0,4}, {11,20,23}, FRotator(80,0,0), true);
    Part(F.Neck, Mesh(Pattern::Cuff), Webbing, {3,0,1}, {5,22,24}, FRotator(81,0,8), true);
    Part(F.Neck, Trim, Steel, {15,0,20}, {1.2,4,3}, FRotator(-15,0,0), true);
    for (int32 I=0; I<2; ++I)
    {
        const double Side = I ? 1. : -1.;
        Part(F.Neck, Trim, Steel, {14.2,Side*4.55,13}, {2.1,7.6,5.6}, FRotator(0,Side*13,0), true);
        Part(F.Neck, Trim, Lens, {15.2,Side*4.65,13}, {1.2,6.5,4.5}, FRotator(0,Side*13,0), true);
        Part(F.Neck, CylinderMesh, Steel, {7,Side*11.3,19}, {1.9,1.9,1.25}, FRotator(0,0,90), true);
        Part(F.Neck, Trim, Dark, {5,Side*9.5,9}, {2.1,2,16}, FRotator(23,0,0), true);
        Part(F.Chest, Trim, Webbing, {12,Side*11,29}, {4,5,38}, FRotator(4,0,Side*8), true);
        Part(F.Chest, Trim, Webbing, {15,Side*10,11}, {9,15,13});
        Part(F.Chest, Trim, Cloth, {19,Side*10,14}, {3,15,5}, {}, true);
        Part(F.Chest, Trim, Band, {0,Side*21,40}, {13,7,7}, {}, true);

        // 手掌、握点和背包跟着胸部移动，腿部迈步则按核心给出的位置计算。
        const FVector Shoulder(0,Side*21,39), Elbow(I ? 5 : 14, Side*25, 14);
        const FVector Wrist(I ? 19 : 38, I ? 10 : 2, I ? 32 : 29);
        // 用两个关节的中点定位衣袖，再让衣袖沿着两点连线延伸，稍微盖住两端的接缝。
        const auto Limb = [&](FVector A, FVector B, double Width, UMaterialInterface* Fabric) {
            const FVector D = B-A;
            Part(F.Shoulders, Mesh(Pattern::Sleeve), Fabric, (A+B)*.5-ShoulderAxis, {D.Size()+6., Width, Width}, D.Rotation());
        };
        Limb(Shoulder, Elbow, 17., F.Fabric);
        Limb(Elbow, Wrist, 14., Cloth);
        Part(F.Shoulders, Mesh(Pattern::Glove), Dark, Wrist-ShoulderAxis, {13,10,10}, (Wrist-Elbow).Rotation());
        Part(F.Shoulders, Mesh(Pattern::Cuff), Band, Shoulder*.62+Elbow*.38-ShoulderAxis, {6,17,17}, (Elbow-Shoulder).Rotation());

        // 膝盖跟着大腿，靴子跟着膝盖。整条腿从髋部开始转动，各个关节还可以单独弯曲。
        F.Legs[I] = Bone(F.Pivot, {0,Side*10,85});
        F.Knees[I] = Bone(F.Legs[I], {0,0,-41});
        F.Boots[I] = Bone(F.Knees[I], {0,0,-40});
        Part(F.Legs[I], Mesh(Pattern::Thigh), Cloth, {0,0,-18}, {23,21,51});
        Part(F.Legs[I], Trim, Webbing, {1,Side*9,-19}, {14,6,15}, {}, true);
        Part(F.Knees[I], Mesh(Pattern::Shin), Cloth, {0,0,-19}, {18,16,44});
        Part(F.Knees[I], CylinderMesh, Webbing, {0,0,-25}, {16,15,18});
        Part(F.Boots[I], Mesh(Pattern::Boot), Dark, {5,0,2}, {29,14.5,20});
    }
    // 快照没有远端装备编号，用稳定的槽号分配五种剪影。每人只建一种，避免隐藏四套多余零件。
    auto* Prop = Bone(F.Shoulders, {29,7,-3});
    Prop->SetRelativeRotation(FRotator(0,-9,0));
    const int32 Style = Slot % 5;
    if (Style == 3)
    {
        // 宽管轮廓在远景中也能和细长轮廓区分。
        Part(Prop, CylinderMesh, Webbing, {6,0,2}, {13,13,85}, FRotator(90,0,0));
        for (double X : {-34.,44.})
            Part(Prop, CylinderMesh, Dark, {X,0,2}, {16,16,8}, FRotator(90,0,0));
        Part(Prop, Trim, Steel, {7,0,11}, {10,4,6});
    }
    else
    {
        const bool bShort = Style == 2;
        const double Length = bShort ? 14. : Style == 1 ? 50. : 32.;
        Part(Prop, Mesh(Pattern::Stock), Webbing, {-16,0,-1}, {24,7,10}, FRotator(6,0,0));
        Part(Prop, Mesh(Pattern::Casing), Dark, {4,0,0}, {30,7,8});
        Part(Prop, Mesh(Pattern::Ribbed), Steel, {18.+Length*.5,0,0},
             {Length,bShort ? 5. : 3.5,bShort ? 5. : 3.5});
        if (Style == 1)
        {
            Part(Prop, Trim, Dark, {1,0,5}, {10,4,4});
            Part(Prop, CylinderMesh, Dark, {2,0,9}, {6,6,23}, FRotator(90,0,0));
            Part(Prop, CylinderMesh, Lens, {13,0,9}, {8,8,4}, FRotator(90,0,0));
        }
        else if (Style == 4)
        {
            Part(Prop, Trim, Webbing, {8,-4,-10}, {16,16,15});
            for (int32 J=0; J<4; ++J)
                Part(Prop, Trim, Skin, {8,-5.-J*2.,2.-.48*J*J}, {8,1.7,1.7}, {}, true);
        }
        else Part(Prop, Trim, Dark, {6,0,-8}, {bShort ? 4. : 7.,4,14}, FRotator(bShort ? 8. : -14.,0,0));
    }
    F.Phase = Slot*1.47f;
}

// 先按玩家编号记下短时特效，再逐个更新人物的可见性、衣服颜色和全身姿势。
void FBfSoldierFigurePool::UpdateFigures(const bf::shell::BfFrame& Frame, int32 LocalSlot, const FAssets& Assets)
{
    const UWorld* World = Owner.GetWorld();
    const float Now = static_cast<float>(World->GetTimeSeconds());
    const float Dt = FMath::Clamp(World->GetDeltaSeconds(), .001f, .1f);
    for (uint32 I=0; I<Frame.fx_count; ++I)
    {
        const auto& E = Frame.fx[I];
        if (E.target_slot<SIM_MAX_PLAYERS && (E.fx_type==SIM_FX_IMPACT_PLAYER || E.fx_type==SIM_FX_PLAYER_KILL))
            Figures[E.target_slot].FlashUntil = Now+.16f;
        if (E.shooter_slot<SIM_MAX_PLAYERS && E.fx_type==SIM_FX_MUZZLE_FLASH)
            Figures[E.shooter_slot].Recoil = 1.f;
    }
    const int32 Controlled = Frame.has_hud ? Frame.hud.local_slot_id : LocalSlot;
    for (int32 Slot=0; Slot<SIM_MAX_PLAYERS; ++Slot)
    {
        auto& F = Figures[Slot];
        const auto& S = Frame.soldiers[Slot];
        // 先更新动画蓝图。即使本机角色的外观要隐藏，动画蓝图也应收到它的姿态。
        if (auto* Anim = AnimInstances[Slot].Get())
            Anim->SetCorePose(Frame.stance[Slot], Frame.anim_id[Slot], Frame.health[Slot], S.scale[0] != 0);
        // 阵亡时核心可能已经移除了槽位。沿用最后一次姿势，避免跳到地图原点。
        // 接管队友和复活都要立即取消倒地动画，防止旧身体遮住镜头。
        if (Slot==Controlled || !Frame.health[Slot] || !S.scale[0])
        {
            if (!F.bVisible) continue;
            if (Slot!=Controlled && !Frame.health[Slot] && F.Health)
            {
                F.FallSeconds += World->GetDeltaSeconds();
                if (F.FallSeconds < .8f)
                {
                    const float Fall = FMath::SmoothStep(0.f,.54f,F.FallSeconds);
                    const float Roll = FMath::SmoothStep(.19f,.66f,F.FallSeconds);
                    const float Bounce = FMath::Sin(PI*FMath::SmoothStep(.49f,.71f,F.FallSeconds));
                    const FQuat Tilt = FRotator(88.*Fall-4.*Bounce,0,(Slot&2 ? -27. : 27.)*Roll).Quaternion();
                    F.Pivot->SetWorldLocationAndRotation(F.LastPos+FVector(0,0,17.*Fall+4.*Bounce),F.Standing*Tilt);
                    // 落地后逐渐透明。只在进出淡出阶段换一次材质，中间每帧只改一个参数。
                    if (F.Fade && F.FallSeconds > .57f)
                    {
                        const float Alpha = 1.f-FMath::SmoothStep(.57f,.8f,F.FallSeconds);
                        F.Fade->SetScalarParameterValue(TEXT("Opacity"),Alpha);
                        if (!F.bFading)
                        {
                            for (const auto& Part : F.Parts) Part.Key->SetMaterial(0,F.Fade);
                            F.bFading = true;
                        }
                    }
                    continue;
                }
            }
            F.Pivot->SetVisibility(false,true);
            F.bVisible = false;
            F.Health = 0;
            continue;
        }
        if (F.bFading)
        {
            for (const auto& Part : F.Parts) Part.Key->SetMaterial(0,Part.Value);
            F.bFading = false;
        }
        if (F.FallSeconds > 0.f) F.bVisible = false;
        F.FallSeconds = 0.f;
        if (!F.Pivot) MakeFigure(Slot, Assets);
        const FVector Pos(S.position[0], S.position[1], S.position[2]);
        // 核心把腾空、滑行和翻越分别编为 4、5、6。腾空和翻越时双脚都离地。
        const bool bSlide = Frame.anim_id[Slot]==5;
        const bool bAir = Frame.anim_id[Slot]==4 || Frame.anim_id[Slot]==6;
        const float Squat = Frame.stance[Slot] || bSlide ? 1.f : 0.f;
        // 重新出现或位置突然跳变时，从当前位置重新计算步幅，避免把整段跳变当成一步。
        if (!F.bVisible || FVector::DistSquared(F.LastPos,Pos)>200.*200.)
        {
            F.Pivot->SetVisibility(true,true);
            F.LastPos = Pos;
            F.Stride = F.Recoil = 0.f;
            F.Crouch = Squat;
        }
        else if (F.Health>Frame.health[Slot]) F.FlashUntil = Now+.16f;
        F.bVisible = true;
        F.Health = Frame.health[Slot];
        const bool bFlash = F.FlashUntil>Now;
        if (bFlash!=F.bFlashing)
        {
            F.Fabric->SetVectorParameterValue(TEXT("Color"),
                bFlash ? FLinearColor(1.6f,.44f,.13f) : TeamColor(Slot&1) * .25f + FLinearColor(.043f,.045f,.039f));
            F.bFlashing = bFlash;
        }
        // 四元数同时给出左右朝向和上下俯仰。脚跟只跟随水平转角，胸部承担部分俯仰。
        const FRotator Look = FQuat(S.rotation[0],S.rotation[1],S.rotation[2],S.rotation[3]).Rotator();
        const FRotator Heading(0,Look.Yaw,0);
        F.Standing = Heading.Quaternion();
        F.Pivot->SetWorldLocationAndRotation(Pos,Heading);
        // 把这一帧的位移换到人物自身的坐标系里，就能分清他是在向前走还是向侧面挪。
        const FVector Delta = Heading.UnrotateVector(Pos-F.LastPos);
        F.LastPos = Pos;
        const float Distance = float(Delta.Size2D());
        if (Distance>.05f) F.Travel = Delta.GetSafeNormal2D();
        F.Crouch = FMath::FInterpTo(F.Crouch,Squat,Dt,14.f);
        F.Stride = FMath::FInterpTo(F.Stride, bAir || bSlide ? 0.f : FMath::Clamp(Distance/(Dt*395.f),0.f,1.f), Dt, 12.f);
        // 按走过的距离推进迈步动作，左右脚交替抬起。站在原地时，脚步的进度也会停住。
        F.Phase = FMath::Fmod(F.Phase + FMath::Min(Distance,42.f)*(.038f+.016f*F.Crouch),2.f*PI);
        const float Step = FMath::Sin(F.Phase)*F.Stride;
        const float Bounce = FMath::Cos(2*F.Phase)*F.Stride;
        const double HipZ = 85. - F.Crouch*37. - 3.*F.Stride - 1.8*Bounce;
        const double Lean = bSlide ? 19. : -4.-F.Crouch*23.-F.Stride*7.;
        const float Flinch = FMath::Clamp((F.FlashUntil-Now)/.16f,0.f,1.f);
        const FVector Pelvis(-F.Crouch*8., Step*2., HipZ);
        const double Sight = FMath::Clamp(Look.Pitch,-76.,76.);
        const double ChestPitch = Lean + Sight*.36;
        F.Chest->SetRelativeLocationAndRotation(Pelvis,
            FRotator(ChestPitch+Flinch*11.+F.Recoil*3.,-5.*Step,Step*2.+Flinch*4.));
        // 抵消胸部已转过的角度，蹲下或前倾时道具也能保持原来的瞄准方向。
        F.Shoulders->SetRelativeRotation(FRotator(Sight-ChestPitch,0,0));
        F.Neck->SetRelativeRotation(FRotator(Sight*.78-ChestPitch,Step*3.,-Step*2.));
        F.Recoil = FMath::Max(0.f,F.Recoil-7.f*Dt);
        for (int32 I=0; I<2; ++I)
        {
            const double Side = I ? 1. : -1.;
            const FVector Hip = Pelvis + FVector(0,Side*10.,0);
            const double Reach = Step * Side * (25.-9.*F.Crouch);
            const double Lift = FMath::Max(0., Side*FMath::Cos(F.Phase))*F.Stride;
            FVector Ankle(Side*5.,Side*12.,8.+15.*Lift);
            Ankle += F.Travel*Reach;
            if (bSlide) Ankle.X += I ? 46. : 24.;
            if (bAir) Ankle += I ? FVector(9,0,16) : FVector(-17,0,9);
            // 先定髋部和脚踝的目标位置，再用两段腿长和膝盖弯曲的方向反推膝盖位置。
            const FVector Knee = BfTailoring::Joint(Hip,Ankle,FVector(1,Side*.18,0),41.,40.);
            const FQuat Upper = FQuat::FindBetweenNormals(-FVector::UpVector,(Knee-Hip).GetSafeNormal());
            const FQuat Lower = FQuat::FindBetweenNormals(-FVector::UpVector,(Ankle-Knee).GetSafeNormal());
            F.Legs[I]->SetRelativeLocationAndRotation(Hip, Upper);
            F.Knees[I]->SetRelativeRotation(Upper.Inverse()*Lower);
            F.Boots[I]->SetRelativeRotation(Lower.Inverse()*FRotator(bSlide ? 22. : -Lift*16., Side*6., 0).Quaternion());
        }
    }
}
