// 这里负责准备关卡开局时用到的角色、界面和场景对象。对局规则由模拟核心处理。
#include "BfShellGameMode.h"
#include "BfFirstPersonPawn.h"
#include "BfRenderDirectorActor.h"
#include "BfTacticalHUD.h"
#include "Engine/World.h"
#include "GameFramework/PlayerStart.h"
#include "Kismet/GameplayStatics.h"

// GameMode 是关卡的开局规则。构造时指定默认角色和界面类型，InitGame 再检查场景中还缺哪些对象。
ABfShellGameMode::ABfShellGameMode()
{
    // Pawn 是玩家控制器可以接管的场景对象，HUD 是叠在画面上的二维界面。这里指定类型，后续由引擎创建实例。
    DefaultPawnClass = ABfFirstPersonPawn::StaticClass();
    HUDClass = ABfTacticalHUD::StaticClass();
}

// 先让引擎处理地图和启动选项，再分别检查出生点和渲染导演。比如关卡已有出生点，就可以只补缺少的导演。
void ABfShellGameMode::InitGame(const FString& MapName, const FString& Options, FString& ErrorMessage)
{
    Super::InitGame(MapName, Options, ErrorMessage);
    // 从默认 Entry 空关卡启动时，PlayerStart 提供初始变换，Director 在 BeginPlay 加载地图和核心。先查再建允许自定义关卡预先放置对象。
    // Actor 是能放进关卡的对象。生成两个导演会让同一关卡重复驱动模拟，所以已有导演时直接沿用。
    if (!UGameplayStatics::GetActorOfClass(this, APlayerStart::StaticClass()))
        GetWorld()->SpawnActor<APlayerStart>(FVector(-2500, -2200, 110), FRotator(0, 41.35f, 0));
    if (!UGameplayStatics::GetActorOfClass(this, ABfRenderDirectorActor::StaticClass()))
        GetWorld()->SpawnActor<ABfRenderDirectorActor>();
}
