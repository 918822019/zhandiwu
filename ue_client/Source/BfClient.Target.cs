using UnrealBuildTool;
using System.Collections.Generic;

// UBT（Unreal Build Tool）读取本目标来编译可独立启动的游戏。具体依赖和资源部署规则在 BfClient.Build.cs。
public class BfClientTarget : TargetRules
{
    public BfClientTarget(TargetInfo Target) : base(Target)
    {
        Type = TargetType.Game;
        DefaultBuildSettings = BuildSettingsVersion.Latest;
        IncludeOrderVersion = EngineIncludeOrderVersion.Unreal5_8;
        bUseStaticCRT = false;
        bDebugBuildsActuallyUseDebugCRT = false;
        // 将 BfClient 列为游戏可执行目标的模块，后续由模块的 Build.cs 声明原生 DLL 与数据部署位置。
        ExtraModuleNames.Add("BfClient");
    }
}
