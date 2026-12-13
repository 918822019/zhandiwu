param([string]$RealDedi = "")
$ErrorActionPreference = 'Stop'
# 后面的路径都从脚本所在的目录开始计算，退出时恢复调用者的工作目录。

Push-Location $PSScriptRoot
try {
    $go = Get-Command go.exe -ErrorAction SilentlyContinue
    if ($go) { $go = $go.Source }
    elseif (Test-Path 'C:\Program Files\Go\bin\go.exe') {
        $go = 'C:\Program Files\Go\bin\go.exe'
    } else { throw 'Go 1.23+ is required.' }
    $version = & $go version
    if ($LASTEXITCODE -ne 0) { throw "Go version failed: $version" }
    # 旧版启动器优先选用本机缓存里最新的工具链，最低要求为 Go 1.23
    if ($version -match 'go1\.(\d+)' -and [int]$Matches[1] -lt 23) {
        $modCache = & $go env GOMODCACHE
        $cached = Get-ChildItem -LiteralPath (Join-Path $modCache 'golang.org') -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match '^toolchain@v0\.0\.1-go1\.(\d+)\.(\d+)\.windows-amd64$' -and [int]$Matches[1] -ge 23 } |
            Sort-Object { [version]($_.Name -replace '^.*-go', '' -replace '\.windows-amd64$', '') } -Descending |
            Select-Object -First 1
        if ($cached) {
            $go = Join-Path $cached.FullName 'bin\go.exe'
            $env:GOROOT = $cached.FullName
            $env:GOTOOLCHAIN = 'local'
        } else { $env:GOTOOLCHAIN = 'auto' }
    }
    # 平台和模拟房间都只用 Go 标准库，编译时关闭 CGO
    $env:CGO_ENABLED = '0'
    New-Item -ItemType Directory -Force bin | Out-Null
    # 只覆盖本轮的专用程序，保留正在运行的 platform_srv.exe
    $serverBin = 'bin/platform_srv_w11.exe'
    $roomBin = 'bin/test_room_w11.exe'
    & $go build -trimpath '-ldflags=-s -w' -o $serverBin ./cmd/platform_srv
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $go build -trimpath '-ldflags=-s -w' -o $roomBin ./cmd/test_room
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $go test ./...
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    # 默认用模拟房间跑完整流程。如需额外验证旧版独服，可传入 -RealDedi
    $testArgs = @('-B', 'tests/test_platform_m1.py', '--server-bin', $serverBin, '--room-bin', $roomBin)
    if ($RealDedi) { $testArgs += @('--real-dedi', $RealDedi) }
    & python @testArgs
    exit $LASTEXITCODE
} finally { Pop-Location }
