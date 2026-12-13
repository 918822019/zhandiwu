#pragma once

#include "CoreMinimal.h"

// 注册表只描述第一人称的画面和声音。相同外观可供多个目录编号共用。
namespace BfWeaponRegistry
{
    // 图形和表面分开记录。换一个颜色，不需要再创建一种网格。
    enum class EShape : uint8 { Block, Shell, Barrel, Stock, ForeEnd, Tube };
    enum EFinish : uint8 { Steel, Edge, Walnut, Leather, Cloth, Brass, Black, Bright, Grain, Welt, Webbing, Dial, FinishCount };

    struct FPart
    {
        EShape Shape;
        EFinish Finish;
        FVector Offset, Size;
        FRotator Rotation;
        bool bExchange; // 为真时跟着左手的换装动画一起移动。
    };

    struct FVisual
    {
        const TCHAR* Archetype;
        // 前四个点相对于道具原点，开镜位置相对于相机。它们只控制画面。
        FVector LeftGrip, RightGrip, ReloadTarget, MuzzleOffset, AdsOffset;
        bool bScoped = false;
        // 第一人称模型的后坐幅度，以默认步枪为 1。只影响动画和准星。
        float KickScale = 1.f;
        TArray<FPart> Parts;

        void Add(EShape Shape, EFinish Finish, FVector Offset, FVector Size,
                 FRotator Rotation = FRotator::ZeroRotator, bool bExchange = false)
        {
            Parts.Add(FPart{Shape, Finish, Offset, Size, Rotation, bExchange});
        }
    };

    // 每次音效事件只复制这几个数。音频线程不用查目录或访问 UE 对象。
    struct FAudio
    {
        float Pitch = 1.f;
        float Filter = 1.f;  // 越小，高频越弱。
        float Decay = 0.f;   // 额外衰减，越大，尾音越短。
        float Reverb = 1.f;  // 送给回声通道的比例。
    };

    const TArray<FVisual>& Visuals();
    int32 VisualIndex(int32 WeaponId);
    FAudio AudioFor(int32 WeaponId);
}
