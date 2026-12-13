<#
.SYNOPSIS
    安装 Git pre-commit 文档防腐败钩子。每次 git commit 前自动运行 scripts/check_docs.py，
    拦截死链、孤儿文档、接口/内容漂移与中文注释退化。
.EXAMPLE
    .\scripts\install_git_hooks.ps1
#>
$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
$gitDir = Join-Path $repoRoot '.git'

if (-not (Test-Path $gitDir)) {
    Write-Warning "当前目录尚未初始化 Git 仓库（未找到 .git/）。请先执行 `git init` 后再运行本脚本安装 pre-commit 钩子。"
    exit 1
}

$hooksDir = Join-Path $gitDir 'hooks'
New-Item -ItemType Directory -Force $hooksDir | Out-Null
$hookPath = Join-Path $hooksDir 'pre-commit'

$hookContent = @'
#!/usr/bin/env sh
# 由 scripts/install_git_hooks.ps1 自动安装：提交前拦截文档腐败与中文注释退化
echo "[pre-commit] Running docs freshness & comment coverage gate..."
python -B scripts/check_docs.py
status=$?
if [ $status -ne 0 ]; then
    echo ""
    echo "[pre-commit] 检测到文档或注释未同步！若是动态统计表漂移，可运行："
    echo "    python -B scripts/check_docs.py --fix"
    echo "修复后重新 git add 并提交。"
    exit $status
fi
'@

# 使用 UTF-8 无 BOM + LF 换行写入，保证 Git Bash / sh 直接可执行
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllText($hookPath, ($hookContent -replace "`r`n", "`n"), $utf8NoBom)
Write-Host "已成功安装 Git pre-commit 钩子: $hookPath" -ForegroundColor Green
