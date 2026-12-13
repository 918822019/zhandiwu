using UnrealBuildTool;
using System.IO;

// 本编辑器模块需要读取 UE 的原始网格和动画资源，同时复用 tools/baker 的编码器；因此单独列出编辑器依赖，并允许共享代码抛出异常。
public class BfBaker : ModuleRules
{
    public BfBaker(ReadOnlyTargetRules Target) : base(Target)
    {
        // “烘焙”就是提前把编辑器里的资源转换成模拟核心能直接读取的数据文件。
        // 这里设置的是独立的 BfBaker 插件，预编译头和异常选项不会传给游戏模块 BfClient。
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        CppStandard = CppStandardVersion.Cpp20;
        bEnableExceptions = true;
        bUseUnity = false;
        PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine" });
        // UnrealEd 用于打开编辑器关卡，MeshDescription 和 StaticMeshDescription 用于读取可编辑的顶点和三角面。将这些依赖限制在插件内部。
        PrivateDependencyModuleNames.AddRange(new string[] {
            "UnrealEd", "MeshDescription", "StaticMeshDescription"
        });
        string Baker = Path.GetFullPath(Path.Combine(ModuleDirectory, "../../../../../tools/baker"));
        string Shared = Path.GetFullPath(Path.Combine(ModuleDirectory, "../../../../../shared/include"));
        PrivateIncludePaths.Add(Baker);
        PrivateIncludePaths.Add(Shared);
        // 共享格式头定义了文件头和校验规则，变动后也需要重新构建插件。
        ExternalDependencies.Add(Path.Combine(Shared, "bf_format", "crc64.hpp"));
        ExternalDependencies.Add(Path.Combine(Shared, "bf_format", "smap_format.hpp"));
        ExternalDependencies.Add(Path.Combine(Shared, "bf_format", "swep_format.hpp"));
        // PrivateIncludePaths 只告诉编译器去哪里找头文件。实际的编码器实现由 BfBakerShared.cpp 引入。
        // 共享实现位于插件目录外。把这些文件显式列入构建依赖，修改编码规则后构建工具才能发现需要重新编译。
        foreach (string Name in new string[] {
            "baker_math_convert", "building_support_solver", "binary_writer",
            "simmap_writer", "simanim_writer"
        })
        {
            ExternalDependencies.Add(Path.Combine(Baker, Name + ".hpp"));
            ExternalDependencies.Add(Path.Combine(Baker, Name + ".cpp"));
        }
    }
}
