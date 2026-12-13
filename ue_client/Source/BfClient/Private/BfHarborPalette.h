#pragma once

// ============================================================================
// 文件导读：鹿特丹港区布景用的材质实例池与街景道具缓存（FBfHarborPalette）
// ----------------------------------------------------------------------------
// 小白理解：鹿特丹地图的红砖、水泥、石桥、玻璃、铁艺与运河水面都是靠 UE 实例化
//   网格（ISM）批量绘制的。本结构体在建图期间集中管理这些 ISM 槽位与外部道具缓存，
//   用固定随机种子保证每次进入鹿特丹看到的街景道具位置完全一致。
// ============================================================================

#include "CoreMinimal.h"
#include "Math/RandomStream.h"

struct FBfBattlefieldBuilder;
class UInstancedStaticMeshComponent;
class UMaterialInstanceDynamic;
class UStaticMesh;

// 港区的材质组和道具缓存只在布景期间使用，离开函数后由地图组件继续引用所需资源。
struct FBfHarborPalette
{
    explicit FBfHarborPalette(FBfBattlefieldBuilder& InScene) : Scene(InScene) {}
    bool Initialize();                                                                // 加载港区材质并创建各类实例化网格组件
    void Prop(const TCHAR* Source, FVector GroundPoint, double YawAngle, double Scale = 1.); // 在地面指定坐标摆放街景道具（如水泥袋、木箱）

    FRandomStream Rnd{410725}; // 固定随机种子，每次建图碎砖和门窗装饰都不会乱变位置。
    int32 NumProps = 0;        // 已成功摆放的道具实例总数（用于验收统计）
    UMaterialInstanceDynamic* WaterMI = nullptr; // 运河水面动态材质（随光照更新波光）
    // 各类建筑与路面材质对应的实例化静态网格组件（一次 DrawCall 绘制大量同类方块）
    UInstancedStaticMeshComponent *Brick{}, *DarkBrick{}, *Pale{}, *Slate{}, *Concrete{};
    UInstancedStaticMeshComponent *Road{}, *BridgeStone{}, *Roof{}, *Timber{}, *Oxide{};
    UInstancedStaticMeshComponent *Iron{}, *Pane{}, *Stripe{}, *Zinc{}, *WarmGlass{}, *Water{};

private:
    FBfBattlefieldBuilder& Scene;
    TMap<FString, UStaticMesh*> PropCache; // 按资产路径缓存已加载的街景道具静态网格
};
