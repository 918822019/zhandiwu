<#
.SYNOPSIS
    一键启动本项目 MkDocs 本地文档预览、执行文档防腐败检查或严格构建。
.EXAMPLE
    .\scripts\serve_docs.ps1             # 启动本地热重载预览 http://127.0.0.1:8000
    .\scripts\serve_docs.ps1 -Port 8088  # 指定端口预览
    .\scripts\serve_docs.ps1 -Fix        # 自动刷新文档中的 AUTO-GEN 动态区块并检查
    .\scripts\serve_docs.ps1 -Check      # 运行完整文档防腐败门禁 + mkdocs build --strict
    .\scripts\serve_docs.ps1 -BuildOnly  # 仅执行 mkdocs build --strict -> out/site
#>
param(
    [int]$Port = 8000,
    [switch]$Fix,
    [switch]$Check,
    [switch]$BuildOnly
)

$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
Push-Location $repoRoot
try {
    if ($Fix) {
        Write-Host "正在同步文档动态统计区块并执行防腐败检查..." -ForegroundColor Cyan
        python -B scripts/check_docs.py --fix
        exit $LASTEXITCODE
    }
    if ($Check) {
        Write-Host "正在执行完整文档防腐败门禁 + MkDocs 严格构建..." -ForegroundColor Cyan
        python -B scripts/check_docs.py --build
        exit $LASTEXITCODE
    }
    if ($BuildOnly) {
        Write-Host "正在执行严格构建 -> out/site ..." -ForegroundColor Cyan
        mkdocs build --strict
        exit $LASTEXITCODE
    }
    Write-Host "正在启动 MkDocs 文档站: http://127.0.0.1:$Port （按 Ctrl+C 停止）" -ForegroundColor Cyan
    mkdocs serve -a "127.0.0.1:$Port"
} finally {
    Pop-Location
}
