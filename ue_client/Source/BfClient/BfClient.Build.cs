using UnrealBuildTool;
using System.IO;

// 此文件由 UE 构建工具运行，描述如何编译客户端模块、寻找依赖，以及哪些外部文件需要随游戏部署。
public class BfClient : ModuleRules
{
    public BfClient(ReadOnlyTargetRules Target) : base(Target)
    {
        CppStandard = CppStandardVersion.Cpp20;
        // 客户端关闭 C++ 异常和运行时类型识别。桥接调用通过返回值报告失败，UE 对象用 Cast 检查类型。
        bEnableExceptions = false;
        bUseRTTI = false;
        // Unity 构建会把多个 .cpp 合并编译；这里单独编译普通 C++ 桥接层，避免自动带入引擎预编译头。
        // PCH 是多份源文件共用的预编译头。关闭后，每个文件必须自己包含所需头文件。
        // 这样单独用 MSVC 测试桥接层时，也不会缺少平时由引擎悄悄带入的声明。
        PCHUsage = PCHUsageMode.NoPCHs;
        bUseUnity = false;
        PublicDependencyModuleNames.AddRange(new[] { "Core", "CoreUObject", "Engine", "InputCore" });
        var repo = Path.GetFullPath(Path.Combine(ModuleDirectory, "../../.."));
        // 只给客户端内部代码提供地图读取器。对外的 C 接口不需要包含这些 C++ 头文件。
        var shared = Path.Combine(repo, "shared", "include");
        PrivateIncludePaths.Add(shared);
        ExternalDependencies.Add(Path.Combine(shared, "bf_format", "smap_format.hpp"));
        ExternalDependencies.Add(Path.Combine(shared, "bf_format", "crc64.hpp"));
        const string runtime = "$(ProjectDir)/Binaries/Win64/";
        var native = Path.Combine(repo, "build");
        // Binaries/Win64 保存 UE 运行时可读取的原生 DLL；如果还需要 MinGW 的运行库，下面也会登记复制。
        // 参数顺序为目标位置、已有文件。这里读取主构建的产物，客户端本身不负责编译模拟核心。
        RuntimeDependencies.Add(runtime + "bf_core.dll", Path.Combine(native, "bf_core.dll"));
        foreach (var dll in new[] { "libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll" })
            if (File.Exists(Path.Combine(native, dll)))
                RuntimeDependencies.Add(runtime + dll, Path.Combine(native, dll));
        // NonUFS 让烘焙文件以磁盘文件存在，核心使用普通文件路径即可读取，无须理解 UE 的资源包格式。
        foreach (var asset in Directory.GetFiles(Path.Combine(repo, "cooked_sim_data"), "*", SearchOption.AllDirectories)) {
            var relative = Path.GetRelativePath(repo, asset).Replace('\\','/');
            RuntimeDependencies.Add(runtime + relative, asset, StagedFileType.NonUFS);
        }
        // 编辑器自动化用到 UnrealEd，只有编辑器目标才链接它；下面的 Slate 和 RenderCore 则用于实际游戏 HUD 的字体测量与画布绘制。
        if (Target.bBuildEditor) PrivateDependencyModuleNames.Add("UnrealEd");
        PrivateDependencyModuleNames.AddRange(new[] { "Niagara", "MetasoundEngine", "SlateCore", "Slate", "RenderCore",
                                                      "MeshDescription", "StaticMeshDescription", "AudioExtensions",
                                                      "HTTP", "Json", "JsonUtilities", "UMG" });
    }
}
