---
title: 首页
hide:
  - navigation
  - toc
---

# 港区征服战 · 全栈工程文档中心

**60 Hz 确定性 Jolt 物理核心 · 64 人联机独立服务器 · Go/SQLite 平台大厅 · UE 5.8 客户端 · Raylib 查看器 · 离线烘焙管线**

!!! tip "第一次打开这个项目？从这里开始最省力"
    全仓库分散在各模块里的 **19 份中文文档** 已全部聚合到本站；文档中几乎所有指向 `.cpp` / `.hpp` / `.go` / `.py` / `.json` 的链接，在网页中**点击即可直接弹出带行号和语法高亮的只读源码预览**（按浏览器「后退」即可回到原文档）。

---

## 快速导航

<div class="grid cards" markdown>

-   :material-compass-outline:{ .lg .middle } **纯小白 5 分钟速通**

    ---

    一眼看清规范后的仓库目录、15 个核心入口文件、「想改 XXX 去哪找」速查表与 10 个大白话高频词。

    [:octicons-arrow-right-24: 进入 00 · 纯小白速通与目录地图](00_纯小白速通指南与目录地图.md)

-   :material-sitemap-outline:{ .lg .middle } **架构全景与数据流**

    ---

    通过 5 个真实战局故事（按 W 移动、炸墙倒塌、大厅开房、换图配装、部署复活）串起全栈 5 大模块。

    [:octicons-arrow-right-24: 进入 01 · 架构全景与阅读地图](01_小白架构全景与阅读地图.md)

-   :material-book-open-variant:{ .lg .middle } **术语词典与设计取舍**

    ---

    遇到 Tick、Slot、FFI、Pimpl、CRC64、预测回滚、零分配或 Go 依赖反转看不懂？随时来查大白话解释。

    [:octicons-arrow-right-24: 进入 02 · 术语词典与设计决策](02_术语白话词典与核心设计决策.md)

-   :material-wrench-outline:{ .lg .middle } **构建、运行与排错**

    ---

    Windows PowerShell 实操手册：编译主工程、启大厅联机、改内容重新烘焙、跑 CTest 与 UE PIE 验收。

    [:octicons-arrow-right-24: 进入 03 · 构建、调试与排错](03_构建运行调试与常见问题速查.md) · [:octicons-arrow-right-24: 04 · 文档防腐败机制](04_文档维护与防腐败机制.md)

</div>

---

## 五大模块专题手册

<div class="grid cards" markdown>

-   **① Go 平台大厅 (`platform/`)**

    账号登录（PBKDF2）、配装校验、派对与匹配开房、SQLite 战绩与 30 条 HTTP 路由。

    [:octicons-arrow-right-24: 源码导读](modules/platform_guide.md) · [:octicons-arrow-right-24: 接口与构建](modules/platform_readme.md)

-   **② 模拟核心与网络 (`core/`)**

    Jolt 确定性物理、`SimWorld` 60 Hz 步进、客户端预测回滚、26 个 C99 DLL 导出与四轨网络传输。

    [:octicons-arrow-right-24: 核心内部架构](modules/core_architecture.md) · [:octicons-arrow-right-24: 注释覆盖清单](中文注释覆盖清单.md)

-   **③ UE 5.8 客户端 (`ue_client/`)**

    双入口六控制器结构、冰霜风 HUD / 菜单、部署地图、程序化音效与港区美术资产管线。

    [:octicons-arrow-right-24: 开发与试玩](modules/ue_client_readme.md) · [:octicons-arrow-right-24: UI 验收](modules/ue_ui_verification.md) · [:octicons-arrow-right-24: 美术管线](modules/ue_harbor_art.md)

-   **④ Raylib 调试查看器 (`apps/`)**

    不开 UE 也能秒开的轻量 3D 调试窗口，支持离线试玩、直连独服、大厅匹配与 F5 核心热重载。

    [:octicons-arrow-right-24: 查看器操作指南](modules/viewer_guide.md) · [:octicons-arrow-right-24: 项目快速开玩](overview/readme.md)

-   **⑤ 内容与离线烘焙 (`content/` + `tools/baker/`)**

    不改核心代码新增武器与地图、SMAP v2 / SWEP v1 / SANM 二进制规范与独立 Python 校验器。

    [:octicons-arrow-right-24: 内容 Schema](modules/content_schema.md) · [:octicons-arrow-right-24: 烘焙器规范](modules/baker_readme.md) · [:octicons-arrow-right-24: UE 导出插件](modules/ue_baker_plugin.md)

-   **⑥ 历史需求与快照 (`docs/archive/`)**

    早期里程碑需求文档与代码快照归档，适合追溯项目演进背景。

    [:octicons-arrow-right-24: Module 2 PRD](archive/PRD_Module2_SimCore.md) · [:octicons-arrow-right-24: Wave 3 PRD](archive/PRD_Wave3_FullStack.md)

</div>

---

## 本地实时预览与静态构建

在仓库根目录执行以下 PowerShell 命令：

```powershell
# 启动本地实时预览服务器（默认 http://127.0.0.1:8000 ，修改任意模块 .md 自动刷新）
.\scripts\serve_docs.ps1

# 或直接使用 mkdocs 命令行
mkdocs serve

# 严格构建静态网站到 out/site/（零死链校验）
mkdocs build --strict
```
