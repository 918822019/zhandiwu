#pragma once

#include "CoreMinimal.h"

class UStaticMesh;

namespace BfTailoring
{
    // 手臂、角色和场景布景都可以用这里的网格，第一次生成后由多个实例共用。
    // 每个模板按 100 厘米的基准长度制作，调用方再按各自需要缩放、旋转和摆放。
    enum class EPattern : uint8
    {
        Chamfer, Stock, ForeEnd, Casing, Ribbed, Glove, Digit, Sleeve, Cuff,
        Jacket, Thigh, Shin, Boot, Helmet, Head, Sandbag, Count
    };
    UStaticMesh* Mesh(EPattern Pattern);

    // 反向运动学（IK）用手的位置反推肘的位置，腿也可以用同一算法。
    // Root 是肩或髋，Goal 是手或脚，Pole 指明关节往哪边弯。三者要使用同一坐标系。
    inline FVector Joint(const FVector& Root, const FVector& Goal, const FVector& Pole,
                         const double Upper, const double Lower)
    {
        const FVector Axis = (Goal - Root).GetSafeNormal(UE_SMALL_NUMBER, FVector::ForwardVector);
        // 将距离限制在两段骨骼够得着的范围内，给完全伸直或折叠的情况留一点余量。
        const double Length = FMath::Clamp(FVector::Distance(Goal, Root),
                                            FMath::Abs(Upper - Lower) + .001, Upper + Lower - .001);
        const double Run = (Upper * Upper - Lower * Lower + Length * Length) / (2. * Length);
        const double Rise = FMath::Sqrt(FMath::Max(0., Upper * Upper - Run * Run));
        const FVector Bend = (Pole - Axis * FVector::DotProduct(Pole, Axis)).GetSafeNormal();
        return Root + Axis * Run + Bend * Rise;
    }
}
