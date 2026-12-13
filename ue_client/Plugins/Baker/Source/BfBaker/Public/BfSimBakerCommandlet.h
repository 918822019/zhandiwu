#pragma once

#include "CoreMinimal.h"
#include "Commandlets/Commandlet.h"
#include "BfSimBakerCommandlet.generated.h"

// Commandlet 是由 UE 编辑器命令行调用的一项离线任务。Main 读取关卡和动作资源，生成不依赖编辑器即可加载的模拟数据。
UCLASS()
class BFBAKER_API UBfSimBakerCommandlet : public UCommandlet
{
    GENERATED_BODY()
public:
    UBfSimBakerCommandlet();
    // Params 是引擎交给任务的命令行参数串，里面的地图与动作填 UE 资产路径，Out 指定导出文件的磁盘目录。
    virtual int32 Main(const FString& Params) override;
};
