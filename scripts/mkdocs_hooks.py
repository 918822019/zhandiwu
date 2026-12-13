"""MkDocs 文档站构建钩子：实现全仓库多模块文档聚合、跨模块链接重写与网页源码预览。

设计目标（单一事实来源 + 零目录污染）：
  1. 散落在根目录与各子模块中的 Markdown 手册（如 core/architecture.md、platform/README.md 等）
     保持在原位置不复制，由本钩子在内存中动态挂载到 MkDocs 导航路由下，避免两份文档不同步。
  2. 文档中指向其他 .md 的相对链接，自动重写为 MkDocs 站内页面相对路径（完整保留 # 锚点）。
  3. 文档中指向真实源码/配置文件（.cpp/.hpp/.go/.py/.json 等）或目录的相对链接，
     自动在内存中按需生成带语法高亮和行号的只读网页预览页（search: exclude: true，不干扰搜索），
     让纯小白在浏览器看架构文档时点一下就能直接读带中文注释的源码。
"""

from __future__ import annotations

import os
import posixpath
import re
from pathlib import Path
from typing import Dict, Set, Tuple

from mkdocs.structure.files import File, Files

# 仓库根目录（scripts/mkdocs_hooks.py 的上一级目录）
REPO_ROOT = Path(__file__).resolve().parent.parent

# 仓库中散落在 docs/ 之外的原生文档 -> MkDocs 站内虚拟路径（相对 docs_dir）
EXTERNAL_DOCS: Dict[str, str] = {
    "README.md": "overview/readme.md",
    "core/architecture.md": "modules/core_architecture.md",
    "apps/viewer/viewer_guide.zh-CN.md": "modules/viewer_guide.md",
    "platform/guide_zh.md": "modules/platform_guide.md",
    "platform/README.md": "modules/platform_readme.md",
    "ue_client/README.md": "modules/ue_client_readme.md",
    "ue_client/UI_Verification.md": "modules/ue_ui_verification.md",
    "ue_client/ArtSource/Harbor/README.md": "modules/ue_harbor_art.md",
    "ue_client/Plugins/Baker/README.md": "modules/ue_baker_plugin.md",
    "content/schema.md": "modules/content_schema.md",
    "tools/baker/README.md": "modules/baker_readme.md",
}

# 按后缀映射 Pygments 语法高亮语言
LANG_BY_EXT: Dict[str, str] = {
    ".c": "c",
    ".h": "c",
    ".cpp": "cpp",
    ".hpp": "cpp",
    ".cc": "cpp",
    ".cxx": "cpp",
    ".inl": "cpp",
    ".cs": "csharp",
    ".go": "go",
    ".py": "python",
    ".ps1": "powershell",
    ".sh": "bash",
    ".json": "json",
    ".yml": "yaml",
    ".yaml": "yaml",
    ".xml": "xml",
    ".ini": "ini",
    ".md": "markdown",
    ".cmake": "cmake",
    ".def": "text",
    ".mod": "text",
    ".scene": "text",
    ".uproject": "json",
    ".uplugin": "json",
    ".txt": "text",
}

# 联合词法正则：
#   分支 1：匹配 Markdown 链接 [label](target)，允许 label 内含行内反引号（如 [`SimWorld`](...)），排除图片 ![...]
#   分支 2：匹配普通行内代码 `...`（跳过真正写在代码里的示例链接，如 `[a](b)`）
TOKEN_RE = re.compile(r"(?<!!)\[((?:`[^`\n]+`|[^\]\n])+)\]\(([^)\s]+)\)|`[^`\n]+`")
# 匹配围栏代码块（```...``` 或 ~~~...~~~），避免重写代码块中的内容
FENCE_RE = re.compile(r"(`{3,}|~{3,})[^\n]*\n[\s\S]*?\n\1[ \t]*(?=\n|$)")

# 每次构建的映射缓存
_REPO_TO_URI: Dict[str, str] = {}
_URI_TO_REPO: Dict[str, str] = {}
_SRC_URI_MAP: Dict[str, str] = {}
_DIR_URI_MAP: Dict[str, str] = {}


def _norm_repo_rel(path_str: str) -> str:
    """将路径规范化为以 '/' 分隔且无前导 './' 的仓库相对路径。"""
    norm = posixpath.normpath(path_str.replace("\\", "/"))
    if norm == ".":
        return ""
    return norm.lstrip("/")


def _iter_non_fence_spans(markdown: str):
    """产出 Markdown 中不在围栏代码块内的文本片段起止位置。"""
    pos = 0
    for m in FENCE_RE.finditer(markdown):
        if pos < m.start():
            yield pos, m.start()
        pos = m.end()
    if pos < len(markdown):
        yield pos, len(markdown)


def _split_target(raw_target: str) -> Tuple[str, str]:
    """拆分链接路径与 # 锚点部分。"""
    if "#" in raw_target:
        p, anchor = raw_target.split("#", 1)
        return p, "#" + anchor
    return raw_target, ""


def _resolve_repo_target(source_repo_rel: str, raw_path: str) -> str:
    """根据当前文档在仓库中的真实路径，解析相对链接对应的仓库相对路径。"""
    source_dir = posixpath.dirname(source_repo_rel)
    joined = posixpath.join(source_dir, raw_path.replace("\\", "/"))
    return _norm_repo_rel(joined)


def _detect_lang(repo_rel: str) -> str:
    name = posixpath.basename(repo_rel)
    if name == "CMakeLists.txt":
        return "cmake"
    ext = os.path.splitext(name)[1].lower()
    return LANG_BY_EXT.get(ext, "text")


def _build_source_preview_md(repo_rel: str, abs_path: Path) -> str:
    """为被引用的仓库源码或配置文件生成带语法高亮和行号的只读预览页。"""
    try:
        raw = abs_path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        raw = f"// 无法读取文件: {exc}\n"

    # 若正文包含四个及以上反引号，自动加大外层围栏长度避免闭合冲突
    fence = "````"
    while fence in raw:
        fence += "`"

    lang = _detect_lang(repo_rel)
    line_count = raw.count("\n") + (0 if raw.endswith("\n") or not raw else 1)
    size_kb = abs_path.stat().st_size / 1024.0
    title = posixpath.basename(repo_rel)

    return (
        "---\n"
        f'title: "{title}"\n'
        "search:\n"
        "  exclude: true\n"
        "hide:\n"
        "  - navigation\n"
        "  - toc\n"
        "---\n\n"
        f"# `{repo_rel}`\n\n"
        f'!!! info "只读源码预览 · 共 {line_count} 行 · {size_kb:.1f} KB"\n'
        f"    仓库路径：`{repo_rel}`　·　如需编辑请直接在 IDE 中打开该文件，或使用浏览器「后退」返回原文档。\n\n"
        f'{fence}{lang} linenums="1" title="{repo_rel}"\n'
        f"{raw.rstrip()}\n"
        f"{fence}\n"
    )


def _build_dir_index_md(repo_rel: str, abs_dir: Path, src_uri_map: Dict[str, str], dir_uri_map: Dict[str, str]) -> str:
    """为文档中指向目录的链接生成轻量目录文件清单页。"""
    current_uri = dir_uri_map[repo_rel]
    current_dir = posixpath.dirname(current_uri)

    skip_names = {"__pycache__", ".git", "Binaries", "Intermediate", "Saved", "DerivedDataCache"}
    entries = sorted(
        (p for p in abs_dir.iterdir() if p.name not in skip_names),
        key=lambda p: (not p.is_dir(), p.name.lower()),
    )

    lines = [
        "---",
        f'title: "{repo_rel}/"',
        "search:",
        "  exclude: true",
        "hide:",
        "  - navigation",
        "  - toc",
        "---",
        "",
        f"# 目录：`{repo_rel}/`",
        "",
        '!!! tip "目录速览"',
        f"    本页自动列出仓库 `{repo_rel}/` 下的直接子项，带链接的条目可直接点击预览。",
        "",
        "| 名称 | 类型 | 大小 |",
        "| --- | --- | ---: |",
    ]

    for entry in entries:
        child_rel = _norm_repo_rel(posixpath.join(repo_rel, entry.name))
        if entry.is_dir():
            target_uri = dir_uri_map.get(child_rel)
            label = f"`{entry.name}/`"
            if target_uri:
                rel_link = posixpath.relpath(target_uri, current_dir)
                label = f"[`{entry.name}/`]({rel_link})"
            lines.append(f"| {label} | 目录 | — |")
        else:
            size_kb = entry.stat().st_size / 1024.0
            target_uri = _REPO_TO_URI.get(child_rel) or src_uri_map.get(child_rel)
            label = f"`{entry.name}`"
            if target_uri:
                rel_link = posixpath.relpath(target_uri, current_dir)
                label = f"[`{entry.name}`]({rel_link})"
            lines.append(f"| {label} | 文件 | {size_kb:.1f} KB |")

    return "\n".join(lines) + "\n"


def _collect_links_from_markdown(source_repo_rel: str, markdown: str, needed_src: Set[str], needed_dirs: Set[str]):
    """扫描单篇文档中指向仓库源码文件或目录的相对链接。"""
    for start, end in _iter_non_fence_spans(markdown):
        chunk = markdown[start:end]
        for match in TOKEN_RE.finditer(chunk):
            raw_target = match.group(2)
            if not raw_target:
                continue
            if raw_target.startswith(("http://", "https://", "mailto:", "file://", "#")):
                continue
            raw_path, _ = _split_target(raw_target)
            if not raw_path:
                continue
            repo_rel = _resolve_repo_target(source_repo_rel, raw_path)
            if not repo_rel or repo_rel in _REPO_TO_URI:
                continue
            abs_target = REPO_ROOT / repo_rel
            if not abs_target.exists():
                continue
            if abs_target.is_dir():
                needed_dirs.add(repo_rel)
            elif abs_target.is_file():
                needed_src.add(repo_rel)


def on_files(files: Files, config, **kwargs) -> Files:
    """向 MkDocs 注入外部子模块手册，并按需生成被引用源码/目录的只读预览页。"""
    _REPO_TO_URI.clear()
    _URI_TO_REPO.clear()
    _SRC_URI_MAP.clear()
    _DIR_URI_MAP.clear()

    # 1. 记录 docs/ 目录下已有的 Markdown 文件映射
    docs_dir_rel = _norm_repo_rel(os.path.relpath(config["docs_dir"], REPO_ROOT))
    for f in list(files):
        if f.is_documentation_page():
            src_uri = f.src_uri.replace("\\", "/")
            repo_rel = _norm_repo_rel(posixpath.join(docs_dir_rel, src_uri))
            _REPO_TO_URI[repo_rel] = src_uri
            _URI_TO_REPO[src_uri] = repo_rel

    # 2. 注入散落在仓库各处的子模块原生 Markdown 手册（纯内存虚拟文件，单一事实来源）
    external_contents: Dict[str, str] = {}
    for repo_rel, dest_uri in EXTERNAL_DOCS.items():
        abs_path = REPO_ROOT / repo_rel
        if not abs_path.is_file():
            continue
        content = abs_path.read_text(encoding="utf-8", errors="replace")
        external_contents[dest_uri] = content
        _REPO_TO_URI[repo_rel] = dest_uri
        _URI_TO_REPO[dest_uri] = repo_rel
        # 避免重复添加同名虚拟文件
        if dest_uri in files:
            files.remove(files[dest_uri])
        files.append(File.generated(config, dest_uri, content=content))

    # 3. 预扫描所有文档，收集被引用的源码文件与目录
    needed_src: Set[str] = set()
    needed_dirs: Set[str] = set()

    for f in list(files):
        if not f.is_documentation_page():
            continue
        src_uri = f.src_uri.replace("\\", "/")
        repo_rel = _URI_TO_REPO.get(src_uri)
        if not repo_rel:
            continue
        if src_uri in external_contents:
            md_text = external_contents[src_uri]
        else:
            md_text = Path(f.abs_src_path).read_text(encoding="utf-8", errors="replace")
        _collect_links_from_markdown(repo_rel, md_text, needed_src, needed_dirs)

    # 4. 为被引用的源码文件生成只读高亮预览页（_src/<repo_rel>.md）
    for repo_rel in sorted(needed_src):
        preview_uri = f"_src/{repo_rel}.md"
        _SRC_URI_MAP[repo_rel] = preview_uri
        abs_path = REPO_ROOT / repo_rel
        md_content = _build_source_preview_md(repo_rel, abs_path)
        files.append(File.generated(config, preview_uri, content=md_content))

    # 5. 为被引用的目录生成清单页（_dir/<repo_rel>/index.md）
    for repo_rel in sorted(needed_dirs):
        _DIR_URI_MAP[repo_rel] = f"_dir/{repo_rel}/index.md"
    for repo_rel in sorted(needed_dirs):
        abs_dir = REPO_ROOT / repo_rel
        md_content = _build_dir_index_md(repo_rel, abs_dir, _SRC_URI_MAP, _DIR_URI_MAP)
        files.append(File.generated(config, _DIR_URI_MAP[repo_rel], content=md_content))

    return files


def on_page_markdown(markdown: str, page, config, files, **kwargs) -> str:
    """重写每篇文档中的相对路径，使其精准指向 MkDocs 站内文档、源码预览页或目录清单页。"""
    src_uri = page.file.src_uri.replace("\\", "/")
    source_repo_rel = _URI_TO_REPO.get(src_uri)
    if not source_repo_rel:
        return markdown

    current_uri_dir = posixpath.dirname(src_uri)

    def _replace_token(match: re.Match) -> str:
        label = match.group(1)
        raw_target = match.group(2)
        if raw_target is None:
            # 命中普通行内代码 `...`，原样保留
            return match.group(0)
        if raw_target.startswith(("http://", "https://", "mailto:", "file://", "#")):
            return match.group(0)
        raw_path, anchor = _split_target(raw_target)
        if not raw_path:
            return match.group(0)

        repo_rel = _resolve_repo_target(source_repo_rel, raw_path)
        if not repo_rel:
            return match.group(0)

        # 优先级 1：指向站内已注册 Markdown 文档（保留锚点）
        target_uri = _REPO_TO_URI.get(repo_rel)
        if target_uri:
            rel = posixpath.relpath(target_uri, current_uri_dir)
            return f"[{label}]({rel}{anchor})"

        # 优先级 2：指向自动生成的源码高亮预览页
        target_uri = _SRC_URI_MAP.get(repo_rel)
        if target_uri:
            rel = posixpath.relpath(target_uri, current_uri_dir)
            return f"[{label}]({rel})"

        # 优先级 3：指向自动生成的目录索引页
        target_uri = _DIR_URI_MAP.get(repo_rel)
        if target_uri:
            rel = posixpath.relpath(target_uri, current_uri_dir)
            return f"[{label}]({rel})"

        return match.group(0)

    # 仅在非代码块区域重写链接
    out_parts = []
    last = 0
    for start, end in _iter_non_fence_spans(markdown):
        if last < start:
            out_parts.append(markdown[last:start])
        out_parts.append(TOKEN_RE.sub(_replace_token, markdown[start:end]))
        last = end
    if last < len(markdown):
        out_parts.append(markdown[last:])

    return "".join(out_parts)
