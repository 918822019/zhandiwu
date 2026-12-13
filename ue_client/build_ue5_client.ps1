# 这是客户端的两阶段构建入口。先用 CMake 编译独立模拟核心，再交给 UE 构建工具编译画面与输入模块。
[CmdletBinding()]
param(
    [string] $EngineRoot = $(if ($env:UE_5_8_ROOT) { $env:UE_5_8_ROOT } else { 'E:\UE_5.8' }),
    [ValidateSet('BfClient', 'BfClientEditor')] [string] $Target = 'BfClientEditor',
    [ValidateSet('Development', 'Shipping', 'DebugGame')] [string] $Configuration = 'Development',
    [switch] $LaunchEditor
)
$ErrorActionPreference = 'Stop'
# 脚本会读取引擎目录中的版本文件，检查工程所用的 UE 5.8.4。可通过 -EngineRoot 指定本机安装位置。
$version = Get-Content -LiteralPath (Join-Path $EngineRoot 'Engine\Build\Build.version') -Raw | ConvertFrom-Json
if ($version.MajorVersion -ne 5 -or $version.MinorVersion -ne 8 -or $version.PatchVersion -ne 4) {
    throw "Expected UE 5.8.4 at $EngineRoot"
}
if ($Target -eq 'BfClientEditor' -and $Configuration -eq 'Shipping') { throw 'Shipping requires -Target BfClient.' }
$repo = Split-Path -Parent $PSScriptRoot
$buildDir = Join-Path $repo 'build'
# The native workspace uses a single-config generator with runtime DLLs in build/.
# Use the configured compiler's own directory so a desktop launch also finds MinGW.
$cache = Join-Path $buildDir 'CMakeCache.txt'
# 第一次运行时创建原生 Ninja Release 构建目录，已有缓存时沿用其中的生成器和工具链。这里的原生配置与传给 UE 的 -Configuration 属于两个构建阶段。
if (-not (Test-Path -LiteralPath $cache)) {
    & cmake -S $repo -B $buildDir -G Ninja -DCMAKE_BUILD_TYPE=Release
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
}
# 从已有 CMake 缓存取得 C++ 编译器目录，加到本进程的搜索路径，后续构建步骤便能找到该工具链的程序或运行库。
$entry = Select-String -LiteralPath $cache -Pattern '^CMAKE_CXX_COMPILER:[^=]+=(.+)$' | Select-Object -First 1
if ($entry) { $env:PATH = (Split-Path -Parent $entry.Matches[0].Groups[1].Value) + ';' + $env:PATH }
# 先得到 build 下的 bf_core.dll。接下来 UE 的 BfClient.Build.cs 会登记 DLL 和仓库里的 cooked_sim_data 文件，保留资源目录结构，让核心能用普通文件路径打开它们。
& cmake --build $buildDir --target bf_core
if ($LASTEXITCODE) { exit $LASTEXITCODE }
# Optional project-local MSVC tools. UBT also discovers normal VS installations.
# 若项目另备有 MSVC 工具目录，就将其交给 UE 构建工具发现。此项仅在对应目录存在时生效，不会替换系统安装的编译器。
$localSDK = Join-Path $buildDir 'ue58-tools'
if (Test-Path -LiteralPath (Join-Path $localSDK 'HostWin64\Win64\VS2022')) {
    $env:UE_SDKS_ROOT = $localSDK
}
$project = Join-Path $PSScriptRoot 'BfClient.uproject'
# Build.bat 根据目标选择游戏或编辑器模块，-WaitMutex 会等待 UE 的构建互斥锁。上一阶段的原生核心作为运行时依赖被部署。
& (Join-Path $EngineRoot 'Engine\Build\BatchFiles\Build.bat') $Target Win64 $Configuration "-Project=$project" -WaitMutex -NoHotReloadFromIDE
if ($LASTEXITCODE) { exit $LASTEXITCODE }
# 默认只构建。显式传入 -LaunchEditor 且构建的是编辑器目标时，才用当前工程启动编辑器。
if ($LaunchEditor) {
    if ($Target -ne 'BfClientEditor') { throw '-LaunchEditor requires -Target BfClientEditor.' }
    $editorArgs = @("`"$project`"")
    if ($Configuration -eq 'DebugGame') { $editorArgs += '-debug' }
    Start-Process -FilePath (Join-Path $EngineRoot 'Engine\Binaries\Win64\UnrealEditor.exe') -ArgumentList $editorArgs
}
