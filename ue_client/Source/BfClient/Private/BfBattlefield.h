#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "UObject/UObjectGlobals.h"

class ABfRenderDirectorActor;
class UInstancedStaticMeshComponent;
class UMaterialInterface;
class UMaterialInstanceDynamic;
class UPrimitiveComponent;
class USceneComponent;
class UStaticMesh;
struct FBfHarborView;
struct SimMatchHudState;
namespace bf::shell { struct BfFrame; }

namespace BfBattlefield
{
// UE 基础网格的边长是 100 厘米。给出实际尺寸，这里统一换算成缩放倍数。
inline FTransform Box(FVector Center, FVector Size, FRotator Rotation = FRotator::ZeroRotator)
{
    return FTransform(Rotation, Center, Size / 100.);
}

// 挂到父节点后，调用方先设置材质、网格或灯光，再 RegisterComponent 让它进入场景。
template <class T>
T* Component(AActor& Owner, USceneComponent* Parent, FName Name = NAME_None)
{
    // 快速切回同一张图时，旧对象可能还在等待垃圾回收，不能占用原名。
    if (!Name.IsNone()) Name = MakeUniqueObjectName(&Owner, T::StaticClass(), Name);
    T* C = NewObject<T>(&Owner, Name);
    Owner.AddInstanceComponent(C);
    C->SetMobility(EComponentMobility::Movable);
    C->SetupAttachment(Parent);
    return C;
}

void NoPhysics(UPrimitiveComponent& ComponentToDisable);

// 生成边长 100 厘米、沿局部 +X 升高的斜坡。每条坡道只需按自己的尺寸和朝向摆放一次。
UStaticMesh* BuildWedgeMesh();

// 先把地图读成统一的厘米坐标，各个主题就不用关心文件版本和坐标轴的区别。
struct FMapLayout
{
    struct FShape { FTransform Transform; bool bWedge = false; };
    struct FFlag { FString Name; FVector Center; float Radius; };
    struct FZone { uint8 Team; FVector Center, HalfSize; };
    struct FSpawn { uint8 Team; FVector Position; };
    TArray<FShape> Solids;
    TArray<TArray<FShape>> Buildings;
    TArray<FFlag> Flags;
    TArray<FZone> Zones;
    TArray<FSpawn> Spawns;
    FString ThemeId = TEXT("rotterdam_harbor"); // 旧版地图没有主题名，沿用原来的港区布景。
    FString DefaultMode;
};

// 每块墙的装饰也走同一个登记函数，确保墙面消失时不会留下悬空的窗户。
using FAddPart = TFunctionRef<void(UInstancedStaticMeshComponent*, const FTransform&)>;
using FDrawSolid = TFunctionRef<void(int32, const FTransform&, bool, bool)>;
using FDrawWall = TFunctionRef<void(int32, int32, const FTransform&, FAddPart)>;
}

// 导演负责保管 UE 资源，这里只记录当前地图上有哪些物件，以及下一帧要更新哪些物件。
class FBfBattlefieldController final
{
public:
    explicit FBfBattlefieldController(ABfRenderDirectorActor& InDirector) : Director(InDirector) {}
    bool BuildBattlefield(const TArray<uint8>& Map);
    void ResetPresentation();
    void InitializeTracers();
    void UpdateTracers(const bf::shell::BfFrame& Frame, const FBfHarborView& View);
    void UpdateBattlefield(const bf::shell::BfFrame& Frame);
    void PresentDebrisAndFlags(const bf::shell::BfFrame& Frame);

    // 小地图按引用读取轮廓，换图时由本控制器重建，逐帧绘制无需复制数组。
    const FString& GetCurrentThemeId() const { return CurrentThemeId; }
    const TArray<FBox2D>& GetMapFootprints() const { return MapFootprints; }
    const TArray<FBox2D>& GetBankBounds() const { return BankBounds; }
    const TArray<FBox2D>& GetBridgeBounds() const { return BridgeBounds; }
    int32 GetCoverFootprintCount() const { return NumCoverFootprints; }
    bool IsRangeMetalImpact(const FVector& WorldPosition) const;

private:
    friend struct FBfBattlefieldBuilder;
    void ClearBattlefield();
    void UpdateObjectives(const SimMatchHudState& Hud);
    UInstancedStaticMeshComponent* MakeBatch(const FString& Label, UStaticMesh* Mesh, UMaterialInterface* Mat);
    UMaterialInstanceDynamic* MakePaint(const FLinearColor& Color, bool bEmissive = false);

    ABfRenderDirectorActor& Director;
    FString CurrentThemeId;
    TArray<FBox2D> MapFootprints, BankBounds, BridgeBounds;
    TArray<FBox> RangeMetalBounds;
    int32 NumCoverFootprints = 0;
    // 曳光网格挂在导演上，切图时只隐藏旧实例，变换数组继续复用。
    TArray<FTransform> TracerBuffer;

    // Index 是模型在实例组中的编号，Key 是核心的墙块编号。一块墙上的多个装饰共用同一个 Key。
    struct FPart
    {
        UInstancedStaticMeshComponent* Batch;
        int32 Index;
        FTransform Transform;
        int32 Key;
    };
    TArray<FPart> BuildingParts;
    TArray<uint8> LastWallVisibility;
    double LastDebrisTime = -1.;
    bool bLoggedFirstMatchFrame = false;

    // 组件都登记在导演名下。灯杆和灯球通过 SetMaterial 保管材质，控制器只借用它调色。
    TArray<FString> FlagNames;
    TArray<TWeakObjectPtr<UMaterialInstanceDynamic>> FlagPaint;
    TArray<UInstancedStaticMeshComponent*> Banners;
    TArray<FTransform> BannerFolds;
    TArray<USceneComponent*> FlagRoots;
    TArray<uint8> FlagOwners;
};

// 只在搭建地图时使用。组件由导演持有，临时布局和绘制回调都不会被保留到下一帧。
struct FBfBattlefieldBuilder
{
    FBfBattlefieldBuilder(FBfBattlefieldController& InState, const BfBattlefield::FMapLayout& InLayout,
                          USceneComponent* InRoot, UStaticMesh* InCube, UStaticMesh* InCylinder, UStaticMesh* InSphere);
    // 各主题提供坡面材质。斜坡由公共代码绘制，避免再在原地套一层实体方盒。
    bool DrawLayout(BfBattlefield::FDrawSolid DrawSolid, BfBattlefield::FDrawWall DrawWall,
                    UMaterialInterface* WedgeMaterial);
    UMaterialInstanceDynamic* MakePaint(const FLinearColor& Color, bool bEmissive = false);
    UInstancedStaticMeshComponent* MakeBatch(const TCHAR* Label, UStaticMesh* Mesh, UMaterialInterface* Material);
    UInstancedStaticMeshComponent* PaintBatch(const TCHAR* Label, FLinearColor Color,
                                              float Roughness = .65f, float Metallic = 0.f);
    void AddMetalBounds(const FVector& Center, const FVector& Size);

    AActor& Owner;
    USceneComponent* const Root;
    UStaticMesh* const CubeMesh;
    UStaticMesh* const CylinderMesh;
    UStaticMesh* const SphereMesh;
    const BfBattlefield::FMapLayout& Layout;
    const TArray<FBox2D>& MapFootprints;
    const TArray<FBox2D>& BridgeBounds;

private:
    FBfBattlefieldController& State;
};
