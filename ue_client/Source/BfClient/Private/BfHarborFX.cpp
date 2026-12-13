// 港区特效组件读取每帧的场景数据，更新烟火、碎屑和环境声。
// 阅读时先看文件末尾的组件入口，再看场景如何根据同一事件生成画面和声音。
#include "BfHarborFX.h"

#include "BfShellCoreBridge.h"
#include "BfUserSettings.h"
#include "BfWeaponRegistry.h"
#include "BfHarborAudio.h"
#include "BfSpatialAudio.h"
#include "BfRenderDirectorActor.h"
#include "Components/AudioComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/PointLightComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Math/RandomStream.h"
#include <atomic>
#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Templates/UniquePtr.h"
#endif

namespace
{
// 同类粒子共用一个网格组件。绘制时只需为每个实例提供位置、朝向和缩放。
struct FHarborBatch
{
    UInstancedStaticMeshComponent* Mesh = nullptr;
    TArray<FTransform> Instances;
    int32 Used = 0, Previous = 0;

    // 一次建好整组实例，先把它们缩到看不见，等需要显示时再写入尺寸。
    void Init(AActor& Owner, UStaticMesh* Shape, UMaterialInterface* Base, FLinearColor Tint, float Alpha, int32 Capacity)
    {
        if (!Shape || !Base) return;
        auto* Material = UMaterialInstanceDynamic::Create(Base, &Owner);
        Material->SetVectorParameterValue(TEXT("Color"), Tint);
        Material->SetScalarParameterValue(TEXT("Opacity"), Alpha);
        Material->SetScalarParameterValue(TEXT("Roughness"), .87f);
        Mesh = NewObject<UInstancedStaticMeshComponent>(&Owner);
        Owner.AddInstanceComponent(Mesh);
        Mesh->SetMobility(EComponentMobility::Movable);
        Mesh->SetupAttachment(Owner.GetRootComponent());
        Mesh->SetStaticMesh(Shape);
        Mesh->SetMaterial(0, Material);
        Mesh->SetCastShadow(false);
        Mesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
        Mesh->SetGenerateOverlapEvents(false);
        Mesh->SetCanEverAffectNavigation(false);
        Mesh->RegisterComponent();
        Instances.Init(FTransform(FQuat::Identity,FVector::ZeroVector,FVector::ZeroVector), Capacity);
        Mesh->AddInstances(Instances, false, true, false);
    }

    // 按顺序填入本帧要画的实例，预留的位置用完就跳过多出的粒子。
    void Put(FVector Center, FVector Size, FRotator Rotation = FRotator::ZeroRotator)
    {
        if (Used < Instances.Num())
            Instances[Used++] = FTransform(Rotation, Center, Size*.01);
    }

    // 本帧用得更少时，先把上帧多出来的实例缩到零，再把变化一起提交给引擎。
    void Flush()
    {
        if (!Mesh || (!Previous && !Used)) return;
        for (int32 I=Used; I<Previous; ++I) Instances[I].SetScale3D(FVector::ZeroVector);
        const int32 Count = FMath::Max(Previous, Used);
        Mesh->BatchUpdateInstancesTransforms(0, TArrayView<const FTransform>(Instances.GetData(),Count), true, true, true);
        Previous=Used;
        Used=0;
    }
};

// 每处固定火源都有自己的位置、大小和照亮周围的灯。
struct FHarborFire
{
    FVector Base;
    float Scale;
    UPointLightComponent* Light = nullptr;
};
// 临时粒子还要记住已存在的时间和寿命，才能逐渐消失并腾出位置。
struct FHarborMote
{
    enum EKind : uint8 { Ash, Brick, Mortar, Dust, Shock, Soot, Mist } Kind = Ash;
    FVector Position, Velocity, Dimensions;
    FRotator Angle, Spin;
    float Age = 0, Life = 1;
    uint8 Bounces = 0;
};

// 先创建一盏熄灭的暖色点光源，稍后再按火焰起伏或闪光剩余时间调整亮度。
UPointLightComponent* MakeFireLight(AActor& Owner, FVector Position, float Radius)
{
    auto* Lamp=NewObject<UPointLightComponent>(&Owner);
    Owner.AddInstanceComponent(Lamp);
    Lamp->SetupAttachment(Owner.GetRootComponent());
    Lamp->SetMobility(EComponentMobility::Movable);
    Lamp->SetRelativeLocation(Position);
    Lamp->SetCastShadows(false);
    Lamp->SetLightColor(FLinearColor(1.f,.27f,.055f));
    Lamp->SetAttenuationRadius(Radius);
    Lamp->SetIntensity(0.f);
    Lamp->RegisterComponent();
    return Lamp;
}

// 保存上次看到的本机状态。一个动作常常跨越许多画面，只在状态改变时播放一次提示。
struct FHarborLocalAudio
{
    int32 PreviousSlot = INDEX_NONE, PreviousWeapon = INDEX_NONE;
    uint8 PreviousAmmo = 0, PreviousStance = SIM_STANCE_STAND;
    bool bReloading = false, bFiring = false, bLeft = false;
    float NextHeartbeat = 0.f, StableTime = 0.f;
    double Stride = 0., Drop = 0.;
    FVector PreviousFeet = FVector::ZeroVector;
    uint32 OwnedFlags = 0;
    bool bSawFlags = false, bEnded = false;

    static void ConfirmKill(FBfHarborMix& Mix, const SimFxEvent& Event, int32 Local)
    {
        // 联机与本地都按槽号奇偶区分阵营。误伤、自伤和无效目标不播放确认音。
        if (Local < 0 || Local >= SIM_MAX_PLAYERS || Event.shooter_slot != Local ||
            Event.target_slot >= SIM_MAX_PLAYERS || Event.target_slot % 2 == Local % 2) return;
        Mix.Trigger(EHarborCue::KillConfirm,.65f,0.f,1.f,0.f);
        if (Event.hit_zone == 1) Mix.Trigger(EHarborCue::HeadshotKill,.56f,0.f,1.f,0.f);
    }

    void Observe(FBfHarborMix& Mix, const bf::shell::BfFrame& F, int32 Local, FVector Feet,
                 bool bFireHeld, float Now, float Dt, FRandomStream& Random)
    {
        const auto Cue = [&Mix](EHarborCue Sound, float Gain) { Mix.Trigger(Sound, Gain, 0.f, 1.f, 0.f); };
        const bool bValidSlot = Local >= 0 && Local < SIM_MAX_PLAYERS;
        if (F.has_hud && bValidSlot)
        {
            // 这里只关心己方刚拿到的旗点。中途加入时先记住现状，避免把已有据点当成刚占领。
            uint32 Owned = 0;
            for (int32 I = 0; I < F.hud.flag_count && I < SIM_MAX_FLAGS; ++I)
                if (F.hud.flags[I].owner == Local % 2) Owned |= 1u << I;
            if (F.hud.match_over && !bEnded)
                Cue(F.hud.winner_team == Local % 2 ? EHarborCue::VictoryStinger : EHarborCue::DefeatStinger, .58f);
            else if (!F.hud.match_over && bSawFlags && (Owned & ~OwnedFlags))
                Cue(EHarborCue::FlagCapture, .48f);
            OwnedFlags = Owned;
            bSawFlags = F.hud.flag_count > 0;
            bEnded = F.hud.match_over != 0;
        }
        if (!bValidSlot || !F.health[Local] || bEnded)
        {
            PreviousSlot = INDEX_NONE;
            return;
        }

        const bool bSamePlayer = PreviousSlot == Local;
        if (!bSamePlayer || F.health[Local] > 30) NextHeartbeat = 0.f;
        if (F.health[Local] <= 30 && Now >= NextHeartbeat)
        {
            Cue(EHarborCue::Heartbeat, .18f);
            NextHeartbeat = Now + .64f + F.health[Local] * .009f;
        }

        // 空仓响声看按下前的弹量，打出最后一发时不会同时响空仓声。
        // 只有同一件装备的弹量确实回升才算换弹完成，切换、阵亡和换人均不算。
        if (F.has_hud && bSamePlayer && PreviousWeapon != INDEX_NONE)
        {
            if (PreviousWeapon != F.hud.weapon)
                Cue(EHarborCue::Equip, .44f);
            else
            {
                if (bFireHeld && !bFiring && !bReloading && !PreviousAmmo)
                    Cue(EHarborCue::DryFire, .47f);
                if (!bReloading && F.hud.reload_ticks) Cue(EHarborCue::ReloadClick, .49f);
                if (bReloading && !F.hud.reload_ticks && F.hud.ammo > PreviousAmmo)
                    Cue(EHarborCue::ReloadLatch, .55f);
            }
        }
        PreviousWeapon = F.has_hud ? int32(F.hud.weapon) : INDEX_NONE;
        PreviousAmmo = F.hud.ammo;
        bReloading = F.hud.reload_ticks != 0;
        bFiring = bFireHeld;

        const uint8 Stance = F.has_hud ? F.hud.stance : F.stance[Local];
        const double Distance = FVector::Dist2D(PreviousFeet, Feet);
        const double Rise = Feet.Z - PreviousFeet.Z;
        if (Stance == SIM_STANCE_SLIDE || Stance == SIM_STANCE_VAULT)
        {
            if (!bSamePlayer || PreviousStance != Stance)
                Cue(Stance == SIM_STANCE_SLIDE ? EHarborCue::Slide : EHarborCue::Vault, .46f);
            Stride = Drop = 0.;
        }
        else if (!bSamePlayer || Distance > 120. || FMath::Abs(Rise) > 120.)
        {
            // 切人或坐标瞬移时重新开始计步。
            Stride = Drop = 0.;
        }
        else if (FMath::Abs(Rise) > .5)
        {
            // 渲染帧里没有接地标记，用脚下高度估计下落距离。向上运动时重新累计。
            Drop = Rise < 0. ? Drop - Rise : 0.;
            StableTime = 0.f;
            Stride = 0.;
        }
        else
        {
            // 高帧率下相邻画面可能共用同一个模拟步，等高度连续稳定两步再判断落地。
            StableTime += Dt;
            if (StableTime >= 2.f / 60.f)
            {
                if (Drop > 28.) Cue(EHarborCue::JumpLand, .56f);
                Drop = 0.;
                const bool bLow = Stance == SIM_STANCE_CROUCH || Stance == SIM_STANCE_CROUCH_SPRINT;
                Stride += Distance;
                if (Stride > (bLow ? 101. : 151.))
                {
                    Stride = 0.;
                    bLeft = !bLeft;
                    Mix.Trigger(bLeft ? EHarborCue::LeftStep : EHarborCue::RightStep,
                        bLow ? .14f : Stance == SIM_STANCE_SPRINT ? .33f : .24f,
                        bLeft ? -.24f : .24f, Random.FRandRange(.89f,1.12f), 0.f);
                }
            }
        }
        PreviousSlot = Local;
        PreviousFeet = Feet;
        PreviousStance = Stance;
    }
};
}

// 现有接口把烟雾罐落地和普通墙面命中都标作 IMPACT_WORLD。先记住本机投掷，
// 再以相同槽号、时间和运动范围筛掉无关命中。最终位置始终取核心回报的落点。
struct FBfSmokeScreen
{
    int32 Thrower = INDEX_NONE;
    uint32 ThrownAt = 0, LandedAt = 0;
    FVector Origin = FVector::ZeroVector, Direction = FVector::ZeroVector;
    FVector Center = FVector::ZeroVector;
    bool bActive = false;

    bool Land(const SimFxEvent& E, uint32 Tick, FVector Position)
    {
        if (Thrower == INDEX_NONE || E.fx_type != SIM_FX_IMPACT_WORLD || E.shooter_slot != Thrower)
            return false;
        const uint32 Elapsed = Tick-ThrownAt;
        if (Elapsed > 360)
        {
            Thrower = INDEX_NONE;
            return false;
        }
        // 输入到回包之间会相差若干步。只用近似轨迹作筛选，不在客户端决定落点或碰撞。
        const FVector Delta = Position-Origin;
        const double Along = FVector::DotProduct(Delta,Direction.GetSafeNormal2D());
        const double Time = Elapsed/60.;
        if (Along < -100. || Along > (Time+.2)*2200. || Delta.Size2D() > 2200.*(Time+.2)) return false;
        if (Direction.SizeSquared2D() > .01 &&
            FMath::Abs(Delta.X*Direction.Y-Delta.Y*Direction.X) > 130.) return false;
        Center = Position;
        LandedAt = Tick;
        bActive = true;
        Thrower = INDEX_NONE;
        return true;
    }

    void Draw(FHarborBatch& Clouds, uint32 Tick)
    {
        if (!bActive) return;
        // 用模拟步计时，本地暂停时粒子不老化。480 步正好是八秒。
        const uint32 Age = Tick-LandedAt;
        if (Age >= 480) { bActive=false; return; }
        const float T = Age/60.f;
        const float Expand = .18f+.82f*FMath::SmoothStep(0.f,.58f,T);
        const float Fade = 1.f-FMath::SmoothStep(7.1f,8.f,T);
        // 三层错开布置，近地层封住缝隙，外沿与顶层缓慢翻卷。外径约十二米。
        for (int32 I=0; I<54; ++I)
        {
            const float Layer = float(I%3);
            const float Angle = I*2.39996f+T*(.17f+.025f*Layer);
            const float Radius = (I%9 < 3 ? 105.f : 345.f-34.f*Layer)*Expand;
            const float Curl = FMath::Sin(Angle*1.7f+T*1.2f);
            const FVector Offset(Radius*FMath::Cos(Angle),Radius*FMath::Sin(Angle),
                                 (65.f+120.f*Layer+30.f*Curl)*Expand);
            const float Width = (463.f+58.f*Curl-40.f*Layer)*Expand*Fade;
            Clouds.Put(Center+Offset,FVector(1.12,.95,.87)*Width,FRotator(0,Angle*57.3f,18.f*Curl));
        }
    }
};

// 场景保存跨帧复用的粒子、灯光和事件记录，下一帧可以接着上一次的状态绘制。
struct FBfHarborScene
{
    const bool bHarbor;
    FRandomStream Random{836271};
    FHarborBatch Smoke, Wisps, Dust, Sparks, Light, Bricks, Stones, HitMist, ScreenClouds;
    FBfSmokeScreen Screen;
    FHarborFire Fires[5] {
        {{4850,-1170,12}, .99f}, {{1370,4080,18}, 1.26f}, {{-3930,4540,26}, .61f},
        {{-5060,-1380,15}, .86f}, {{2760,-4420,12}, .75f}
    };
    UPointLightComponent* Flash = nullptr;
    UPointLightComponent* MuzzleLight = nullptr;
    double MuzzleUntil = 0.;
    TArray<FHarborMote> Motes;
    float FlashLeft=0, WeatherClock=0, LightClock=0;
    float LastShot[SIM_MAX_PLAYERS]{};
    float LastCollapse = -10, LastStone = -10, LastBoom = -10;
    FHarborLocalAudio LocalAudio;
    FBfSpatialAudio SpatialAudio;
    // 弹体撞击后通常就从快照里消失，保留上一帧慢速弹迹的末端，供命中时查找。
    FVector HeavyHeads[SIM_MAX_PROJECTILES];
    int32 HeavyCount = 0;
    bool bLoggedAudio=false;
    uint32 LastTick = 0;
    uint64 LastSequence = 0;

    // 分组准备烟雾、火花和碎块用的模型与材质，再为固定火源和短暂闪光配灯。
    FBfHarborScene(AActor& Owner, bool bInHarbor) : bHarbor(bInHarbor)
    {
        auto* Ball=LoadObject<UStaticMesh>(nullptr,TEXT("/Engine/BasicShapes/Sphere.Sphere"));
        auto* Box=LoadObject<UStaticMesh>(nullptr,TEXT("/Engine/BasicShapes/Cube.Cube"));
        auto* Haze=LoadObject<UMaterialInterface>(nullptr,TEXT("/Game/Harbor/M_Smoke.M_Smoke"));
        auto* Glow=LoadObject<UMaterialInterface>(nullptr,TEXT("/Game/Harbor/M_Glow.M_Glow"));
        auto* Paint=LoadObject<UMaterialInterface>(nullptr,TEXT("/Game/Harbor/M_Painted.M_Painted"));
        if (!Paint) Paint=LoadObject<UMaterialInterface>(nullptr,TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
        if (!Glow) Glow=Paint;
        ScreenClouds.Init(Owner,Ball,Haze,{.31f,.36f,.38f},.67f,54);
        Smoke.Init(Owner,Ball,Haze,{.035f,.036f,.041f},.51f,90);
        Wisps.Init(Owner,Ball,Haze,{.156f,.148f,.145f},.37f,130);
        Dust.Init(Owner,Ball,Haze,{.45f,.35f,.25f},.43f,60);
        HitMist.Init(Owner,Ball,Haze,{.38f,.022f,.014f},.42f,24);
        Sparks.Init(Owner,Box,Glow,{7.5f,2.3f,.42f},1,104);
        Light.Init(Owner,Ball,Glow,{5.1f,.86f,.065f},1,75);
        if (bHarbor) Bricks.Init(Owner,Box,Paint,{.26f,.095f,.04f},1,120);
        const FLinearColor Cement = bHarbor ? FLinearColor(.28f,.245f,.198f) : FLinearColor(.55f,.55f,.52f);
        Stones.Init(Owner,Box,Paint,Cement,1,bHarbor ? 120 : 240);
        Motes.Reserve(240);
        if (bHarbor)
            for (auto& Fire:Fires)
                Fire.Light=MakeFireLight(Owner,Fire.Base+FVector(0,0,93),470.f*Fire.Scale);
        Flash=MakeFireLight(Owner,FVector::ZeroVector,580);
        MuzzleLight=MakeFireLight(Owner,FVector::ZeroVector,245);
        ResetRound();
        UE_LOG(LogTemp,Display,TEXT("Harbor FX: %d smoke columns, %d transient slots, smoke=%d"),
               bHarbor ? int32(UE_ARRAY_COUNT(Fires)) : 0,Motes.Max(),Haze!=nullptr);
    }

    // 这些组件挂在导演身上。只清空场景记录会让旧灯光和粒子留在世界里。
    void DestroyComponents()
    {
        for (auto* Batch : {&Smoke, &Wisps, &Dust, &Sparks, &Light, &Bricks, &Stones, &HitMist, &ScreenClouds})
            if (IsValid(Batch->Mesh)) Batch->Mesh->DestroyComponent();
        for (auto& Fire : Fires)
            if (IsValid(Fire.Light)) Fire.Light->DestroyComponent();
        if (IsValid(Flash)) Flash->DestroyComponent();
        if (IsValid(MuzzleLight)) MuzzleLight->DestroyComponent();
    }

    // 换局时清除残留粒子、累计步行距离和事件记录，保留已创建的组件供新一局复用。
    void ResetRound()
    {
        Motes.Reset();
        LastTick=0; LastSequence=0;
        LocalAudio = {};
        SpatialAudio = {};
        Screen = {};
        HeavyCount = 0;
        FlashLeft=0; LastCollapse=LastStone=LastBoom=-10;
        MuzzleUntil = 0.;
        if (MuzzleLight) MuzzleLight->SetIntensity(0);
        if (Flash) Flash->SetIntensity(0);
        for (float& Time:LastShot) Time=-10;
    }

    // 让各团烟错开时间循环上升，越高就飘得越远。火焰每帧摆动，灯光按间隔更新。
    void Weather(float Dt)
    {
        WeatherClock+=Dt;
        LightClock-=Dt;
        for (int32 K=0; K<int32(UE_ARRAY_COUNT(Fires)); ++K)
        {
            const auto& Fire=Fires[K];
            const float S=Fire.Scale;
            const float Time=WeatherClock+K*1.91f;
            if (LightClock<=0.f)
                Fire.Light->SetIntensity(S*(1050.f+195.f*FMath::Sin(Time*11.f)+142.f*FMath::Sin(Time*18.2f)));
            for (int32 I=0; I<17; ++I)
            {
                const float A=FMath::Frac(I/17.f+Time*(.046f+.0031f*K));
                const float Phase=I*4.107f+K*6.48f+Time*.54f;
                const float Curl=FMath::Sin(Phase);
                const float Spread=(54+220*A)*S;
                const double Z=S*(86+2200*A);
                const FVector P=Fire.Base+FVector(S*1650*A*A+Spread*Curl,
                    S*(-820*A*A)+Spread*.67*FMath::Cos(Phase*.83f),Z);
                const float Taper=FMath::SmoothStep(0.f,.045f,A)*(1.f-FMath::SmoothStep(.75f,1.f,A));
                const float Width=(215+825*A)*S*Taper*(1+.14f*Curl);
                auto& Cloud=(A<.56f && K!=2) ? Smoke : Wisps;
                Cloud.Put(P,FVector(1.43,.86,1.12)*Width,FRotator(25*Curl,Phase*41,Time*4.5f));
                Wisps.Put(P+FVector(.36*Width,-.21*Width,Width*.12*Curl),
                    FVector(.91,.67,.74)*Width,FRotator(Time*7,Phase*19,27*Curl));
            }
            for (int32 I=0; I<8; ++I)
            {
                const float A=FMath::Frac(Time*(.84f+.069f*I)+.1325f*I);
                const float Width=S*(1-A);
                const float Bend=FMath::Sin(Time*6.8f+I*2.383f);
                const FVector P=Fire.Base+FVector((I-3.5)*19.+Bend*17+A*57,FMath::Cos(I*3.92)*45.,S*(21+138*A));
                Light.Put(P,FVector(25+13*Bend,22,78+21*Bend)*Width,FRotator(-18*Bend,I*63.f,22*Bend));
                const float E=FMath::Frac(I*.141f+Time*.382f);
                Sparks.Put(Fire.Base+FVector(153*E+Bend*39,FMath::Cos(I*1.72+E*2.2)*81.,S*(29+324*E)),
                    FVector(2.,2.,11.)*(1-E),FRotator(-27,0,0));
            }
        }
        if (LightClock<=0) LightClock=.075f;
    }

    // 在事件位置附近生成一批临时粒子。墙体破碎时比普通碰撞扬起更多尘土和碎块。
    void Burst(FVector Center, FVector Axis, bool bBreak, FVector Extent, bool bHot)
    {
        for (int32 I=0; I<(bBreak ? 17 : 5) && Motes.Num()<240; ++I)
        {
            auto& M=Motes.AddDefaulted_GetRef();
            const bool bDust=I<(bBreak ? 4 : 1);
            const FVector Offset=Random.VRand()*Extent;
            M.Position=Center+Offset;
            M.Angle=FRotator(Random.FRand()*170.,Random.FRand()*354.,Random.FRand()*160.);
            M.Spin=FRotator(Random.FRandRange(-128,128),Random.FRandRange(-300,300),Random.FRandRange(-355,355));
            const FVector D=(Random.VRand()+FVector(0,0,.48)+Axis*.85).GetSafeNormal();
            if (bDust)
            {
                M.Kind=(bHot && I==2) ? FHarborMote::Soot : FHarborMote::Dust;
                M.Velocity=D*Random.FRandRange(33,109);
                M.Dimensions=FVector(1.19,.95,1.04)*Random.FRandRange(59,99)*(bBreak?3.:.8);
                M.Life=Random.FRandRange(.6f,1.06f)*(bBreak?2.9f:1.f);
                M.Spin*=.085;
            }
            else if (bHot && I==4)
            {
                M.Kind=FHarborMote::Shock; M.Velocity=FVector(0,0,100);
                M.Dimensions=FVector(150,150,160); M.Life=.16f;
            }
            else if (I<(bBreak?8:3))
            {
                M.Kind=FHarborMote::Ash;
                M.Velocity=D*Random.FRandRange(310,960);
                M.Dimensions=FVector(Random.FRandRange(8,25),1.25,1.25);
                M.Life=Random.FRandRange(.09f,.32f);
            }
            else
            {
                // 只有港区有红砖。靶场等地图的碎块全部使用浅灰色水泥。
                M.Kind=(bHarbor && I%3==0) ? FHarborMote::Brick : FHarborMote::Mortar;
                M.Velocity=D*Random.FRandRange(136,560);
                M.Dimensions=FVector(1.35,.84,.58)*Random.FRandRange(5,17)*(bBreak?1.:.28);
                M.Life=bBreak ? Random.FRandRange(7,15) : Random.FRandRange(.8f,1.6f);
            }
        }
        if (bHot)
        {
            FlashLeft=.16f;
            Flash->SetWorldLocation(Center+FVector(0,0,65));
        }
    }

    // 靶板火花沿表面法线向外散开，中心的发光球只亮约十分之一秒。
    void MetalHit(FVector Center, FVector Normal)
    {
        for (int32 I=0; I<13 && Motes.Num()<240; ++I)
        {
            auto& M = Motes.AddDefaulted_GetRef();
            M.Kind = I ? FHarborMote::Ash : FHarborMote::Shock;
            M.Position = Center + Normal*3.;
            M.Velocity = I ? (Normal*.83+Random.VRand()+FVector::UpVector*.45)*Random.FRandRange(290,620)
                           : Normal*18.;
            M.Dimensions = I ? FVector(Random.FRandRange(12,36),1.8,1.8) : FVector(29);
            M.Angle = M.Spin = FRotator::ZeroRotator;
            M.Life = I ? Random.FRandRange(.13f,.32f) : .105f;
        }
    }

    // 复用粒子池，人物命中只喷出一小团雾和两颗火花，不创建临时对象或地面碎块。
    void HitPlayer(FVector Center, FVector Normal)
    {
        for (int32 I = 0; I < 3 && Motes.Num() < 240; ++I)
        {
            auto& M = Motes.AddDefaulted_GetRef();
            M.Kind = I == 0 ? FHarborMote::Mist : FHarborMote::Ash;
            M.Position = Center;
            M.Velocity = (Random.VRand() + Normal * .68 + FVector::UpVector * .4) * (I == 0 ? 94. : 230.);
            M.Dimensions = I == 0 ? FVector(29,21,27) : FVector(8,1,1);
            M.Angle = M.Spin = FRotator::ZeroRotator;
            M.Life = I == 0 ? .19f : .085f;
        }
    }

    // 枪口和坍塌各自使用一盏灯。即使同时触发，也不会把一盏灯来回搬动。
    void UpdateMuzzle(double Now)
    {
        if (MuzzleUntil > 0. && Now >= MuzzleUntil)
        {
            MuzzleLight->SetIntensity(0.f);
            MuzzleUntil = 0.;
        }
    }

    bool NearHeavyTrail(FVector Position, float StepCm) const
    {
        // 收包间隔常常跨越几步，末端距撞击点太远时宁可保留普通碰撞声。
        const double RadiusSquared = FMath::Square(3. * StepCm);
        for (int32 I = 0; I < HeavyCount; ++I)
            if (FVector::DistSquared(HeavyHeads[I], Position) <= RadiusSquared) return true;
        return false;
    }

    // 按经过的时间推进闪光和粒子动画，最后把各组实例一起送去绘制。
    void Particles(float Dt)
    {
        if (FlashLeft>0.f)
        {
            FlashLeft=FMath::Max(0.f, FlashLeft-Dt);
            Flash->SetIntensity(12000.f*FMath::Square(FlashLeft/.16f));
        }
        // 从后往前遍历。删除过期粒子时，换到当前位置的末尾粒子本帧已经处理过了。
        for (int32 I=Motes.Num()-1; I>=0; --I)
        {
            auto& M=Motes[I];
            const float A=M.Age/M.Life;
            if (A>=1.f) { Motes.RemoveAtSwap(I,1,EAllowShrinking::No); continue; }
            M.Age+=Dt;
            M.Angle+=M.Spin*Dt;
            if (M.Kind==FHarborMote::Dust || M.Kind==FHarborMote::Soot)
            {
                M.Velocity=FMath::VInterpTo(M.Velocity,FVector(50,-23,38),Dt,1.25f);
                M.Position+=M.Velocity*Dt;
                M.Position.Z=FMath::Max(M.Position.Z,8.);
                const float Scale=(.22f+1.12f*FMath::Sqrt(A))*(1-FMath::SmoothStep(.54f,1.f,A));
                (M.Kind==FHarborMote::Dust ? Dust : Smoke).Put(M.Position,M.Dimensions*Scale,M.Angle);
            }
            else if (M.Kind==FHarborMote::Mist)
            {
                M.Position += M.Velocity * Dt;
                HitMist.Put(M.Position, M.Dimensions * (.4f + 2.f*A) * (1.f-A));
            }
            else if (M.Kind==FHarborMote::Shock)
            {
                M.Position+=M.Velocity*Dt;
                Light.Put(M.Position,M.Dimensions*(1-A),M.Angle);
            }
            else
            {
                // 碎块只在假定的平地上弹跳几次，无需查询地图碰撞。
                if (M.Bounces<3)
                {
                    M.Velocity.Z-=980*Dt;
                    M.Position+=M.Velocity*Dt;
                    const double Floor=M.Dimensions.Z*.5+2;
                    if (M.Position.Z<Floor && M.Velocity.Z<0)
                    {
                        M.Position.Z=Floor;
                        M.Velocity*=FVector(.62,.62,-.34);
                        M.Spin*=.48;
                        if (++M.Bounces>=3) { M.Spin=FRotator::ZeroRotator; M.Angle.Pitch=M.Angle.Roll=0; }
                    }
                }
                const float Scale=1-FMath::SmoothStep(.80f,1.f,A);
                if (M.Kind==FHarborMote::Ash) Sparks.Put(M.Position,M.Dimensions*Scale,M.Velocity.Rotation());
                else (M.Kind==FHarborMote::Brick ? Bricks : Stones).Put(M.Position,M.Dimensions*Scale,M.Angle);
            }
        }
        Smoke.Flush(); Wisps.Flush(); Dust.Flush(); Light.Flush(); Sparks.Flush(); Bricks.Flush(); Stones.Flush();
        HitMist.Flush();
    }

    void Draw(UWorld& World, const bf::shell::BfFrame& F, const TArray<FTransform>& Walls,
              const FBfHarborView& View, FBfHarborMix* Mix);
};

// 每帧都推进烟火动画，只有收到新的画面序号才处理一次脚步、坍塌等事件。
void FBfHarborScene::Draw(UWorld& World, const bf::shell::BfFrame& F, const TArray<FTransform>& Walls,
                          const FBfHarborView& View, FBfHarborMix* Mix)
{
    if (F.local_pred_tick<LastTick || F.render_sequence<LastSequence) ResetRound();
    const float Dt=FMath::Clamp(World.GetDeltaSeconds(),.0001f,.12f);
    const float Now=World.GetTimeSeconds();
    UpdateMuzzle(World.GetTimeSeconds());
    if (bHarbor) Weather(Dt);
    const int32 Local=F.has_hud ? int32(F.hud.local_slot_id) : 0;
    const FVector Feet(F.camera_position[0], F.camera_position[1], F.camera_position[2]);
    FVector Listener=Feet+FVector(0,0,150);
    FRotator Look=FRotator::ZeroRotator;
    if (auto* PC=World.GetFirstPlayerController()) PC->GetPlayerViewPoint(Listener,Look);
    const FVector Right=FRotationMatrix(Look).GetUnitAxis(EAxis::Y);
    // 声源越远，音量越小。标为自身的音效忽略距离和方向，左右声道音量相同。
    const auto Play=[&](EHarborCue Sound, FVector P, float Level, bool bSelf=false, float Pitch=1.f,
                        BfWeaponRegistry::FAudio Profile={})
    {
        if (!Mix) return;
        const FVector Offset=P-Listener;
        const float Distance=bSelf ? 0.f : float(Offset.Size());
        const float Pan=bSelf ? 0.f : float(FVector::DotProduct(Right,Offset.GetSafeNormal()));
        const float Attenuation=1.f/(1.f+Distance*.00125f);
        Mix->Trigger(Sound,Level*Attenuation,Pan,Pitch*Random.FRandRange(.92f,1.08f),Distance,Profile);
    };
    if (Mix)
    {
        if (!bLoggedAudio)
        {
            const int32 Peak = Mix->FirstSecondPeak.load(std::memory_order_relaxed);
            if (Peak >= 0)
            {
                UE_LOG(LogTemp,Display,TEXT("Harbor audio rendered: %d stereo frames, pre-volume peak %d/32767"),HarborRate,Peak);
                bLoggedAudio=true;
            }
        }
        const float Water = bHarbor ? 1.f-FMath::SmoothStep(385.f,1660.f,float(FMath::Abs(Feet.Y))) : 0.f;
        Mix->WaterTarget.store(Water,std::memory_order_relaxed);
        Mix->WaterPan.store(float(-Right.Y)*FMath::Clamp(float(Feet.Y/250.),-1.f,1.f),std::memory_order_relaxed);
    }
    if (F.render_sequence!=LastSequence)
    {
        if (Mix)
        {
            LocalAudio.Observe(*Mix, F, Local, Feet, View.bFireHeld, Now, Dt, Random);
            SpatialAudio.Observe(*Mix, F, Local, Listener, Right, View.MaxExplosiveStepCm);
        }

        // 用建筑编号和墙块编号查到原来的位置与尺寸，让碎屑从消失的墙块处飞出。
        bool bBroke=false;
        for (uint32 I=0; I<F.debris_count && I<8; ++I)
        {
            const auto& E=F.debris[I];
            const int32 Key=E.building_id*64+E.piece_id;
            if (!Walls.IsValidIndex(Key)) continue;
            const auto& T=Walls[Key];
            const FVector P=T.GetLocation();
            Burst(P,FVector::UpVector,true,T.GetScale3D()*40.,!bBroke);
            bBroke=true;
            if (Now-LastCollapse>.25f) { Play(EHarborCue::Collapse,P,1.45f); LastCollapse=Now; }
            else if (I<3) Play(EHarborCue::Crunch,P,.37f);
        }
        int32 Hits=0;
        for (uint32 I=0; I<F.fx_count; ++I)
        {
            const auto& E=F.fx[I];
            const bool bLocal=Local<SIM_MAX_PLAYERS && E.shooter_slot==Local;
            const FVector P(E.pos[0],E.pos[1],E.pos[2]);
            const FVector N(E.normal[0],E.normal[1],E.normal[2]);
            if (Screen.Land(E,F.local_pred_tick,P))
            {
                Play(EHarborCue::SmokeHiss,P,.9f);
                continue;
            }
            // 同一爆炸可能同时命中地面、人物和墙块。低频尾音只叠一次，避免连续过载。
            const bool bImpact = E.fx_type == SIM_FX_IMPACT_WORLD || E.fx_type == SIM_FX_IMPACT_PLAYER ||
                                 E.fx_type == SIM_FX_BUILDING_BREAK;
            if (bImpact && Now - LastBoom > .11f &&
                ((bLocal && View.bLocalExplosive) || NearHeavyTrail(P, View.MaxExplosiveStepCm)))
            {
                Play(EHarborCue::RocketBoom,P,1.65f);
                LastBoom = Now;
            }
            switch (E.fx_type)
            {
                case SIM_FX_MUZZLE_FLASH:
                    if (E.shooter_slot<SIM_MAX_PLAYERS && Now-LastShot[E.shooter_slot]>.041f)
                    {
                        LastShot[E.shooter_slot]=Now;
                        // 快照只给出本机的装备编号。远端事件保留通用声效，避免跟着本机切换音色。
                        const auto Profile = bLocal && F.has_hud
                            ? BfWeaponRegistry::AudioFor(F.hud.weapon) : BfWeaponRegistry::FAudio{};
                        Play(EHarborCue::Report,P,bLocal?.67f:.46f,bLocal,1.f,Profile);
                        if (bLocal)
                        {
                            // 靠近第一人称模型前端，亮 50 毫秒。用结束时刻计时，低帧率也能看到第一帧。
                            MuzzleLight->SetWorldLocation(P + (N.IsNearlyZero() ? Look.Vector() : N) * 55. + Right * 7.);
                            MuzzleLight->SetIntensity(2350.f);
                            MuzzleUntil = World.GetTimeSeconds() + .05;
                        }
                        else if (Motes.Num()<240)
                        {
                            auto& M=Motes.AddDefaulted_GetRef();
                            M.Kind=FHarborMote::Shock; M.Position=P+N*32;
                            M.Velocity=FVector::ZeroVector; M.Dimensions=FVector(24,13,13);
                            M.Angle=N.Rotation(); M.Spin=FRotator::ZeroRotator; M.Life=.059f;
                        }
                    }
                    break;
                case SIM_FX_IMPACT_WORLD:
                    if (++Hits<=7)
                    {
                        const bool bMetal = View.Director && View.Director->IsRangeMetalImpact(P);
                        if (bMetal) MetalHit(P,N);
                        else Burst(P,N,false,FVector(2),false);
                        if (Now-LastStone>.042f)
                        {
                            Play(bMetal ? EHarborCue::Metal : EHarborCue::Stone,P,bMetal ? .68f : .46f);
                            LastStone=Now;
                        }
                    }
                    break;
                case SIM_FX_IMPACT_PLAYER:
                    if (++Hits<=7) HitPlayer(P,N);
                    if (bLocal) Play(EHarborCue::Tag,P,.27f,true,E.hit_zone==1?1.23f:1.f);
                    else if (E.target_slot==Local) Play(EHarborCue::Crunch,P,.4f,true,.8f);
                    break;
                case SIM_FX_PLAYER_KILL:
                    if (Mix) LocalAudio.ConfirmKill(*Mix,E,Local);
                    break;
                // 已经按墙块生成过碎屑时，跳过同一帧的通用破碎效果，避免重复。
                case SIM_FX_BUILDING_BREAK:
                    if (!bBroke && Hits<6)
                    {
                        ++Hits;
                        Burst(P,N,true,FVector(28),true);
                        if (Now-LastCollapse>.25f) { Play(EHarborCue::Collapse,P,1.45f); LastCollapse=Now; }
                    }
                    break;
                default: break;
            }
        }
        // 本帧的命中事件都看完后，再更新供下一帧查找的弹迹末端。
        HeavyCount = 0;
        for (uint32 I = 0; I < F.projectile_count && I < SIM_MAX_PROJECTILES; ++I)
        {
            const auto& T = F.tracers[I];
            if (View.IsExplosiveTrail(T.transform.scale[0]))
                HeavyHeads[HeavyCount++] = FVector(T.head[0], T.head[1], T.head[2]);
        }
        LastSequence=F.render_sequence;
        LastTick=F.local_pred_tick;
    }
    Screen.Draw(ScreenClouds,F.local_pred_tick);
    ScreenClouds.Flush();
    Particles(Dt);
}

// 这些提示只从本机发出。即使没有声音设备，也不能阻止道具的画面反馈。
void UBfHarborFX::UseGadget(int32 Id, int32 Slot, uint32 Tick, FVector Origin, FVector Direction)
{
    constexpr EHarborCue Sounds[] = {
        EHarborCue::Heal, EHarborCue::Resupply, EHarborCue::PinPull, EHarborCue::SmokeHiss
    };
    if (Id < 0 || Id >= int32(UE_ARRAY_COUNT(Sounds))) return;
    if (Wave) Wave->Mix->Trigger(Sounds[Id],.54f,0.f,1.f,0.f);
    if (Id == 3 && Scene) Scene->Screen = {Slot,Tick,0,Origin,Direction};
}

void UBfHarborFX::HoldBreath()
{
    if (Wave) Wave->Mix->Trigger(EHarborCue::Breath,.28f,0.f,1.f,0.f);
}

void UBfHarborFX::PlayStreak(int32 Count)
{
    if (Wave && Count >= 2)
        Wave->Mix->Trigger(EHarborCue::Streak,.68f,0.f,1.f+.12f*FMath::Min(Count-2,2),0.f);
}

void UBfHarborFX::PlayRadio(bool bOrder)
{
    if (Wave) Wave->Mix->Trigger(bOrder ? EHarborCue::RadioKey : EHarborCue::RadioAlert,.48f,0.f,1.f,0.f);
}

// 本地菜单里不推进模拟，也不重播上一帧事件，只更新滑块和短时灯光。
void UBfHarborFX::UpdatePaused(const FBfUserSettings& Settings)
{
    if (Wave) Wave->Mix->SetVolumes(Settings);
    if (Scene && GetWorld()) Scene->UpdateMuzzle(GetWorld()->GetTimeSeconds());
}

// 客户端首次调用时创建场景，以后逐帧复用。没有可用的音频设备时仍会绘制特效。
void UBfHarborFX::Present(const bf::shell::BfFrame& Frame, const FBfUserSettings& Settings,
                          const TArray<FTransform>& Walls, const FBfHarborView& View)
{
    UWorld* World=GetWorld();
    AActor* Owner=GetOwner();
    if (!World || !Owner || World->GetNetMode()==NM_DedicatedServer) return;
    if (!Scene)
    {
        Scene=MakeShared<FBfHarborScene>(*Owner, View.bHarbor);
        if (World->AllowAudioPlayback() && World->GetAudioDeviceRaw())
        {
            Wave=NewObject<UBfHarborWave>(this);
            Wave->Mix=MakeShared<FBfHarborMix,ESPMode::ThreadSafe>();
            Ambience=NewObject<UAudioComponent>(Owner);
            Owner->AddInstanceComponent(Ambience);
            Ambience->SetAutoActivate(false);
            Ambience->bAutoDestroy=false;
            Ambience->bStopWhenOwnerDestroyed=true;
            // 混音器已经算好了左右声道，再让引擎按方位处理一次会改变听到的方向。
            Ambience->bAllowSpatialization=false;
            Ambience->SetSound(Wave);
            Ambience->RegisterComponent();
            // 首次播放前先传入设置，避免静音用户在启动时听到一小段默认音量。
            Wave->Mix->SetVolumes(Settings);
            Ambience->Play();
            UE_LOG(LogTemp,Display,TEXT("Harbor audio: stereo %d Hz, 22 voices, 2 reflection paths"),HarborRate);
        }
    }
    else if (Wave) Wave->Mix->SetVolumes(Settings);
    Scene->Draw(*World,Frame,Walls,View,Wave ? Wave->Mix.Get() : nullptr);
}

// 切图发生在同一关卡里，UE 不会自动替我们移除上一张图的声音和粒子。
void UBfHarborFX::ResetBattlefield()
{
    if (Scene) Scene->DestroyComponents();
    Scene.Reset();
    if (Ambience)
    {
        Ambience->Stop();
        Ambience->DestroyComponent();
    }
    Ambience = nullptr;
    Wave = nullptr;
}

// 退出关卡时组件由 UE 统一销毁，这里只需停播并释放引用。
void UBfHarborFX::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
    if (Ambience) Ambience->Stop();
    Scene.Reset();
    Ambience=nullptr;
    Wave=nullptr;
    Super::EndPlay(EndPlayReason);
}

#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS
// 直接读取独立混音器的采样和事件队列，测试不需要声卡，也不会把测试音送到玩家耳机。
void BfVerifyAudioMix(FAutomationTestBase& Test)
{
    auto Mix = MakeUnique<FBfHarborMix>();
    bool bValid = true;
    for (const auto& Clip : Mix->Clips)
    {
        float Peak = 0.f;
        for (float Sample : Clip)
        {
            bValid &= FMath::IsFinite(Sample);
            Peak = FMath::Max(Peak, FMath::Abs(Sample));
        }
        bValid &= Peak > .01f;
    }
    Test.TestTrue(TEXT("每段合成提示音都有有效的非静音采样"), bValid);

    FBfUserSettings Settings;
    const auto RenderPeak = [&](float Master, float Sfx, float Ambience)
    {
        Settings.MasterVolume = Master;
        Settings.SfxVolume = Sfx;
        Settings.AmbienceVolume = Ambience;
        Mix->SetVolumes(Settings);
        int16 Samples[1024]{};
        Mix->Render(Samples, 512);
        int32 Peak = 0;
        for (int16 Sample : Samples) Peak = FMath::Max(Peak, FMath::Abs(int32(Sample)));
        return Peak;
    };
    Test.TestTrue(TEXT("关闭音效时仍有环境声"), RenderPeak(1,0,1) > 0);
    Test.TestTrue(TEXT("关闭环境声且没有事件时静音"), RenderPeak(1,1,0) == 0);
    Mix->Trigger(EHarborCue::KillConfirm, 1.f, 0.f, 1.f, 0.f);
    Test.TestTrue(TEXT("关闭环境声时仍有确认音"), RenderPeak(1,1,0) > 0);
    Test.TestTrue(TEXT("关闭音效可以立即静音正在播放的事件"), RenderPeak(1,0,0) == 0);
    Test.TestTrue(TEXT("总音量同时控制两条音轨"), RenderPeak(0,1,1) == 0);

    // 每次读出一个事件，空队列返回 Count。这样能同时发现漏响和一帧重复入队。
    const auto Next = [&Mix]() {
        FHarborCue Cue;
        return Mix->Events.Dequeue(Cue) ? Cue.Sound : EHarborCue::Count;
    };
    SimFxEvent Kill{};
    Kill.fx_type = SIM_FX_PLAYER_KILL;
    Kill.hit_zone = 1;
    Kill.target_slot = 2;
    FHarborLocalAudio::ConfirmKill(*Mix, Kill, 0);
    Test.TestTrue(TEXT("友军不触发击杀音"), Next() == EHarborCue::Count);
    Kill.target_slot = 1;
    FHarborLocalAudio::ConfirmKill(*Mix, Kill, 0);
    Test.TestTrue(TEXT("爆头击杀叠加金属提示音"), Next() == EHarborCue::KillConfirm &&
        Next() == EHarborCue::HeadshotKill && Next() == EHarborCue::Count);

    auto F = MakeUnique<bf::shell::BfFrame>();
    F->has_hud = true;
    F->health[0] = 100;
    // 用有明确左右方向的短轨迹验证混音器，测试无需打开真实音频设备。
    FBfSpatialAudio Spatial;
    const auto Listen = [&]() { Spatial.Observe(*Mix,*F,0,FVector::ZeroVector,FVector::RightVector,180.f); };
    F->health[1] = 100;
    F->soldiers[1].scale = {1,1,1};
    F->soldiers[1].position = {0,400,0};
    Listen();
    for (int32 I=1; I<=3; ++I)
    {
        F->soldiers[1].position[0] = float(50*I);
        Listen();
    }
    FHarborCue Step;
    Test.TestTrue(TEXT("右侧的士兵走足一步才发出一次右偏脚步声"),
        Mix->Events.Dequeue(Step) && Step.Sound == EHarborCue::LeftStep &&
        Step.Right > Step.Left && Next() == EHarborCue::Count);
    F->soldiers[1].position = {0,1950,0};
    for (int32 I=0; I<4; ++I)
    {
        F->soldiers[1].position[0] += 60.f;
        Listen();
    }
    Test.TestTrue(TEXT("十八米外不累计脚步"), Next() == EHarborCue::Count);

    F->fx_count = F->projectile_count = 1;
    F->fx[0] = {SIM_FX_MUZZLE_FLASH,0,1,255,{-1800,-350,0},{1,0,0}};
    auto& Path = F->tracers[0];
    Path.tail = {-400,-350,0};
    Path.head = {400,-350,0};
    Path.transform.scale[0] = 800;
    Listen();
    Test.TestTrue(TEXT("恰好三点五米不触发掠过音"), Next() == EHarborCue::Count);
    F->fx_count = 0;
    Path.head[1] = Path.tail[1] = -340;
    Listen();
    Listen();
    FHarborCue Whiz;
    Test.TestTrue(TEXT("同一条左侧弹迹只响一次"), Mix->Events.Dequeue(Whiz) &&
        Whiz.Sound == EHarborCue::Whiz && Whiz.Left > Whiz.Right && Next() == EHarborCue::Count);
    F->fx_count = 1;
    F->fx[0].shooter_slot = 2;
    F->fx[0].pos[1] = -340;
    Listen();
    Test.TestTrue(TEXT("友军弹迹不触发掠过音"), Next() == EHarborCue::Count);
    F->fx_count = F->projectile_count = 0;

    // 烟幕以核心命中坐标为准，在第 480 步释放整批实例。
    FBfSmokeScreen SmokeTest{0,10,0,FVector::ZeroVector,FVector::ForwardVector};
    FHarborBatch Clouds;
    Clouds.Instances.SetNum(54);
    SimFxEvent Landing{};
    Landing.fx_type = SIM_FX_IMPACT_WORLD;
    Landing.shooter_slot = 1;
    const FVector Point(1200,0,0);
    Test.TestFalse(TEXT("他人命中不会生成自己的烟幕"), SmokeTest.Land(Landing,44,Point));
    Landing.shooter_slot = 0;
    Test.TestTrue(TEXT("本次投掷只能落地一次"), SmokeTest.Land(Landing,44,Point) &&
        !SmokeTest.Land(Landing,45,Point) && SmokeTest.Center.Equals(Point));
    SmokeTest.Draw(Clouds,523);
    Test.TestTrue(TEXT("第 479 步烟幕仍在"), Clouds.Used == 54);
    Clouds.Used = 0;
    SmokeTest.Draw(Clouds,524);
    Test.TestTrue(TEXT("八秒后清空烟幕"), Clouds.Used == 0 && !SmokeTest.bActive);
    F->hud.ammo = 1;
    F->hud.flag_count = SIM_MAX_FLAGS;
    F->hud.flags[SIM_MAX_FLAGS-1].owner = 255;
    FRandomStream Random(37);
    FHarborLocalAudio State;
    const auto Observe = [&](bool bFire) {
        State.Observe(*Mix,*F,0,FVector::ZeroVector,bFire,1.f,1.f/60.f,Random);
    };
    Observe(false);
    F->hud.ammo = 0;
    Observe(true);
    Test.TestTrue(TEXT("最后一发不会误报空仓"), Next() == EHarborCue::Count);
    Observe(false);
    Observe(true);
    Observe(true);
    Test.TestTrue(TEXT("按住扳机只响一次空仓声"), Next() == EHarborCue::DryFire && Next() == EHarborCue::Count);
    F->hud.reload_ticks = 15;
    Observe(false);
    F->hud.reload_ticks = 0;
    F->hud.ammo = 30;
    Observe(false);
    Test.TestTrue(TEXT("换弹起止分别发声"), Next() == EHarborCue::ReloadClick && Next() == EHarborCue::ReloadLatch);
    F->health[0] = 30;
    Observe(false);
    F->health[0] = 0;
    Observe(false);
    Test.TestTrue(TEXT("低血量响心跳，阵亡停止"), Next() == EHarborCue::Heartbeat && Next() == EHarborCue::Count);
    F->hud.flags[SIM_MAX_FLAGS-1].owner = 0;
    Observe(false);
    F->hud.match_over = 1;
    Observe(false);
    Observe(false);
    Test.TestTrue(TEXT("最后一个据点易手和结算各响一次"), Next() == EHarborCue::FlagCapture &&
        Next() == EHarborCue::VictoryStinger && Next() == EHarborCue::Count);
}
#endif
