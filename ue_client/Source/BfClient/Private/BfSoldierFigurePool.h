#pragma once

#include "CoreMinimal.h"
#include "UObject/WeakObjectPtr.h"
#include "sim_ffi_c_abi.h"

class AActor;
class UBfSoldierAnimInstance;
class UMaterialInstanceDynamic;
class UMaterialInterface;
class USceneComponent;
class UStaticMesh;
class UStaticMeshComponent;
namespace bf::shell { struct BfFrame; }

// 每个玩家槽位保留一套外观。换局只隐藏角色，下一局可直接复用已经创建的组件。
class FBfSoldierFigurePool
{
public:
    // 网格和底材都由导演的 UPROPERTY 保管。这里只在创建新角色的这一帧借用它们。
    struct FAssets
    {
        UStaticMesh* CubeMesh;
        UStaticMesh* CylinderMesh;
        UStaticMesh* SphereMesh;
        UMaterialInterface* SurfaceMaterial;
    };

    FBfSoldierFigurePool(AActor& InOwner, TArray<TObjectPtr<UMaterialInstanceDynamic>>& InPaint,
                         TObjectPtr<UMaterialInterface>& InFadeSurface);
    void BindSoldierAnimation(int32 Slot, UBfSoldierAnimInstance* Instance);
    void ResetPresentation();
    void UpdateFigures(const bf::shell::BfFrame& Frame, int32 LocalSlot, const FAssets& Assets);

private:
    void MakeFigure(int32 Slot, const FAssets& Assets);

    // 所有关节和模型都注册为宿主的组件。每个零件还记着原材质，淡出结束时才能换回来。
    struct FFigure
    {
        TArray<TPair<UStaticMeshComponent*, UMaterialInterface*>> Parts;
        UMaterialInstanceDynamic* Fade{};
        bool bFading = false;
        USceneComponent* Pivot{};
        UMaterialInstanceDynamic* Fabric{};
        USceneComponent* Chest{};
        USceneComponent* Neck{};
        USceneComponent* Shoulders{}; // 双手和道具共用肩轴，抬手时两者不会分离。
        float FallSeconds = 0.f;
        FQuat Standing = FQuat::Identity; // 记住阵亡前最后一次有效朝向。
        USceneComponent* Legs[2]{};
        USceneComponent* Knees[2]{};
        USceneComponent* Boots[2]{};
        uint8 Health{};
        bool bVisible{}, bFlashing{};
        float FlashUntil{}, Phase{}, Stride{}, Crouch{}, Recoil{};
        FVector Travel = FVector::ForwardVector;
        FVector LastPos = FVector::ZeroVector;
    };

    AActor& Owner;
    // 这两个引用直接指向宿主的 UPROPERTY。即使角色暂时换成半透明材质，原材质也不会被回收。
    TArray<TObjectPtr<UMaterialInstanceDynamic>>& FigurePaint;
    TObjectPtr<UMaterialInterface>& FadeSurface;
    FFigure Figures[SIM_MAX_PLAYERS]{};
    TWeakObjectPtr<UBfSoldierAnimInstance> AnimInstances[SIM_MAX_PLAYERS];
};
