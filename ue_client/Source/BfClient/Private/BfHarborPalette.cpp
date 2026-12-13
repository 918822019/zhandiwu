#include "BfHarborPalette.h"

#include "BfBattlefield.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"

bool FBfHarborPalette::Initialize()
{
    auto* BaseSurface=LoadObject<UMaterialInterface>(nullptr,TEXT("/Game/Harbor/M_Surface.M_Surface"));
    if(!BaseSurface) return false;
    // 用同一个基础材质配出砖墙、石路等表面。每组分别加载底色、凹凸和表面属性贴图。
    auto Stone=[&](const TCHAR* Name, const TCHAR* MapName, float Span, FLinearColor Tint,
                   float Rough=1.f,float Wet=0.f,float Metal=0.f,float Relief=.94f) {
        auto* M=UMaterialInstanceDynamic::Create(BaseSurface,&Scene.Owner);
        for (auto Pair : {TPair<const TCHAR*,const TCHAR*>(TEXT("Albedo"),TEXT("Base")),
                          TPair<const TCHAR*,const TCHAR*>(TEXT("Bumps"),TEXT("Normal")),
                          TPair<const TCHAR*,const TCHAR*>(TEXT("Surface"),TEXT("ORM"))}) {
            const FString TexName=FString::Printf(TEXT("T_%s_%s"),MapName,Pair.Value);
            const FString Path=FString::Printf(TEXT("/Game/Harbor/Maps/%s.%s"),*TexName,*TexName);
            if(auto* Texture=LoadObject<UTexture2D>(nullptr,*Path)) M->SetTextureParameterValue(Pair.Key,Texture);
        }
        M->SetVectorParameterValue(TEXT("Color"),Tint);
        // 贴图按世界坐标铺开，这里用厘米指定一张贴图覆盖的宽度，相邻墙块的砖纹就能接上。
        M->SetScalarParameterValue(TEXT("Span"),Span);
        M->SetScalarParameterValue(TEXT("Roughness"),Rough);
        M->SetScalarParameterValue(TEXT("Metallic"),Metal);
        M->SetScalarParameterValue(TEXT("Wet"),Wet);
        M->SetScalarParameterValue(TEXT("Vertical"),Wet>0.f?0.f:1.f);
        M->SetScalarParameterValue(TEXT("Relief"),Relief);
        return Scene.MakeBatch(Name,Scene.CubeMesh,M);
    };
    Brick = Stone(TEXT("KilnBrick"),TEXT("red_brick_03"),127,{.95f,.81f,.70f});
    DarkBrick = Stone(TEXT("ClinkerBrick"),TEXT("red_brick_03"),154,{.48f,.47f,.44f});
    Pale = Stone(TEXT("LimePlaster"),TEXT("rough_plaster_broken"),345,{1.15f,1.07f,.94f});
    Slate = Stone(TEXT("MarinePlaster"),TEXT("rough_plaster_broken"),318,{.34f,.47f,.51f});
    Concrete = Stone(TEXT("Aggregate"),TEXT("concrete_wall_004"),208,{.84f,.86f,.85f});
    Road = Stone(TEXT("WetSetts"),TEXT("cobblestone_05"),330,{.66f,.65f,.64f},1.12f,.58f,0,.84f);
    BridgeStone = Stone(TEXT("BridgeSetts"),TEXT("cobblestone_embedded_asphalt"),408,{.69f,.67f,.62f},1.05f,.56f);
    Roof = Stone(TEXT("Pantiles"),TEXT("grey_roof_tiles"),254,{.68f,.71f,.78f});
    Timber = Stone(TEXT("Oak"),TEXT("worn_planks"),185,{.66f,.54f,.40f},.87f);
    Oxide = Stone(TEXT("RivetedIron"),TEXT("rusty_metal_03"),159,{.84f,.72f,.62f},.88f,0.f,.42f);
    Iron = Scene.PaintBatch(TEXT("Iron"),{.043f,.052f,.056f},.42f,.48f);
    Pane = Scene.PaintBatch(TEXT("ColdPane"),{.048f,.083f,.095f},.15f,.58f);
    Stripe = Scene.PaintBatch(TEXT("Ochre"),{.62f,.37f,.082f});
    Zinc = Scene.PaintBatch(TEXT("Zinc"),{.205f,.237f,.23f},.38f,.56f);
    WarmGlass = Scene.MakeBatch(TEXT("Occupied"),Scene.CubeMesh,Scene.MakePaint({2.4f,1.04f,.33f},true));
    // 水面单独使用带波纹的材质，稍后布置天空时还会设置倒影的方向和亮度。
    auto* WaterBase=LoadObject<UMaterialInterface>(nullptr,TEXT("/Game/Harbor/M_Water.M_Water"));
    if(!WaterBase) return false;
    WaterMI = UMaterialInstanceDynamic::Create(WaterBase,&Scene.Owner);
    Water = Scene.MakeBatch(TEXT("NieuweMaas"),Scene.CubeMesh,WaterMI);
    return true;
}

// 同名道具复用已加载的模型，每次摆放时只需要指定落地点、朝向和大小。
void FBfHarborPalette::Prop(const TCHAR* Source, FVector GroundPoint, double YawAngle, double Scale)
{
    using namespace BfBattlefield;
    const FString Key(Source);
    auto*& Mesh=PropCache.FindOrAdd(Key);
    if(!Mesh) {
        const FString Path=FString::Printf(TEXT("/Game/Harbor/Props/%s/%s/StaticMeshes/%s.%s"),Source,Source,Source,Source);
        Mesh=LoadObject<UStaticMesh>(nullptr,*Path);
    }
    if(!Mesh) return;
    // 不同模型的原点位置各异。用包围盒底面的中心对准落地点，旋转或缩放后也能贴地。
    const auto Bounds=Mesh->GetBounds();
    const FRotator Rot(0,YawAngle,0);
    const FVector Offset(Bounds.Origin.X,Bounds.Origin.Y,Bounds.Origin.Z-Bounds.BoxExtent.Z);
    auto* C=Component<UStaticMeshComponent>(Scene.Owner,Scene.Root);
    C->SetStaticMesh(Mesh); NoPhysics(*C);
    C->SetRelativeTransform(FTransform(Rot,GroundPoint-Rot.RotateVector(Offset*Scale),FVector(Scale)));
    C->SetCullDistance(11500.f); C->RegisterComponent();
    ++NumProps;
}
