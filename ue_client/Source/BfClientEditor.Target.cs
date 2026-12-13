using UnrealBuildTool;
using System.Collections.Generic;

// Editor 目标供编辑器加载同一套游戏模块，也支持仅在编辑器中运行的工具。普通游戏目标在旁边的 BfClient.Target.cs。
public class BfClientEditorTarget : TargetRules
{
    public BfClientEditorTarget(TargetInfo Target) : base(Target)
    {
        Type = TargetType.Editor;
        DefaultBuildSettings = BuildSettingsVersion.Latest;
        IncludeOrderVersion = EngineIncludeOrderVersion.Unreal5_8;
        bUseStaticCRT = false;
        bDebugBuildsActuallyUseDebugCRT = false;
        // 让编辑器加载同一个游戏模块；该模块按本目标的 bBuildEditor 启用编辑器依赖，所以能在 PIE 里执行项目测试。
        ExtraModuleNames.Add("BfClient");
    }
}
