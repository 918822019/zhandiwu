#include "BfWeaponRegistry.h"
#include "BfContentCatalog.h"

namespace BfWeaponRegistry
{
namespace
{
// 共享的轮廓只写一次，每份外观清单各自选择要用的部分。
void AddBody(FVisual& V)
{
    for (int32 Side : {-1,1})
    {
        V.Add(EShape::Shell, Edge, {1,Side*2.34,.74}, {18,.34,.38});
        V.Add(EShape::Block, Black, {1.5,Side*2.49,-.44}, {12,.23,1.26});
        for (int32 I : {-1,1})
            V.Add(EShape::Tube, Edge, {1.+I*7.5,Side*2.52,-.42}, {.71,.71,.24}, FRotator(0,0,90));
    }
    V.Add(EShape::Shell, Steel, {.7,0,.14}, {22,5,5.25});
    V.Add(EShape::Shell, Black, {.6,0,2.5}, {21.6,4.4,.72});
    V.Add(EShape::Shell, Steel, {.4,0,2.92}, {16,3.53,.53});
    V.Add(EShape::Shell, Steel, {-10,0,-.17}, {2.2,5.2,5.14});
    V.Add(EShape::Shell, Black, {10.15,0,.11}, {1.54,5.43,5.22});
    V.Add(EShape::Block, Steel, {31,0,2.38}, {2.42,3.08,2.42});
    V.Add(EShape::Block, Black, {31,0,4.33}, {1.09,.55,1.75});
    V.Add(EShape::Block, Brass, {30.51,0,5.17}, {.2,.48,.26});
}

void AddWoodProfile(FVisual& V)
{
    V.Add(EShape::Stock, Walnut, {-14,0,-2.1}, {20,4.7,7.4}, FRotator(6,0,0));
    V.Add(EShape::Shell, Black, {-23.7,0,-3.9}, {1.6,4.8,7.2}, FRotator(6,0,0));
    V.Add(EShape::ForeEnd, Walnut, {15.9,0,-.8}, {21,5.2,5.7});
    for (int32 Side : {-1,1})
        V.Add(EShape::Shell, Grain, {16,Side*2.37,-.46}, {14,.28,1.25}, FRotator(2,0,0));
    V.Add(EShape::Barrel, Steel, {27.2,0,.94}, {24,2.44,2.44});
    V.Add(EShape::Barrel, Black, {39.5,0,.94}, {3.5,3.25,3.25});
    V.Add(EShape::Barrel, Steel, {25.5,0,.39}, {2.5,5.0,4.95});
    V.Add(EShape::Barrel, Steel, {28,0,.94}, {2,3.3,3.3});
}

void AddTopTrim(FVisual& V)
{
    V.Add(EShape::Shell, Black, {1.2,0,3.19}, {8.8,2.85,.32});
    V.Add(EShape::Shell, Edge, {1.28,-.77,3.34}, {7.6,1.1,.2});
    for (int32 Side : {-1,1})
    {
        V.Add(EShape::Block, Steel, {-4,Side*1.27,3.94}, {1.62,.42,1.52});
        V.Add(EShape::Block, Dial, {-4.83,Side*1.27,4.33}, {.12,.24,.22});
    }
}

FVisual AssaultRifle()
{
    FVisual V{TEXT("assault_rifle"), {10.4,-4.68,-4.58}, {-8.6,3.15,-5.},
              {-2.7,-4.7,-8.}, {43,0,.9}, {32.5,0,-5.3}};
    AddBody(V);
    AddWoodProfile(V);
    AddTopTrim(V);
    V.Add(EShape::Block, Black, {2.8,0,-5.8}, {6.2,3.6,8.8}, FRotator(-9,0,0), true);
    V.Add(EShape::Block, Steel, {3.3,0,-10.1}, {6.57,3.9,1.3}, FRotator(-9,0,0), true);
    return V;
}

FVisual BoltSniper()
{
    FVisual V{TEXT("bolt_sniper"), {10.4,-4.68,-4.58}, {-8.6,3.15,-5.},
              {-2.4,-5.8,-1.}, {43,0,.9}, {32.5,0,-8.5}, true};
    V.KickScale = 1.48f;
    AddBody(V);
    AddWoodProfile(V);
    V.Add(EShape::Barrel, Steel, {5,0,-1.4}, {9,3.5,3.5});
    V.Add(EShape::Barrel, Black, {7,0,5}, {14,4.6,4.6});
    V.Add(EShape::Barrel, Steel, {14.5,0,5}, {4.8,5.6,5.6});
    V.Add(EShape::Barrel, Steel, {-.5,0,5}, {3.8,5.5,5.5});
    V.Add(EShape::Tube, Black, {-2.4,0,5}, {4.85,4.85,.3}, FRotator(90,0,0));
    V.Add(EShape::Tube, Edge, {4.6,0,7.2}, {2.2,2.2,.95});
    return V;
}

FVisual SubmachineGun()
{
    FVisual V{TEXT("submachine_gun"), {10.4,-4.68,-4.58}, {-8.6,3.15,-5.},
              {-2.7,-4.7,-8.}, {35,0,.9}, {32.5,0,-5.3}};
    V.KickScale = .66f;
    AddBody(V);
    AddTopTrim(V);
    V.Add(EShape::Barrel, Black, {25,0,.36}, {16,4.65,4.65});
    V.Add(EShape::Barrel, Steel, {15,0,-.5}, {11,5.41,5.41});
    V.Add(EShape::Barrel, Steel, {-14,0,-1.84}, {12,3,3}, FRotator(11,0,0));
    for (int32 I=0; I<6; ++I)
        V.Add(EShape::Barrel, Steel, {20.5+I*1.85,0,.36}, {.57,4.87,4.87});
    V.Add(EShape::Block, Steel, {3.8,0,-8.5}, {3.8,3.1,13.3}, FRotator(7,0,0), true);
    return V;
}

FVisual RocketLauncher()
{
    FVisual V{TEXT("rocket_launcher"), {10.4,-6.6,-6.38}, {-8.6,5.07,-6.8},
              {25.,-5.6,-4.9}, {42,0,.9}, {32.5,0,-6.7}};
    V.KickScale = 1.74f;
    V.Add(EShape::Barrel, Cloth, {7,0,0}, {47,9.6,9.6});
    for (int32 I=0; I<5; ++I)
        V.Add(EShape::Barrel, Webbing, {-8.+I*3.7,0,0}, {3.58,9.75,9.75});
    V.Add(EShape::Barrel, Edge, {30,0,0}, {3.5,11.4,11.4});
    V.Add(EShape::Barrel, Black, {-15,0,0}, {4,12,12});
    V.Add(EShape::Block, Edge, {20,0,5.2}, {2,1,3.1});
    // 这三个色块拼成同一个可动道具。最后的 true 让它们一起跟随换装动画。
    V.Add(EShape::Barrel, Webbing, {32,0,0}, {10,8.2,8.2}, FRotator::ZeroRotator, true);
    V.Add(EShape::Barrel, Brass, {36,0,0}, {1.4,8.4,8.4}, FRotator::ZeroRotator, true);
    V.Add(EShape::Barrel, Edge, {38.5,0,0}, {4,5.6,5.6}, FRotator::ZeroRotator, true);
    return V;
}

FVisual LmgSupport()
{
    FVisual V{TEXT("lmg_support"), {14,-5.6,-5.2}, {-9.2,3.65,-5.6},
              {-2.9,-10.1,-8.5}, {54,0,.7}, {34,0,-6.4}};
    V.KickScale = 1.24f;
    // 大块冷色金属配一条暖色提把，让远近两种视野下的轮廓都容易分辨。
    V.Add(EShape::Stock, Walnut, {-15,0,-2.7}, {18,5.3,8.1}, FRotator(9,0,0));
    V.Add(EShape::Shell, Steel, {1,0,0}, {25,7,6.4});
    V.Add(EShape::Shell, Black, {.6,0,3.1}, {22.7,7.4,.84});
    V.Add(EShape::Shell, Edge, {.6,0,3.8}, {21.8,6.9,1.16});
    V.Add(EShape::Shell, Steel, {1,0,4.4}, {15,4.8,.48});
    for (int32 End : {-1,1})
        V.Add(EShape::Block, Steel, {13.+End*4.,2.9,5.4}, {1.2,1.15,6.2}, FRotator(End*10.,0,0));
    V.Add(EShape::Barrel, Walnut, {13,2.9,8.25}, {10.1,2.15,2.15});
    // 用深色小椭圆画出护筒上的孔，模型不用实时挖洞。
    V.Add(EShape::Barrel, Black, {30,0,.7}, {42,3.7,3.7});
    V.Add(EShape::Barrel, Edge, {26,0,.7}, {26,5.7,5.7});
    V.Add(EShape::Barrel, Steel, {49,0,.7}, {6,4.4,4.4});
    for (int32 I=0; I<8; ++I)
    {
        const double X = 15.5+I*3.;
        V.Add(EShape::Tube, Black, {X,0,3.51}, {2.1,1.4,.16});
        for (int32 Side : {-1,1})
            V.Add(EShape::Tube, Black, {X,Side*2.78,.7}, {2.1,1.4,.18}, FRotator(0,0,90));
    }
    // 大方盒和边条一起跟随换装动作。两侧细长的斜线勾出收起的双脚架。
    V.Add(EShape::Block, Cloth, {4,-3.,-8.}, {11,12,12}, FRotator::ZeroRotator, true);
    for (int32 Side : {-1,1})
    {
        V.Add(EShape::Block, Webbing, {4,-3.,-8.+Side*5.}, {11.6,12.5,1.1}, FRotator::ZeroRotator, true);
        V.Add(EShape::Barrel, Steel, {29,Side*3.25,-2.8}, {20,1.32,1.32}, FRotator(8,0,0));
        V.Add(EShape::Block, Black, {19.5,Side*3.25,-4.15}, {3,2.1,1.1});
        V.Add(EShape::Tube, Edge, {38,Side*3.25,-1.55}, {2.7,2.7,1.1}, FRotator(0,0,90));
    }
    for (int32 I=0; I<5; ++I)
        V.Add(EShape::Barrel, Brass, {3,-4.-I*1.08,1.1-.23*I*I}, {6.1,.98,.98});
    return V;
}
}

// 第一次创建后一直复用。无论目录里有多少编号，都只为每种外观准备一组组件。
const TArray<FVisual>& Visuals()
{
    static const TArray<FVisual> Models{AssaultRifle(), BoltSniper(), SubmachineGun(), RocketLauncher(), LmgSupport()};
    return Models;
}

int32 VisualIndex(int32 WeaponId)
{
    if (const auto* Entry = BfContentCatalog::FindWeapon(WeaponId))
    {
        const auto& Models = Visuals();
        for (int32 I=0; I<Models.Num(); ++I)
            if (Entry->VisualArchetype == Models[I].Archetype) return I;
    }
    return 0; // 目录里没有这个编号或缺少对应外观时，用第一项突击步枪。
}

FAudio AudioFor(int32 WeaponId)
{
    // 从左到右表示音高、滤波、衰减和混响。未知音色沿用步枪的默认值。
    if (const auto* Entry = BfContentCatalog::FindWeapon(WeaponId))
    {
        const FString& Name = Entry->AudioProfile;
        if (Name == TEXT("sniper_bolt"))     return {.79f, 1.f, .3f, 1.78f};
        if (Name == TEXT("smg_standard"))    return {1.39f, .85f, 13.f, .44f};
        if (Name == TEXT("launcher_rocket")) return {.48f, .21f, .1f, 1.38f};
        if (Name == TEXT("lmg_support"))     return {.91f, .43f, 5.f, .73f};
    }
    return {1.f, .74f, 2.f, 1.f}; // rifle_standard
}
}
