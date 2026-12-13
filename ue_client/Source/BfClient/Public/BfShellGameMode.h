#pragma once

#include "CoreMinimal.h"
#include "GameFramework/GameModeBase.h"
#include "BfShellGameMode.generated.h"

// GameMode 定义关卡使用哪些 UE 类。本项目在它的 InitGame 中补齐出生点和渲染导演，实际对局规则留在原生核心。
// UCLASS 和 GENERATED_BODY 让 UE 的头文件工具生成类型信息，引擎因此可以按配置里的类名创建对象。
UCLASS()
class BFCLIENT_API ABfShellGameMode : public AGameModeBase
{
    GENERATED_BODY()
public:
    ABfShellGameMode();
    // 关卡初始化时由引擎传入地图名、启动选项及错误输出。实现先调用父类，再补齐缺少的出生点和导演。
    void InitGame(const FString& MapName, const FString& Options, FString& ErrorMessage) override;
};
