# 模块 5 · 把场景和动作烘焙给模拟核心

[工程首页](../../README.md) · [全局数据流](../../docs/01_小白架构全景与阅读地图.md) · [Windows 构建手册](../../docs/03_构建运行调试与常见问题速查.md) · [UE 插件取材说明](../../ue_client/Plugins/Baker/README.md)

独服只需要知道哪里能碰撞、哪些建筑块彼此支撑，以及角色每一帧的简化形状。**烘焙**把这些信息提前算好，开局时读一份小文件就够了。命令行烘焙器是独立的 C++20 工程，可以在没有 UE 和 Jolt 的机器上运行。

## 烘焙完整内容

在仓库根目录打开 PowerShell。所有构建和测试输出都放在 `out/build/baker/`，仓库的 `cooked_sim_data/` 只用作对照样本。

```powershell
cmake -S tools/baker -B out/build/baker
cmake --build out/build/baker --config Release
$stage = "out\build\baker\staged_cooked"
.\out\build\baker\Release\bf_asset_baker.exe --content content --out $stage --stats
python tools/baker/validate_cooked_assets.py $stage
.\out\build\baker\Release\test_core_asset_compat.exe $stage
```

在全新目录执行会得到 4 张 SMAP v2 地图、8 条 SWEP v1 记录、3 种模式、2 个阵营、4 种道具、4 项技能和七动作动画包。默认图仍是鹿特丹。鹿特丹、港口靶场各有三个据点，[船坞货场](../../content/maps/dockyard_depot/geometry.scene)有五个据点，[战壕前哨](../../content/maps/trench_outpost/geometry.scene)有四个据点、三座可破坏碉堡、十道坡和十六个精确出生点。编号 5、6、7 对应精确射手步枪、战术卡宾枪和战壕霰弹枪。硬核征服启用友军伤害，每队 150 票。

**保留旧样本。** 需要同时验证两代成品时，按[内容说明](../../content/schema.md)先把四份旧样本复制到暂存目录。默认内容命令只在没有 `bf_tactical.simanim` 时生成它。要主动刷新这份每秒 60 帧的七动作包，可在命令末尾追加 `--with-anim`。旧地图、旧地图 JSON 和五动作包始终保留。只改动内容时也要重新运行烘焙与校验。

### 统计与紧凑输出

三种可选开关可以一起使用，每种最多写一次。下面的命令会刷新七动作包，并为客户端生成紧凑 JSON。

```powershell
.\out\build\baker\Release\bf_asset_baker.exe --content content --out $stage --stats --minify-json --with-anim
```

- `--stats` 只在全部文件写入成功后打印表格。`size_m(XxYxZ)` 按模拟坐标列出宽、高、长，单位是米。`static`、`buildings`、`flags`、`zones`、`spawns` 分别表示固定物体、建筑、据点、出生区和精确出生点的数量。`depth` 是最大承重层数，`bytes` 是这张图含文件头的二进制大小。
- 表尾的 `total_binary_bytes` 只计本次写入的地图、装备包和新生成的动画包，排除 JSON 和沿用的旧文件。`elapsed_ms` 从读取内容开始计时，直到所有文件写完。耗时只出现在终端，连续烘焙的内容可以逐字节比较。
- `--minify-json` 让所有新清单和 v2 地图审阅文件省去排版空白。名字和说明里的空格照常保留，数值、字段顺序和二进制文件都不受影响。去掉选项即可恢复默认排版。

地图审阅文件 `maps/<地图编号>.json` 新增 `summary`。打开它可以核对统计表的来源。包围盒包括全部静态几何和建筑构件，按旋转后的世界顶点计算，旗点和出生区不扩大范围。

| 字段 | 读法 |
| --- | --- |
| `bounds_min_m`、`bounds_max_m` | 三个轴上的最小、最大坐标。用后者减去前者就得到表格里的尺寸 |
| `max_support_depth` | 从所有地基同时出发，逐层记录第一次到达各件的层数。地基算第 1 层，整图取最高层数，无楼时为 0 |
| `rotated_box_count` | 角度非零的盒子总数，包含建筑里的斜盒 |
| `hull_count` | 按凸包编码的几何体总数，包括 `hullbox`、`hullpiece` 和 `wedge` |

### 从索引到清单

[打包器](content_packer.cpp)先在内存里校验全部源文件，最后统一落盘。索引次序决定地图列表和武器编号。地图至少两张，每张图的默认模式都必须存在。武器包按编号连续写入 5 至 64 条记录，每条 64 字节，前五条保留基线数值。

| 输出 | 关键内容 |
| --- | --- |
| `maps_manifest.json` 和 `maps/<地图编号>.simmap`、`.json` | 选图摘要、完整碰撞与战术数据、几何审阅文本 |
| `weapons.simwep` 与 `weapons_catalog.json` | 核心数值、双语说明、外观与音效标识 |
| `modes_catalog.json` 和 `factions_catalog.json` | 对局规则、阵营配色和默认配装 |
| `gadgets_catalog.json` | `GADGETS_CATALOG v1`，按 `id` 选一道具 |
| `perks_catalog.json` | `PERKS_CATALOG v1`，把多项 `mask` 按位或得到 `perk_flags` |

后两份分别读取 `content/gadgets/gadgets.json` 和 `content/perks/perks.json`。编号、短标识、双语名称和技能掩码要与[跨端契约](../../archive/autopilot/tasks/wave10_contract.md)一致，`summary_zh` 和 `summary_en` 填写双语说明。旧工程缺少其中一个目录时会跳过该清单，目录存在但缺少文件则会报错。

## 单独预览旧版场景

在仓库根目录打开 PowerShell。初次使用先执行 `cmake -S tools/baker -B out/build/baker -G "Visual Studio 17 2022" -A x64`。本机的 Visual Studio 构建按配置分目录，若使用单配置 Ninja，程序直接在 `out/build/baker` 下。

```powershell
cmake --build out/build/baker --config Release
.\out\build\baker\Release\bf_asset_baker.exe .\tools\baker\assets\rotterdam_greybox.scene .\out\build\baker\preview
python tools/baker/validate_cooked_assets.py out/build/baker/preview
```

命令行工具会在指定目录创建或**覆盖同名文件**。上面使用独立的 `out\build\baker\preview`。打开其中的 `rotterdam_greybox.json`，搜索 `"name":"A"`，就能把[源场景](assets/rotterdam_greybox.scene)中的旗点与导出结果对起来。

| 文件 | 怎么读 | 本机示例 |
| --- | --- | --- |
| `rotterdam_greybox.simmap` | [核心地图读取器](../../core/src/assets/sim_map.cpp)读取静态碰撞和建筑支撑表 | 17 个静态几何体、4 栋楼、80 件构件，CRC64 为 `1220a8a3b0313eac` |
| `rotterdam_greybox.json` | [独立校验器](validate_cooked_assets.py)核对顶点、面朝向、旗点和出生区 | `crc64` 存的是配套地图的校验值。三角形下标只保存在 JSON 中 |
| `bf_tactical.simanim` | [核心动画读取器](../../core/src/assets/sim_anim_library.cpp)按动作和帧号取姿势 | 7 动作，CRC64 为 `785fb3b54b98663d` |
| `bf_tactical_legacy.simanim` | 同一个读取器也支持旧的五动作排列 | 5 动作，CRC64 为 `a39d6c86436677f8` |

## 两个入口，共用一套写入器

- [命令行入口](bf_asset_baker_cli.cpp)调用 `LoadScene` 读取文本，调用 `MakeTacticalSource` 用代码生成示例姿势。可执行文件名为 `bf_asset_baker.exe`。`_cli` 只出现在源文件名中。
- [BfBaker 插件](../../ue_client/Plugins/Baker/Source/BfBaker/Private/BfSimBakerCommandlet.cpp)在 UE 5.8 编辑器里提取关卡的凸几何，按每秒 60 帧采样七段 `UAnimSequence`，输出 `scene.simmap`、`scene.json`、`tactical.simanim`、`tactical_legacy.simanim`。插件通过 [BfBakerShared.cpp](../../ue_client/Plugins/Baker/Source/BfBaker/Private/BfBakerShared.cpp)编入本目录的实现。插件示例中的 UE 对象路径要换成自己实际制作的资源。

### 第一步 · 读懂 .scene 和坐标

每行一条指令，名称不含空格，`#` 后是注释。下表的 `cx cy cz` 表示中心，`hx hy hz` 表示中心到面的距离，都是 UE 厘米。

| 指令 | 读法 |
| --- | --- |
| `box name cx cy cz hx hy hz [rot_z_deg]` | 静态盒子，末尾可写倾角。`hullbox` 把未经旋转的八个角按凸包编码 |
| `wedge name cx cy cz hx hy hz dir` | 用六个点构成斜坡。高端方向按 UE 轴写 `+x`、`-x`、`+y` 或 `-y` |
| `template name` 到 `end` | 保存一组静态物体和完整建筑，或单独保存一组楼内构件 |
| `place name prefix dx dy dz` | 给模板内的名称直接加前缀，按 UE 厘米平移，整栋楼的地面也随之移动 |
| `building name groundZcm` | 开始一栋楼，给出地面在 UE 的 Z 高度 |
| `piece name cx cy cz hx hy hz [rot_z_deg]` | 楼内可独立消失的盒子。`hullpiece` 按凸包编码，不加角度。用 `end` 结束本栋 |
| `flag name cx cy cz radiusCm` | 旗点中心和半径 |
| `spawn team cx cy cz hx hy hz` | 队伍 0 或 1 的出生区域 |

例如 `flag A -1050 -1150 0 600`，用 [UeToSim](baker_math_convert.cpp) 将 `(X, Y, Z)` 换成 `(Y, Z, X) × 0.01`，得到 `(-11.5, 0, -10.5)` 米。原来的 Z 是高度，现在 Y 是高度。半径只需除以 100，得到 6 米。回到 UE 时 `SimToUe` 按 `(Z, X, Y) × 100` 还原。纯方向只换轴。

角度默认为 0，只接受 −360 到 360 之间的有限数。旋转轴是**模拟坐标 Z 轴**，对应 UE 的 X 轴。二进制保存原半尺寸和角度，支撑计算和审阅文件使用旋转后的角点。下面两组物体共享一套模板，第二组里的斜坡名为 `east_ramp`。

```text
template dock
box cargo 0 600 136.60254 260 100 100 30
wedge ramp 0 0 60 300 150 60 +x
end
place dock west_ -1200 0 0
place dock east_ 1200 0 0
```

先定义模板再放置。构件模板只能在 `building` 内放置，其他模板只能放在楼外。模板内不允许嵌套模板、调用 `place` 或写战术标记。

为什么还有 `FlipWinding`？按顺序连接三个顶点会决定面的正反。这里三个坐标循环换位本身不会产生镜像。为适配输入网格从外侧看顺时针的约定，需要把 `(a,b,c)` 改成 `(a,c,b)`。`ValidateOutwardConvex` 再检查每个面的法线朝外、边成对闭合，且其余顶点都在面上或内侧。

### 第二步 · 把数据排成字节

[两个写入器共用的 Wrap](binary_writer.cpp) 先对完整负载计算 **CRC-64/ECMA-182**，再拼接文件头和负载。整数按小端序存放，低字节在前。浮点数按 32 位 IEEE-754 编码写出。偏移从 0 开始计数。

| 文件偏移 | 字节数 | SMAP 地图 | SANM 动画 |
| --- | ---: | --- | --- |
| 0–3 | 4 | `SMAP` | `SANM` |
| 4–5 | 2 | 版本 1 或 2 | 版本 1 |
| 6–7 | 2 | 保留值 0 | 采样率 60 Hz |
| 8–15 | 8 | 地图负载 CRC64 | 动画负载 CRC64 |
| 16 起 | 可变 | 静态几何和建筑，版本 2 还包含战术数据 | 各动作的帧数与姿势 |

**[SMAP 布局](simmap_writer.cpp)** 先写静态几何数和建筑数（各 2 字节），再写静态几何，最后逐栋写建筑。一个盒子用 29 字节表示标签 0、中心、半尺寸和角度。一个凸包用 `14 + 12 × 顶点数` 字节表示标签 1、中心、点数和相对中心的顶点。核心用这些点构建凸包。

每栋建筑开头是 **1 字节构件数 + 8 字节地基掩码 + 64 行 × 8 字节支撑表**，随后才是各件几何。最多 64 件，空行也要写零。开局存活位可由件数推导。位号与构件在这栋楼里的行序一致，从 0 开始。

SMAP v2 在几何后依次追加主题、默认模式、据点、出生区和精确出生点，同一份 CRC64 覆盖整个负载。内容模式要求每图 1 至 8 个据点。烘焙器和独立校验器都会用竖线检查脚下的固定支撑。精确出生点离地须在 0 至 11 厘米之间，旧据点仍可低于地面最多 2 厘米。

检查精确出生点时，想象角色占用一个半径 0.35 米、高 1.80 米的圆柱。先用包围盒排除远处物体。遇到斜坡、凸包或斜盒时，只截取脚底和头顶之间的部分，再检查侧边会不会伸进圆内。这样能查出肩膀卡墙，也能放行斜坡上方和墙角旁边的安全位置。报错中 `local spawn 0` 指第一条精确出生点，后面的名字指挡住它的物体。详见[坐标与高度示例](../../content/schema.md)。

鹿特丹旧版 v2 的第 8 号点与 `cover_A_2` 相距仅 0.10 米。新源文件只将这一点的模拟 X 从 −8 改为 −9，v2 校验值变为 `237afe2fa043f232`，v1 碰撞数据保持原样。独立校验器对完全匹配历史文件指纹且没有 `summary` 的旧样本打印 `LEGACY` 提示。新包中恢复旧坐标会被拦截。

> **用前三件看懂一行数字。** `brick_house` 的西侧两根柱子编号为 0 和 1，梁编号为 2。所以第 0、1 行的第 2 位都亮着，即 `1 << 2`，数值为 4。去掉一条边，另一条仍能通到梁。这也是为什么校验器还要从几何重算支撑表。
>
> [求解器](building_support_solver.cpp)用包围盒判断支撑。上件中心更高，底面和下件顶面相差不超过约 8 厘米，俯视时在 X 和 Z 两个方向都有实际重叠，才连一条向上的边。`SupportedMask` 从尚存地基出发，沿边找所有仍受支撑的构件。刚烘焙出来就有悬空件会被拒绝。

**[SANM 布局](simanim_writer.cpp)** 每个动作先写 2 字节帧数，再写各帧。每帧 10 根胶囊，每根保存两个三维端点和一个半径，共 `10 × 7 × 4 = 280` 字节。每段允许 1 至 60 帧。

| 文件顺序 | Stand | Run | Crouch | CrouchRun | Slide | Vault | Air |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 完整版帧数 | 1 | 24 | 1 | 36 | 24 | 18 | 1 |
| 兼容版帧数 | 1 | 24 | 1 | 36 | 跳过 | 跳过 | 1 |

[核心枚举](../../core/include/sim/sim_anim_library.hpp)保留旧编号 `Air = 4`，`Count` 为 5，`TacticalCount` 为 7。文件第七段的 Air 在加载时会映射回旧编号。核心称蹲跑为 `CrouchWalk`。直接截取完整版前五段会把 Slide 当成 Air。

### 第三步 · 分层验收

```powershell
ctest --test-dir out/build/baker -C Release --output-on-failure
python tools/baker/validate_cooked_assets.py out/build/baker/staged_cooked
```

| CTest 名称 | 它能发现什么 |
| --- | --- |
| [baker.unit_and_generate](test_asset_baker.cpp) | 坐标、绕序、支撑和动作错误。默认在测试程序旁的 `baker_test_output` 中生成，逐字节核对仓库的四份只读样本 |
| [baker.independent_validation](validate_cooked_assets.py) | 用 Python 独立读样本，核对 CRC、几何、支撑和姿势 |
| [baker.actual_core_decoders](test_core_asset_compat.cpp) | 使用真实核心解码器读只读样本，检查地图、武器包、两种动画和损坏副本 |
| `baker.content_bake`、`baker.content_validation`、`baker.content_core_decoders` | 在生成的旧文件旁烘焙新资源，独立校验，再从核心解码结果逐字节还原地图负载 |
| [baker.validator_negative_cases](test_validate_cooked_assets.py) | 在临时副本上制造错误，检查退出码和具体报错内容 |
| [baker.content_determinism、baker.content_invalid_sources、baker.content_extensions](test_content_baker.py) | 重复烘焙、旧文件保护、错误输入、缺省清单和容量边界 |
| `baker.content_options` | 核对统计中的尺寸、数量、字节数和耗时，比较两种 JSON 排版的字段值与全部二进制文件 |

预期 **11/11** 通过，独立脚本末行显示 `PASS: all cooked assets validated`。若报 `CRC64 mismatch`，先比对样本和生成文件。若 CRC 一致却报 `support graph not geometric`，检查构件顺序、高度与重叠范围。**CRC 只核对内容一致性**。改完内容可以重新计算 CRC，所以几何验证、实际读取和对照原件各有必要。
