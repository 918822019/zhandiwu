#!/usr/bin/env python3
"""文档防腐败自动门禁与动态区块同步工具（scripts/check_docs.py）。

核心理念：
  靠人记忆去同步文档一定会腐败，必须把“文档是否还跟代码一致”变成可机器运行的测试。

本脚本提供 7 项自动化校验：
  1. 孤儿文档检查：全仓库所有正式 .md 必须挂载在 MkDocs 导航（nav）中，杜绝游离文档。
  2. 相对链接与僵尸路径检查：校验所有活跃文档的相对链接真实存在，拦截已淘汰旧路径。
  3. 跨端代码事实一致性：比对 C99 ABI 逐字节一致、DLL 导出数、HTTP 路由表、UE 零 .inl。
  4. 游戏内容与文档一致性：比对 cooked_sim_data 的地图/武器/模式/道具/技能与 README 记录。
  5. 中文注释零退化门禁：确保 0 个无中文注释源码文件、100% ≥25 行文件 ≥5 行中文注释。
  6. 自动生成统计表漂移检测：校验 AUTO-GEN 标记区块是否与真实源码统计完全一致。
  7. 可选联动（--build）：串联运行 `mkdocs build --strict` 校验全站锚点、图表与编译。

常用命令：
  python scripts/check_docs.py             # 快速防腐败检查（适合日常/CTest/Git pre-commit）
  python scripts/check_docs.py --fix       # 自动刷新文档中的 AUTO-GEN 动态统计区块
  python scripts/check_docs.py --build     # 跑完静态检查后再执行 mkdocs build --strict
"""

from __future__ import annotations

import argparse
import json
import os
import posixpath
import re
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, Iterable, List, Sequence, Set, Tuple

# 让脚本能直接导入同目录下的 mkdocs_hooks.py，共享 EXTERNAL_DOCS 映射表
SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from mkdocs_hooks import EXTERNAL_DOCS, FENCE_RE, TOKEN_RE  # noqa: E402

# 扫描全仓库文档时跳过的缓存/构建/非文档目录（顶层 archive/ 单独排除，保留 docs/archive/）
SKIP_REPO_DIRS = {
    ".git",
    ".idea",
    ".run",
    ".vs",
    "build",
    "dist",
    "out",
    "third_party",
    "Binaries",
    "Intermediate",
    "Saved",
    "DerivedDataCache",
    "__pycache__",
}

# 源码中文注释扫描范围（与中文注释覆盖清单保持一致）
CODE_SCAN_ROOTS = [
    "core",
    "shared",
    "apps",
    "platform",
    "ue_client/Source",
    "ue_client/Tools",
    "ue_client/Plugins",
    "tools",
    "tests",
    "scripts",
]
CODE_EXTS = {".h", ".hpp", ".c", ".cpp", ".cs", ".go", ".py"}
ZH_RE = re.compile(r"[\u4e00-\u9fff]")

# 活跃文档中严禁重新出现的已清理/废弃僵尸路径（历史归档 docs/archive/ 与维护说明自身例外）
FORBIDDEN_ZOMBIE_PATTERNS = [
    (re.compile(r"(?<![\w-])build_m[1345](?:_[a-d])?(?![\w-])"), "已废弃的根目录构建路径（应统一使用 build/ 或 out/build/...）"),
    (re.compile(r"\.\./autopilot/"), "已归档的旧路径（autopilot 已迁至 archive/autopilot/）"),
]
ZOMBIE_EXEMPT_DOCS = {
    "docs/04_文档维护与防腐败机制.md",
}

# AUTO-GEN 自动生成区块边界标记
COMMENT_SUMMARY_START = "<!-- AUTO-GEN:COMMENT-SUMMARY:START -->"
COMMENT_SUMMARY_END = "<!-- AUTO-GEN:COMMENT-SUMMARY:END -->"
REPO_FACTS_START = "<!-- AUTO-GEN:REPO-FACTS:START -->"
REPO_FACTS_END = "<!-- AUTO-GEN:REPO-FACTS:END -->"


@dataclass
class CheckReport:
    """汇总全部检查项的失败与提醒信息。"""

    errors: List[str] = field(default_factory=list)
    notes: List[str] = field(default_factory=list)
    updated_files: List[str] = field(default_factory=list)

    def fail(self, msg: str) -> None:
        self.errors.append(msg)

    def note(self, msg: str) -> None:
        self.notes.append(msg)


def _norm_rel(path: Path) -> str:
    return path.relative_to(REPO_ROOT).as_posix()


def _is_zh_comment_line(line: str, ext: str, in_block: bool) -> Tuple[bool, bool]:
    """按语言词法判断单行是否包含中文注释或 Python 中文文档字符串。"""
    s = line.strip()
    has_zh = bool(ZH_RE.search(line))
    if ext == ".py":
        if "#" in line and ZH_RE.search(line.split("#", 1)[1]):
            return True, in_block
        if '"""' in s or "'''" in s:
            quote = '"""' if '"""' in s else "'''"
            if s.count(quote) == 1:
                in_block = not in_block
            return has_zh, in_block
        if in_block:
            return has_zh, in_block
        return False, in_block

    if in_block:
        end_idx = line.find("*/")
        if end_idx != -1:
            return bool(ZH_RE.search(line[:end_idx])), False
        return has_zh, True
    if "/*" in line:
        start = line.find("/*")
        end = line.find("*/", start + 2)
        if end != -1:
            return bool(ZH_RE.search(line[start:end])), False
        return bool(ZH_RE.search(line[start:])), True
    if "//" in line:
        return bool(ZH_RE.search(line[line.find("//") :])), False
    return False, False


def collect_comment_stats():
    """扫描全库 8 个源码目录的中文注释覆盖情况，返回分目录汇总与未达标清单。"""
    by_top: Dict[str, List[int]] = {}
    zero_zh: List[Tuple[str, int]] = []
    low_zh: List[Tuple[str, int, int]] = []

    for root in CODE_SCAN_ROOTS:
        root_path = REPO_ROOT / root
        if not root_path.exists():
            continue
        top = root.split("/")[0]
        by_top.setdefault(top, [0, 0, 0, 0, 0])  # 文件数, 总行数, 中文注释行, 达标数, >=25行文件数
        for dirpath, dirnames, filenames in os.walk(root_path):
            dirnames[:] = sorted(d for d in dirnames if d not in SKIP_REPO_DIRS)
            for fn in sorted(filenames):
                ext = os.path.splitext(fn)[1].lower()
                if ext not in CODE_EXTS:
                    continue
                p = Path(dirpath) / fn
                rel = _norm_rel(p)
                lines = p.read_text(encoding="utf-8", errors="replace").splitlines()
                total = len(lines)
                zh_count = 0
                in_block = False
                for line in lines:
                    is_zh, in_block = _is_zh_comment_line(line, ext, in_block)
                    if is_zh:
                        zh_count += 1
                rec = by_top[top]
                rec[0] += 1
                rec[1] += total
                rec[2] += zh_count
                if total >= 25:
                    rec[4] += 1
                    if zh_count >= 5:
                        rec[3] += 1
                    else:
                        low_zh.append((rel, total, zh_count))
                if zh_count == 0:
                    zero_zh.append((rel, total))

    return by_top, zero_zh, low_zh


def collect_repo_facts(by_top: Dict[str, List[int]]) -> Dict[str, object]:
    """直接从源码、配置与烘焙产物中抽取客观工程事实，避免手写数字漂移。"""
    cooked = REPO_ROOT / "cooked_sim_data"
    maps_data = json.loads((cooked / "maps_manifest.json").read_text(encoding="utf-8"))
    weapons_data = json.loads((cooked / "weapons_catalog.json").read_text(encoding="utf-8"))
    modes_data = json.loads((cooked / "modes_catalog.json").read_text(encoding="utf-8"))
    gadgets_data = json.loads((cooked / "gadgets_catalog.json").read_text(encoding="utf-8"))
    perks_data = json.loads((cooked / "perks_catalog.json").read_text(encoding="utf-8"))
    factions_data = json.loads((cooked / "factions_catalog.json").read_text(encoding="utf-8"))

    # 解析 bf_core.def 的 sim_client_* 导出数
    def_lines = (REPO_ROOT / "core/bf_core.def").read_text(encoding="utf-8").splitlines()
    dll_exports = [l.strip() for l in def_lines if re.match(r"^\s*sim_client_\w+", l)]

    # 解析 Go 平台 api.go 中的全部 HTTP 路由
    api_text = (REPO_ROOT / "platform/internal/api/api.go").read_text(encoding="utf-8")
    http_routes = re.findall(r'HandleFunc\("([A-Z]+ /api/v1/[^"]+)"', api_text)

    # 统计 UE BfClient 下 .inl 文件数
    ue_inl_files = sorted(
        _norm_rel(p) for p in (REPO_ROOT / "ue_client/Source/BfClient").rglob("*.inl")
    )

    # 汇总源码与注释总数
    total_files = sum(v[0] for v in by_top.values())
    total_lines = sum(v[1] for v in by_top.values())
    total_zh = sum(v[2] for v in by_top.values())
    total_pass = sum(v[3] for v in by_top.values())
    total_ge25 = sum(v[4] for v in by_top.values())

    return {
        "maps": [m["map_id"] for m in maps_data.get("maps", [])],
        "weapons": [w["slug"] for w in weapons_data.get("weapons", [])],
        "modes": [m.get("id") or m.get("mode_id") for m in modes_data.get("modes", [])],
        "gadgets": [g["slug"] for g in gadgets_data.get("gadgets", [])],
        "perks": [p["slug"] for p in perks_data.get("perks", [])],
        "factions": len(factions_data.get("factions", [])),
        "dll_exports": dll_exports,
        "http_routes": http_routes,
        "ue_inl_files": ue_inl_files,
        "code_files": total_files,
        "code_lines": total_lines,
        "zh_lines": total_zh,
        "ge25_pass": total_pass,
        "ge25_total": total_ge25,
    }


def render_comment_summary_markdown(by_top: Dict[str, List[int]]) -> str:
    """生成 `docs/中文注释覆盖清单.md` 顶部的自动汇总表格 Markdown。"""
    order = ["apps", "core", "platform", "ue_client", "shared", "tools", "tests", "scripts"]
    tot = [0, 0, 0, 0, 0]
    rows = [
        "| 目录 | 源码文件 | 总行数 | 中文注释行 | 达标数 / 至少 25 行的文件数 |",
        "| --- | ---: | ---: | ---: | ---: |",
    ]
    for k in order:
        r = by_top.get(k, [0, 0, 0, 0, 0])
        for i in range(5):
            tot[i] += r[i]
        rows.append(f"| `{k}/` | {r[0]} | {r[1]} | {r[2]} | {r[3]} / {r[4]} |")
    pct = 100.0 * tot[3] / tot[4] if tot[4] else 100.0
    rows.append(f"| **合计** | {tot[0]} | {tot[1]} | {tot[2]} | **{tot[3]} / {tot[4]}（{pct:.0f}%）** |")
    return "\n".join(rows)


def render_repo_facts_markdown(facts: Dict[str, object]) -> str:
    """生成 `docs/04_文档维护与防腐败机制.md` 中的实时工程基线快照表。"""
    maps = facts["maps"]
    weapons = facts["weapons"]
    modes = facts["modes"]
    gadgets = facts["gadgets"]
    perks = facts["perks"]
    routes = facts["http_routes"]
    exports = facts["dll_exports"]
    rows = [
        "| 自动核验项 | 当前代码/数据真实值 | 数据来源（唯一事实源） |",
        "| --- | --- | --- |",
        f"| 实战地图 | **{len(maps)} 张**（`{'`, `'.join(maps)}`） | `cooked_sim_data/maps_manifest.json` |",
        f"| 主武器槽位 | **{len(weapons)} 把**（`0..{len(weapons)-1}`） | `cooked_sim_data/weapons_catalog.json` |",
        f"| 对局模式 / 阵营 | **{len(modes)} 种模式** / **{facts['factions']} 个阵营** | `cooked_sim_data/modes_catalog.json` |",
        f"| 战术道具 / 被动技能 | **{len(gadgets)} 件道具** / **{len(perks)} 项技能** | `gadgets_catalog.json` · `perks_catalog.json` |",
        f"| `bf_core.dll` 导出入口 | **{len(exports)} 个** `sim_client_*` C99 函数 | `core/bf_core.def` |",
        f"| Go 平台 HTTP 接口 | **{len(routes)} 条** `/api/v1/*` 路由 | `platform/internal/api/api.go` |",
        f"| UE `BfClient` 模块化 | **`.inl` 文件数 = {len(facts['ue_inl_files'])}** | `ue_client/Source/BfClient/` |",
        f"| 全库中文注释基线 | **{facts['code_files']} 个源码文件**（{facts['code_lines']} 行，{facts['zh_lines']} 行中文注释，≥25 行达标 **{facts['ge25_pass']}/{facts['ge25_total']}**） | `scripts/check_docs.py` 实时扫描 |",
    ]
    return "\n".join(rows)


def sync_or_verify_autogen_block(
    doc_rel: str, start_marker: str, end_marker: str, expected_body: str, fix: bool, report: CheckReport
) -> None:
    """校验文档中的 AUTO-GEN 区块是否最新；当 fix=True 时自动回写同步。"""
    doc_path = REPO_ROOT / doc_rel
    if not doc_path.is_file():
        report.fail(f"[自动区块] 找不到目标文档: {doc_rel}")
        return
    raw = doc_path.read_text(encoding="utf-8")
    if start_marker not in raw or end_marker not in raw:
        report.fail(f"[自动区块] {doc_rel} 缺少边界标记 {start_marker} / {end_marker}")
        return
    pattern = re.compile(
        re.escape(start_marker) + r"\r?\n[\s\S]*?\r?\n" + re.escape(end_marker)
    )
    newline = "\r\n" if "\r\n" in raw else "\n"
    replacement = f"{start_marker}{newline}{expected_body.replace(chr(10), newline)}{newline}{end_marker}"
    match = pattern.search(raw)
    if not match:
        report.fail(f"[自动区块] {doc_rel} 中的 {start_marker} 区块格式无法解析")
        return
    if match.group(0) == replacement:
        return
    if fix:
        updated = raw[: match.start()] + replacement + raw[match.end() :]
        doc_path.write_text(updated, encoding="utf-8", newline="")
        report.updated_files.append(doc_rel)
    else:
        report.fail(
            f"[统计漂移] {doc_rel} 中的 {start_marker} 区块已落后于最新源码，"
            f"请运行 `python scripts/check_docs.py --fix` 自动同步"
        )


def parse_mkdocs_nav_targets() -> Set[str]:
    """从 mkdocs.yml 的 nav: 区块提取所有已挂载的文档虚拟路径（不依赖 PyYAML 自定义标签）。"""
    text = (REPO_ROOT / "mkdocs.yml").read_text(encoding="utf-8")
    nav_idx = text.find("\nnav:")
    if nav_idx == -1:
        return set()
    nav_block = text[nav_idx:]
    # 提取 nav 中每行末尾的 `.md` 路径
    return set(re.findall(r":\s+([A-Za-z0-9_./\-\u4e00-\u9fff]+\.md)\s*$", nav_block, flags=re.MULTILINE))


def check_orphan_docs(report: CheckReport) -> List[str]:
    """检查全仓库正式 .md 是否全部纳入 MkDocs 导航，返回全部活跃文档列表。"""
    nav_targets = parse_mkdocs_nav_targets()
    all_repo_mds: List[str] = []

    for dirpath, dirnames, filenames in os.walk(REPO_ROOT):
        cur_rel = Path(dirpath).relative_to(REPO_ROOT).as_posix()
        dirnames[:] = sorted(
            d
            for d in dirnames
            if d not in SKIP_REPO_DIRS and not (cur_rel == "." and d == "archive")
        )
        for fn in sorted(filenames):
            if not fn.lower().endswith(".md"):
                continue
            p = Path(dirpath) / fn
            rel = _norm_rel(p)
            all_repo_mds.append(rel)

            if rel.startswith("docs/"):
                uri = rel[len("docs/") :]
                if uri not in nav_targets:
                    report.fail(
                        f"[孤儿文档] {rel} 未挂载到 mkdocs.yml 的 nav 导航栏，用户将无法从菜单看到它"
                    )
            else:
                mapped_uri = EXTERNAL_DOCS.get(rel)
                if not mapped_uri:
                    report.fail(
                        f"[孤儿文档] 子模块文档 {rel} 未登记在 scripts/mkdocs_hooks.py 的 EXTERNAL_DOCS 中"
                    )
                elif mapped_uri not in nav_targets:
                    report.fail(
                        f"[孤儿文档] 映射文档 {rel} -> {mapped_uri} 未加入 mkdocs.yml 的 nav 导航栏"
                    )

    # 反向检查：mkdocs.yml nav 里声明的文档必须真实存在（在 docs/ 或 EXTERNAL_DOCS 中）
    known_uris = {p[len("docs/") :] for p in all_repo_mds if p.startswith("docs/")} | set(EXTERNAL_DOCS.values())
    for uri in sorted(nav_targets):
        if uri not in known_uris:
            report.fail(f"[无效导航] mkdocs.yml 的 nav 中引用了不存在的文档: {uri}")

    return [p for p in all_repo_mds if not p.startswith("docs/archive/")]


def check_links_and_zombie_paths(active_docs: Sequence[str], report: CheckReport) -> None:
    """检查全部活跃文档中的相对路径是否真实存在，并拦截已清理的废弃目录名。"""
    for doc_rel in active_docs:
        text = (REPO_ROOT / doc_rel).read_text(encoding="utf-8", errors="replace")
        # 1. 屏蔽代码围栏后检查全部相对链接
        pos = 0
        non_fence_chunks = []
        for m in FENCE_RE.finditer(text):
            if pos < m.start():
                non_fence_chunks.append(text[pos : m.start()])
            pos = m.end()
        if pos < len(text):
            non_fence_chunks.append(text[pos:])

        doc_dir = posixpath.dirname(doc_rel)
        for chunk in non_fence_chunks:
            for tm in TOKEN_RE.finditer(chunk):
                raw_target = tm.group(2)
                if not raw_target or raw_target.startswith(("http://", "https://", "mailto:", "file://", "#")):
                    continue
                path_only = raw_target.split("#", 1)[0]
                if not path_only:
                    continue
                # docs/index.md 中可能直接写站内虚拟路径 modules/... 或 overview/...
                if doc_rel == "docs/index.md" and path_only in set(EXTERNAL_DOCS.values()):
                    continue
                resolved = posixpath.normpath(posixpath.join(doc_dir, path_only.replace("\\", "/"))).lstrip("/")
                if not (REPO_ROOT / resolved).exists():
                    report.fail(f"[死链] {doc_rel} 中的链接 `{raw_target}` 指向不存在的路径 `{resolved}`")

        # 2. 检查活跃文档是否混入了已废弃的旧构建/归档路径
        if doc_rel not in ZOMBIE_EXEMPT_DOCS:
            for pattern, reason in FORBIDDEN_ZOMBIE_PATTERNS:
                if pattern.search(text):
                    report.fail(f"[僵尸路径] {doc_rel} 仍包含 `{pattern.pattern}`：{reason}")


def check_cross_stack_facts(facts: Dict[str, object], report: CheckReport) -> None:
    """核对文档里的关键数字、路由、地图、武器、道具、技能和 ABI 约束是否与真实代码一致。"""
    # 1. ABI 头文件逐字节一致
    core_abi = (REPO_ROOT / "core/include/sim_ffi.h").read_bytes()
    ue_abi = (REPO_ROOT / "ue_client/Source/BfClient/Public/sim_ffi_c_abi.h").read_bytes()
    if core_abi != ue_abi:
        report.fail("[ABI 漂移] core/include/sim_ffi.h 与 ue_client/Source/BfClient/Public/sim_ffi_c_abi.h 不再逐字节一致")

    # 2. UE BfClient 保持 0 个 .inl 文件
    if facts["ue_inl_files"]:
        report.fail(f"[架构约束漂移] ue_client/Source/BfClient/ 出现 .inl 文件: {facts['ue_inl_files']}")

    # 3. 核对 README.md 是否包含全部真实地图、主武器、模式、道具、技能标识
    readme_text = (REPO_ROOT / "README.md").read_text(encoding="utf-8")
    for category, items in [
        ("地图", facts["maps"]),
        ("主武器", facts["weapons"]),
        ("模式", facts["modes"]),
        ("战术道具", facts["gadgets"]),
        ("被动技能", facts["perks"]),
    ]:
        for item in items:
            if item not in readme_text:
                report.fail(f"[内容文档漂移] README.md 未记录当前{category} `{item}`（来自 cooked_sim_data）")

    # 4. 核对 DLL 导出函数数量是否与 README / 01 描述一致
    export_count = len(facts["dll_exports"])
    if f"{export_count} 个 `sim_client_*`" not in readme_text:
        report.fail(f"[核心接口漂移] core/bf_core.def 当前有 {export_count} 个 sim_client_* 导出，但 README.md 描述未同步")

    # 5. 核对 Go 平台全部 HTTP 路由是否都记录在 platform/README.md 与 docs/03 中
    routes: List[str] = facts["http_routes"]  # type: ignore[assignment]
    for doc_rel in ("platform/README.md", "docs/03_构建运行调试与常见问题速查.md"):
        doc_text = (REPO_ROOT / doc_rel).read_text(encoding="utf-8")
        missing = []
        for r in routes:
            method, full_path = r.split(" ", 1)
            short_path = full_path.removeprefix("/api/v1")
            if full_path not in doc_text and f"{method} {short_path}" not in doc_text:
                missing.append(r)
        if missing:
            report.fail(f"[API 文档漂移] {doc_rel} 遗漏了 api.go 中的 {len(missing)} 条路由: {missing[:5]}")


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="检查项目文档是否与代码/配置保持同步，防止文档腐败。")
    parser.add_argument("--fix", action="store_true", help="自动刷新文档中的 AUTO-GEN 动态统计与工程基线区块")
    parser.add_argument("--build", action="store_true", help="静态检查通过后继续执行 `mkdocs build --strict`")
    args = parser.parse_args(argv)

    report = CheckReport()

    # 1. 全库中文注释扫描与零退化门禁
    by_top, zero_zh, low_zh = collect_comment_stats()
    if zero_zh:
        report.fail(f"[注释退化] 发现 {len(zero_zh)} 个零中文注释源码文件: {[p for p, _ in zero_zh[:10]]}")
    if low_zh:
        detail = ", ".join(f"{p}({z}行)" for p, _, z in low_zh[:10])
        report.fail(f"[注释退化] 发现 {len(low_zh)} 个 ≥25 行但中文注释不足 5 行的文件: {detail}")

    # 2. 提取实时工程事实，并校验/回写 AUTO-GEN 动态区块
    facts = collect_repo_facts(by_top)
    sync_or_verify_autogen_block(
        "docs/中文注释覆盖清单.md",
        COMMENT_SUMMARY_START,
        COMMENT_SUMMARY_END,
        render_comment_summary_markdown(by_top),
        args.fix,
        report,
    )
    if (REPO_ROOT / "docs/04_文档维护与防腐败机制.md").is_file():
        sync_or_verify_autogen_block(
            "docs/04_文档维护与防腐败机制.md",
            REPO_FACTS_START,
            REPO_FACTS_END,
            render_repo_facts_markdown(facts),
            args.fix,
            report,
        )

    # 3. 孤儿文档、死链、僵尸路径与跨端代码事实检查
    active_docs = check_orphan_docs(report)
    check_links_and_zombie_paths(active_docs, report)
    check_cross_stack_facts(facts, report)

    # 汇总输出
    if report.updated_files:
        print(f"AUTO-SYNC 已刷新以下文档的动态区块: {', '.join(report.updated_files)}")

    if report.errors:
        print(f"\nFAIL: 检测到 {len(report.errors)} 项文档腐败或漂移问题：", file=sys.stderr)
        for idx, err in enumerate(report.errors, 1):
            print(f"  {idx}. {err}", file=sys.stderr)
        return 1

    print(
        "PASS: 文档防腐败门禁全部通过 | "
        f"活跃文档={len(active_docs)} | "
        f"源码文件={facts['code_files']}（注释达标 {facts['ge25_pass']}/{facts['ge25_total']}）| "
        f"地图={len(facts['maps'])} 武器={len(facts['weapons'])} "
        f"DLL导出={len(facts['dll_exports'])} HTTP路由={len(facts['http_routes'])}"
    )

    # 4. 如指定 --build，串联执行 MkDocs 严格构建校验全站锚点与渲染
    if args.build:
        print("正在执行 mkdocs build --strict ...")
        proc = subprocess.run(["mkdocs", "build", "--strict"], cwd=REPO_ROOT)
        if proc.returncode != 0:
            print("FAIL: mkdocs build --strict 未通过", file=sys.stderr)
            return proc.returncode
        print("PASS: mkdocs build --strict 零警告通过 -> out/site/")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
