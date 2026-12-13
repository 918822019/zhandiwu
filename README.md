# 港区征服战 · 从第一人称客户端到独立服务器

这是一个战地风、Enlisted 风格的多人对战工程，包含 **60 Hz 确定性 Jolt 物理核心、64 人网络服务端、Go/SQLite 平台大厅、UE 5.8 冰霜风客户端、Raylib 调试查看器和离线烘焙管线**。

[00 · 纯小白速通与目录地图](docs/00_纯小白速通指南与目录地图.md)　|　[01 · 架构全景与阅读地图](docs/01_小白架构全景与阅读地图.md)　|　[02 · 术语与设计决策](docs/02_术语白话词典与核心设计决策.md)　|　[03 · Windows 构建、调试与排错](docs/03_构建运行调试与常见问题速查.md)　|　[中文注释覆盖清单](docs/中文注释覆盖清单.md)

**纯小白第一次打开仓库？** 先花 5 分钟看 [00 · 纯小白速通与目录地图](docs/00_纯小白速通指南与目录地图.md)（一眼分清根目录哪些文件夹必看、哪些构建产物可直接忽略，附 15 个核心入口文件和「我想改 XXX 去哪找」速查表）。想在浏览器里像官方文档站一样阅读、中文搜索并点击跳转高亮源码，在仓库根目录运行 `.\scripts\serve_docs.ps1`（或 `mkdocs serve`）访问 `http://127.0.0.1:8000`。

**从源码开始读**　[五个模块](#五个模块各管什么) · [共享格式、模拟与客户端运行时](#共享格式与核心分层) · [Raylib 的一帧与 UE 的六个控制器](#从输入到画面) · [七项 UE 自动化测试](#ue-58-编辑器验收)

**第一次来？** 想看第一人称画面，先开下面的 Windows 独立版。想试战壕前哨和第八把主武器，直接用 [Raylib 查看器](#地图与主武器)或在 UE 编辑器中点 Play。想换道具和技能，先看[大厅配装与 G 键操作](#战术道具与被动技能)。想知道角色一秒能走多远，跟着文末的平地实验做。以下 PowerShell 命令都从仓库根目录执行。找不到程序时，先按[构建手册](docs/03_构建运行调试与常见问题速查.md)准备对应模块。

## Wave 11 更新了什么

- **4 张实战地图、8 把主武器（`0..7`）。** 新地图[战壕前哨](content/maps/trench_outpost/map.json)有 A～D 四个据点。在战术对局按 `8` 选战壕霰弹枪（`trench_shotgun`），按 `G` 使用装备的道具。四项被动技能可自由组合。
- **大厅与账号。** [平台的 30 条 HTTP 路由](docs/03_构建运行调试与常见问题速查.md#平台-30-条-http-接口)包括公开的 `GET /api/v1/metrics`，可查排队人数、活跃房间与请求量。新账号和改密使用 [PBKDF2-HMAC-SHA256](platform/internal/db/password.go)（10 万次迭代）。旧账号[登录成功后](platform/internal/db/account.go)自动升级原有的加盐 SHA-256 记录。
- **战术对局。** [Bot AI](core/src/world/tactical_rules.cpp) 会检查视线（LOS），按高低差调整瞄准俯仰角，遇到矮墙尝试翻越，遇到高墙绕行，己方据点受威胁时会回防。[模拟核心](core/src/world/combat_ballistics.cpp)区分爆炸物直击和溅射，遮挡物能挡住溅射，直击对象只结算一次。半自动触发只认新按下的那一步，切枪会保留各自余弹，来回切换也不会补满。[脱战回血](core/src/world/tactical_rules.cpp)默认等 5 秒，装备快速恢复后等 3 秒。
- **联机与大厅。** [可靠击杀播报](core/net_transport/src/game_session.cpp)可以补上丢失的快照事件，客户端会去重。独服支持[断线重连](apps/dedi_svr/game_authority.hpp)，带名单的房间为原玩家保留本局累计战绩。平台支持[派对组队](platform/guide_zh.md)、房间与战报详情和[全服排行榜](platform/internal/db/stats.go)。
- **UE 5.8 模块化。** `BfClient` 各模块使用独立编译的 `.cpp` 文件，`.inl` 文件数为 0。[战斗 HUD](ue_client/Source/BfClient/Private/BfHudCombat.cpp)和[地图主题](ue_client/Source/BfClient/Private/BfMapThemeTrainingRange.cpp)各有入口。[程序化音效](ue_client/Source/BfClient/Private/BfHarborAudio.cpp)覆盖战斗、脚步、占点、胜负、低血量心跳和港区风声、水声。[系统设置](ue_client/Source/BfClient/Private/BfMenuSettings.cpp)可分别调总音量、音效和环境音，还能设置灵敏度、反转 Y 轴、开镜与蹲伏方式、视野、准星、HUD、小地图、帧率上限、垂直同步和窗口模式。
- **Raylib。** [查看器](apps/viewer/viewer_guide.zh-CN.md)将[场景绘制](apps/viewer/viewer_world_render.cpp)、[按键](apps/viewer/viewer_input.cpp)、[道具反馈](apps/viewer/viewer_feedback.cpp)与[音效](apps/viewer/viewer_audio.cpp)拆开。没有音频设备时仍能操作。正常关闭后，语言、音量、视野和帧率等设置保存在程序旁的 `viewer_settings.ini`。

## 先玩一局

### 本地试玩 · 一个程序

```powershell
.\dist\BfClient_Win64\Windows\BfClient.exe
```

保留整个 `Windows` 目录。直接启动会进入鹿特丹，**1 名玩家、15 名 AI、3 个旗点、每队 200 张兵力票**。本机的 `bf_core.dll` 同时运行预测和裁决，平台可以保持关闭。用 WASD 移动，鼠标转向，空格跳跃，Esc 打开菜单，F8 切换中英文，F9 展开调试读数。更多操作见[客户端说明](ue_client/README.md)。

### 地图与主武器

仓库里的独立包是早期版本，已有的包不会跟着源码自动更新。以下按 **Wave 11 客户端、核心和烘焙成品**说明。缺少地图或槽位时，先[核对内容版本](docs/03_构建运行调试与常见问题速查.md#检查内容版本)。

按 `Esc` 打开「本地试玩」，从[地图清单](cooked_sim_data/maps_manifest.json)中的四张图任选一张。切图会重开本地对局。联机请在匹配前选图，客户端进房时会用房票上的 `map_crc64` 核对本地版本。

| 地图 | `map_id` | 据点 | 场地特征 |
| --- | --- | --- | --- |
| 鹿特丹港区（默认） | `rotterdam_greybox` | 3 个，A～C | 运河穿过城区，三座桥连接两岸。 |
| 港口靶场 | `proving_ground` | 3 个，A～C | 三点斜穿训练场，矮墙两侧各有一座可破坏的哨楼。 |
| 船坞货场 | `dockyard_depot` | 5 个，A～E | A、C、E 沿中央货道排列，B、D 在两侧装卸区。[场景](content/maps/dockyard_depot/geometry.scene)中有旋转掩体、六道斜坡、两座仓库和两座岗楼。 |
| 战壕前哨 | `trench_outpost` | 4 个，A～D | [之字形战壕](content/maps/trench_outpost/geometry.scene)连接东西两座碉堡内的 A、D。登上中央观察台，能看到露天的 B、C。 |

**局内按数字键 `1`～`8` 或滚动鼠标滚轮切换主武器。** UE 部署时也能点武器卡。数字键从 1 开始，[武器目录](cooked_sim_data/weapons_catalog.json)的 ID 从 0 开始，所以第 8 格对应查看器的 `--weapon 7`。

| 数字键 | 目录 ID | 主武器 | 清单里的短标识 `slug` |
| --- | --- | --- | --- |
| `1` | 0 | 突击步枪 | `assault_rifle` |
| `2` | 1 | 拉栓狙击枪 | `bolt_sniper` |
| `3` | 2 | 冲锋枪 | `submachine_gun` |
| `4` | 3 | 火箭筒 | `rocket_launcher` |
| `5` | 4 | 轻机枪 | `lmg_support` |
| `6` | 5 | 精确射手步枪 | `dmr_marksman` |
| `7` | 6 | 战术卡宾枪 | `carbine_cqb` |
| `8` | 7 | 战壕霰弹枪 | `trench_shotgun` |

以下命令每行都能单独开一局。示例使用重新编译的 `build`，若使用 Wave 11 查看器独立构建，把程序路径换成 `build_w11_viewer\sim_viewer.exe`。

```powershell
# 默认地图，从第一个槽位开始。
.\build\sim_viewer.exe --map-id rotterdam_greybox --weapon 0
# 换到港口靶场，直接选第 5 个槽位。
.\build\sim_viewer.exe --map-id proving_ground --weapon 4
# 船坞货场，第 7 格。
.\build\sim_viewer.exe --map-id dockyard_depot --weapon 6
# 战壕前哨，第 8 格。控制台应显示 Viewer weapons=8。
.\build\sim_viewer.exe --map-id trench_outpost --weapon 7
```

### 征服模式与大厅配装

四张地图的默认模式都是标准征服。在大厅匹配时可以换模式。按[模式清单](cooked_sim_data/modes_catalog.json)，每支小队最多 4 人，主动重新部署都等 1 秒。下表按每秒 60 步换算。

| 模式 | `mode_id` | 每队初始兵力票 | 正常复活等待 | 据点扣票间隔 | 友军伤害 |
| --- | --- | ---: | ---: | ---: | --- |
| 标准征服 | `conquest_standard` | 200 | 3 秒 | 60 步 | 关 |
| 快速征服 | `conquest_blitz` | 100 | 2 秒 | 60 步 | 关 |
| 硬核征服 | `conquest_hardcore` | 150 | 3 秒 | 45 步 | 开 |

每到结算时刻，据点少的一方按相差的据点数扣票。例如在船坞货场占了 2 个点、对方占了 3 个点，己方这次就扣 1 票。双方据点数相等时，这一项不扣票。

### 战术道具与被动技能

- **本地试玩**时，[本地对局](core/src/ffi/local_match_host.cpp)给玩家初始装备破片手雷（`gadget_id = 2`），不带被动技能。
- **联机**时，先在[大厅与配装](ue_client/Source/BfClient/Private/BfMenuLobby.cpp)登录，选一把主武器、一件道具，勾选任意组合的技能，点「保存配装」再匹配。平台把选择写入房票和独服名单。

**角色存活时，按一次 `G` 使用已装备的道具。** 手持火箭筒时，左键仍控制主武器，`G` 单独触发道具。在战术对局（`tactical_gameplay`）里，核心只认 `SIM_BTN_FIRE_EXPLOSIVE` 从 0 变为 1 的那一步（上升沿）。长按不会连用，冷却结束后需重新按下。[UE 徽章](ue_client/Source/BfClient/Private/BfHudKit.cpp)和 [Raylib 徽章](apps/viewer/viewer_hud.cpp)显示本地估算的冷却，实际效果由权威世界结算。

| [战术道具](cooked_sim_data/gadgets_catalog.json) | `gadget_id` | [按 G 后的效果](core/src/world/combat_ballistics.cpp) | 冷却（60 步/秒） |
| --- | ---: | --- | --- |
| 医疗包 `medkit` | 0 | 自己立即恢复 35 点生命值，上限 100，重新计算脱战回血等待时间。 | 900 步（15 秒） |
| 弹药箱 `ammo_crate` | 1 | 补满自己和 5 米内存活友军的当前弹匣及切枪时缓存的弹匣。 | 900 步（15 秒） |
| 破片手雷 `frag_grenade` | 2 | 游戏弹体以 22 米/秒沿抛物线飞行，碰地面或墙可反弹。90 步（1.5 秒）后或直击敌人时引爆。5 米内的溅射随距离衰减，先判墙体遮挡，再结算可破坏构件。 | 720 步（12 秒） |
| 烟雾弹 `smoke_grenade` | 3 | 落点触发视听事件，生成半径 6 米、持续 480 步（8 秒）的烟区。穿过烟区的 [Bot 视线（LOS）](core/src/world/tactical_rules.cpp)会被阻断。 | 900 步（15 秒） |

**被动技能保存后随配装生效，无需按键。** [技能目录](cooked_sim_data/perks_catalog.json)中的每项技能占 `perk_flags` 的一位。

| 技能 | 位号 | 掩码 | 对局效果 |
| --- | ---: | ---: | --- |
| 快速换弹 `fast_reload` | 0 | 1 | 换弹步数减少 25%，例如 120 步缩短到 90 步。 |
| 防爆护甲 `flak_armor` | 1 | 2 | 爆炸和坠落构件（落石）造成的伤害减少 35%。 |
| 快速恢复 `quick_regen` | 2 | 4 | 脱战等待从 300 步缩短到 180 步，随后每 3 步恢复 1 点，恢复速率翻倍。 |
| 疾行突击 `sprint_boost` | 3 | 8 | [冲刺和半蹲冲刺](core/src/world/character_locomotion.cpp)的目标速度提高 10%。 |

例如，选择医疗包、快速换弹和快速恢复，保存的就是 `gadget_id = 0` 和 `perk_flags = 1 | 4 = 5`。道具编号 0 表示医疗包，技能掩码 0 表示未选技能。想核对按键如何送到独服，可看[输入位与配装](docs/02_术语白话词典与核心设计决策.md#24-道具编号与技能掩码)。

### 新版 UE 客户端 · 从阵亡到重新部署

开局直接进入第一人称。想试战术地图，可以等一次正常阵亡，也可以在存活时按 `ESC`，在「当前对局」点「重新部署」。**主动重新部署会记一次阵亡，扣己方一张兵力票。** 如果旧版菜单里找不到这个按钮，可按[调试手册第 7 节](docs/03_构建运行调试与常见问题速查.md)用新版编辑器试玩。

1. **看击杀复盘。** 正常阵亡后可以看击杀者、命中部位和倒计时。主动重新部署时没有击杀者。等镜头拉高，或按一次 `Space` 跳到战术部署总览。
2. **选落点和装备。** 在战术地图上点大本营（HQ）、己方控制且没有敌人争夺的据点，或点「小队」选择队友身旁。等待时就能点武器卡，按[主武器表](#地图与主武器)核对槽位。
3. **回到战场。** 正常阵亡按模式等 2 或 3 秒，主动重新部署等 1 秒。倒计时归零后按 `Space` 确认，镜头俯冲回第一人称。选「部署到队友身旁」会给自己的角色找一个附近的空位。想立刻换人，按 `Q` 接管一名可用的存活小队成员，无需等倒计时。

**截图验收**按[调试手册](docs/03_构建运行调试与常见问题速查.md#新版部署截图验收)运行 [`BfClient.PIE.Redeploy`](ue_client/Source/BfClient/Private/BfPIEVerification.cpp)。在 `ue_client\Saved\Verification` 查看复盘图 `Rotterdam-Killcam-PIE.png` 和总览图 `Rotterdam-Deploy-PIE.png`。选了 B 却回到大本营的原因，见[架构全景的故事五](docs/01_小白架构全景与阅读地图.md#故事五--在战术地图点了-b为什么会在大本营复活)。

### 登录大厅 · 两个终端

**终端 A** 启动 [Wave 11 平台](platform/README.md)，保持窗口打开。下面为演示另选端口和 SQLite 文件，已有大厅可以继续运行。想再次查看这批战绩，重启时沿用同一个 `$demo` 路径。

```powershell
$demo = Join-Path .\platform\tests ("demo-w11-" + [guid]::NewGuid().ToString("N") + ".sqlite3")
.\platform\bin\platform_srv_w11.exe --listen 127.0.0.1:19103 --db $demo --port-min 28130 --port-max 28139 --content-dir .\cooked_sim_data
```

**终端 B** 先查大厅状态和实时指标。看到 `ok` 后运行第三行打开查看器菜单。已在新版 UE 客户端里可以直接按 Esc。

```powershell
(Invoke-RestMethod 'http://127.0.0.1:19103/api/v1/health').status
Invoke-RestMethod 'http://127.0.0.1:19103/api/v1/metrics' | Select-Object queued_players, active_rooms, requests_total
.\build\sim_viewer.exe --menu --lobby http://127.0.0.1:19103
```

1. 在「大厅」核对平台地址 `http://127.0.0.1:19103`，用本地测试账号和密码登录。新用户名首次登录会建立账号。
2. 保存配装，选好地图和模式，再开始匹配。单人联调可把最少真人数设为 1，AI 补位设为 7。两人联调用两个账号，双方选相同的地图和模式，人数都填 2 和 6。组成[派对](platform/guide_zh.md)后，每位成员仍要各自排队。
3. 平台会启动 `build\bf_dedi_svr.exe`，从 **UDP 28130–28139** 中分配房间端口。[查看器](apps/viewer/viewer_session.cpp)和 [UE 菜单](ue_client/Source/BfClient/Private/BfMenuLobby.cpp)拿到就绪票据后会自动进房。按 F9 观察确认帧是否继续增长。结束测试时先关闭测试客户端，再在终端 A 按 Ctrl+C。

> **登录成功却进不了房？** 大厅用 HTTP，房间用票据上的 UDP 地址。未指定端口时，[平台](platform/cmd/platform_srv/main.go)默认用 HTTP 18080 和 UDP 27100–27199。手动传入 `--dedi-bin` 时，记得用 `--content-dir` 指定新清单，并给独服传入动画路径。详见[大厅启动示例](docs/03_构建运行调试与常见问题速查.md#大厅与直连)和[平台 30 条接口](docs/03_构建运行调试与常见问题速查.md#平台-30-条-http-接口)。

### 调试查看器 · 不开 UE 也能看世界

```powershell
.\build\sim_viewer.exe
```

[Raylib 查看器](apps/viewer/debug_viewer.cpp)离线默认加载鹿特丹。WASD 移动，鼠标转向，空格跳跃，Esc 打开菜单。**战术对局里滚轮切枪，Alt 加滚轮调镜头距离，按住 Tab 时滚轮翻计分板。** 内置门楼靶场里直接滚动就能缩放。画面帧率可调，物理始终每秒 60 步。

按 F7 重置本地沙盘或重开本地对局，F8 切换中英文，F9 查看调试数据。F1 切换回滚平滑，F3 切换远端插值。F5 重载核心时，DLL 主持的本地对局会重新开始。详见[查看器操作指南](apps/viewer/viewer_guide.zh-CN.md)。

想把大厅和网络问题分开排查，可在终端 A 启动下面的独服，看到 `Listening on UDP 27015` 后，在终端 B 和 C 各运行一次第二条命令。双方都用内置测试场景。`--fake-rtt` 和 `--fake-loss` 分别模拟 80 毫秒往返延迟和 2% 丢包。

```powershell
# 终端 A
.\build\bf_dedi_svr.exe --port 27015 --bots 16 --fake-rtt 80 --fake-loss 2 --loopback-only
# 终端 B、C
.\build\sim_viewer.exe --connect 127.0.0.1:27015
```

## 五个模块各管什么

| 模块 | 负责回答的问题 | 从这里进代码 |
| --- | --- | --- |
| 1 · 平台大厅 | 谁登录了，选了什么配装，在哪个房间，战报存到哪里？ | [Go 服务](platform/cmd/platform_srv/main.go) → [匹配器](platform/internal/matchmaker/matchmaker.go) → [SQLite](platform/internal/db/db.go) |
| 2 · 模拟核心 | 一条指令过后，角色在哪里，哪些物体仍有碰撞？ | [SimWorld 接口](core/include/sim/sim_world.hpp) → [固定步进](core/src/world/sim_world.cpp) → [本机预测](core/src/client/client_predictor.cpp) |
| 3 · 网络与独服 | 如何收齐本步可用的输入，算出结果，再把变化发给各人？ | [独服入口](apps/dedi_svr/bf_dedi_svr.cpp) → [GameAuthority::Frame](apps/dedi_svr/game_authority.hpp) → [网络会话](core/net_transport/src/game_session.cpp) |
| 4 · 客户端与调试 | 键盘输入如何交给核心，核心数据如何变成画面？ | [UE 玩家](ue_client/Source/BfClient/Private/BfFirstPersonPawn.cpp) → [渲染导演](ue_client/Source/BfClient/Private/BfRenderDirectorActor.cpp) → [对局会话](ue_client/Source/BfClient/Private/BfCoreSessionController.cpp) → [核心桥接](ue_client/Source/BfClient/Private/BfShellCoreBridge.cpp) · [Raylib 查看器](apps/viewer/debug_viewer.cpp) |
| 5 · 离线烘焙 | 怎样把地图、装备、模式、阵营整理为各端可读的文件？ | [内容说明](content/schema.md) → [命令行入口](tools/baker/bf_asset_baker_cli.cpp) → [独立校验](tools/baker/validate_cooked_assets.py) · [UE 场景与动作导出](ue_client/Plugins/Baker/Source/BfBaker/Private/BfSimBakerCommandlet.cpp) |

**跟一次大厅开房。** [HTTP 接口](platform/internal/api/deps.go)通过 `AccountStore` 读写账号、`CatalogReader` 查目录、`MatchService` 提交匹配。[匹配器](platform/internal/matchmaker/deps.go)通过 `Store` 读配装、存战报，通过 `RoomLauncher` 探测端口、启动独服。具体用法见[内存测试示例](docs/02_术语白话词典与核心设计决策.md#30-go-依赖反转与纯内存单测)。[目录加载](platform/internal/catalog/load.go)和[开房器](platform/internal/spawner/spawner.go)都调用 [formatutil](platform/internal/formatutil/crc.go) 统一 CRC 文本格式，目录包无需导入开房器。

### 共享格式与核心分层

**内容从哪里来？** [Baker](tools/baker/content_packer.cpp) 把 `content/` 下的[源数据](content/schema.md)烘焙为 `cooked_sim_data/` 下的 `SMAP v2` 地图、`SWEP v1` 武器包与 JSON 清单。平台用清单检查地图与配装，独服和客户端核心读二进制数据，两个界面按同一编号查名称和简介。详见[内容数据流](docs/01_小白架构全景与阅读地图.md#引擎代码和游戏内容怎样分工)。

**四端怎样读写同一张图？** `shared/include/bf_format/` 用三个纯 C++20 头文件定义 [CRC64 与文件头](shared/include/bf_format/crc64.hpp)、[SMAP 地图](shared/include/bf_format/smap_format.hpp)和 [SWEP 记录](shared/include/bf_format/swep_format.hpp)。[地图写入器](tools/baker/simmap_writer.cpp)按这些约定写包，[核心](core/src/assets/sim_map.cpp)、[Raylib](apps/viewer/viewer_session.cpp) 和 [UE 战场](ue_client/Source/BfClient/Private/BfBattlefield.cpp)用同一个 `bf_format::ParseSmap` 读 v1 和 v2 地图。

| 要追踪的问题 | [核心构建目标](core/CMakeLists.txt) | 实现入口 |
| --- | --- | --- |
| 一步模拟改变了什么？ | `sim_core` 静态库将 Jolt 设为 `PRIVATE`。[模拟世界](core/src/world/sim_world.cpp)协调 `core/src/world/` 下的四个子系统。 | [物理世界](core/src/world/jolt_physics_host.cpp) · [角色移动](core/src/world/character_locomotion.cpp) · [战术规则](core/src/world/tactical_rules.cpp) · [战斗判定](core/src/world/combat_ballistics.cpp) |
| 客户端怎样把一帧交给核心？ | `bf_client_runtime` 对象库把 `core/src/ffi/` 的五个模块编译一次，供 `bf_core.dll` 与 `headless_bots` 复用，源码不包含 Jolt 头文件。 | [C 入口](core/src/ffi/client_ffi_exports.cpp) · [运行时](core/src/ffi/client_runtime.cpp) · [本地对局](core/src/ffi/local_match_host.cpp) · [坐标导出](core/src/ffi/coord_export.cpp) · [热重载存取](core/src/ffi/reload_serializer.cpp) |

[独服](CMakeLists.txt)直接链接 `sim_core` 和 `net_transport`。[核心 C99 头文件](core/include/sim_ffi.h)与 [UE 副本](ue_client/Source/BfClient/Public/sim_ffi_c_abi.h)逐字节一致，DLL 按[导出清单](core/bf_core.def)提供 26 个 `sim_client_*` 入口。

### 从输入到画面

**Raylib** 从 [`apps/viewer/debug_viewer.cpp` 的 `RunViewer`](apps/viewer/debug_viewer.cpp) 看每帧的调用顺序。再到 `apps/viewer/` 跟踪[采集按键](apps/viewer/viewer_input.cpp) → [推进会话](apps/viewer/viewer_session.cpp) → [绘制世界](apps/viewer/viewer_world_render.cpp)和 [HUD](apps/viewer/viewer_hud.cpp)。雷达和部署总览看[战术地图](apps/viewer/viewer_tactical_map.cpp)。要看一帧里各模块共享哪些状态，打开 [viewer_state.hpp](apps/viewer/viewer_state.hpp)。

**UE 5.8** 由 [`ABfRenderDirectorActor`](ue_client/Source/BfClient/Public/BfRenderDirectorActor.h) 和 [`ABfFirstPersonPawn`](ue_client/Source/BfClient/Public/BfFirstPersonPawn.h) 各协调三个控制器。下表按两者的职责列出 `Private/` 里的实现。每个实现都有同名的私有头文件。

| 入口 | 控制器源码 | 从哪里读起 |
| --- | --- | --- |
| 导演 | [BfCoreSessionController.cpp](ue_client/Source/BfClient/Private/BfCoreSessionController.cpp) | `TickAndBatchFrame` 交出输入，取得本帧数据。切图、入房和重载也在这里。 |
| 导演 | [BfSoldierFigurePool.cpp](ue_client/Source/BfClient/Private/BfSoldierFigurePool.cpp) | `UpdateFigures` 按玩家槽位更新士兵外观，换局时复用已有组件。 |
| 导演 | [BfBattlefield.cpp](ue_client/Source/BfClient/Private/BfBattlefield.cpp) | `FBfBattlefieldController` 搭建场景，随战况更新墙体和旗点。 |
| 玩家 | [BfFirstPersonViewModel.cpp](ue_client/Source/BfClient/Private/BfFirstPersonViewModel.cpp) | `UpdateVisuals` 从脚底坐标算眼高，更新第一人称相机和手臂。 |
| 玩家 | [BfDeployController.cpp](ue_client/Source/BfClient/Private/BfDeployController.cpp) | `UpdateDeployment` 跟踪复盘与部署阶段，`ConsumeDeployButtons` 提交选择。 |
| 玩家 | [BfViewportOverlayHost.cpp](ue_client/Source/BfClient/Private/BfViewportOverlayHost.cpp) | `Attach` 和 `Detach` 管理菜单与部署界面，`UpdateInputMode` 切换输入焦点。 |

**按住 W 跟一条指令。** 在 [Pawn 的 `SampleInput`](ue_client/Source/BfClient/Private/BfFirstPersonPawn.cpp) 找 `EKeys::W`，看它怎样减去 S 的输入。[导演](ue_client/Source/BfClient/Private/BfRenderDirectorActor.cpp)把 `SetLocalInput` 转交给[会话控制器](ue_client/Source/BfClient/Private/BfCoreSessionController.cpp)，由它调用量化器填好 [SimInputCmd](core/include/sim_ffi.h)。本关卡每帧先更新导演，后更新 Pawn，所以刚采集的输入留给导演下一次更新。[SimClientRuntime::Advance](core/src/ffi/client_runtime.cpp) 累计时间够 1/60 秒才会走一步。最后到 [`UpdateVisuals`](ue_client/Source/BfClient/Private/BfFirstPersonViewModel.cpp) 搜索 `camera_position`，这里读的是换成 UE 厘米的脚底位置，相机还要加眼高。

**看别人移动时**，客户端只能根据收到的快照估算中间位置。[远端插值器](core/src/client/remote_interpolator.cpp)保留一小段历史供画面取样。独服每秒走 60 步，通常每两步广播一次，有事件时可提前发。想看输入如何跨越 DLL 和 UDP，再看[联机时序图](docs/01_小白架构全景与阅读地图.md#端到端数据流)。

### 改完内容后重新烘焙

先看 [content/schema.md](content/schema.md) 找到源文件和索引。准备好 Release 版 Baker 后，在仓库根目录把新成品写进暂存目录。要一起检查旧版鹿特丹与五动作包，先按[手册](docs/03_构建运行调试与常见问题速查.md#重新烘焙和独立校验)把四份旧样本复制到该目录。

```powershell
$stage = 'out\build\baker\staged_cooked'
.\out\build\baker\Release\bf_asset_baker.exe --content content --out $stage --stats
if ($LASTEXITCODE -ne 0) { throw '烘焙失败，请检查源文件' }
python -B tools/baker/validate_cooked_assets.py $stage
if ($LASTEXITCODE -ne 0) { throw '成品校验失败' }
.\out\build\baker\Release\test_core_asset_compat.exe $stage
```

`--stats` 打印各图统计，另加 `--minify-json` 可省去 JSON 排版空白，二进制包保持一致。Python 应输出 `PASS: all cooked assets validated`，最后一条命令用核心读取器复查，退出码应为 0。暂存目录不会自动替换运行中的 `cooked_sim_data/`。正式使用时各端要加载同一批文件。只想核对仓库现有成品，直接运行 `python -B tools/baker/validate_cooked_assets.py cooked_sim_data`。新增内容的例子见[扩展路线](docs/01_小白架构全景与阅读地图.md#不改核心代码怎样新增一把武器或一张地图)。

## 七项无窗口验收与 CTest

`headless_bots.exe` 按命令行参数选择一项检查。**每行独立运行**，退出码为 0 表示该项通过。想一次运行七项并看到失败汇总，可直接使用下一段的 CTest 筛选命令。

```powershell
.\build\headless_bots.exe --fast                       # 平地移动与逐位重放，默认 600 步
.\build\headless_bots.exe --prediction-check           # 预测、地形与回滚
.\build\headless_bots.exe --slots-interp-check         # 玩家槽位与远端插值
.\build\headless_bots.exe --ballistics-rewind-check    # 游戏碰撞与历史回溯
.\build\headless_bots.exe --destruction-ffi-check      # 建筑状态与 C 接口
.\build\headless_bots.exe --tactical-gameplay-check    # 战术玩法、道具与技能、128 步重演
.\build\headless_bots.exe --net-64p-check              # 64 个模拟客户端的弱网验收
```

```powershell
# 主工程中恰好这七项
ctest --test-dir build -R '^(gate\.|integration\.net64$)' --output-on-failure

# 主工程的全部已注册测试
ctest --test-dir build --output-on-failure

# 独立的 UE 桥接工程与 Baker 工程，统一生成在 out/build/ 下
ctest --test-dir out/build/ue_shell_harness -C Release --output-on-failure
ctest --test-dir out/build/baker -C Release --output-on-failure
python tools/baker/validate_cooked_assets.py cooked_sim_data
```

先编译对应工程。本机 `build` 是 MinGW + Ninja 的 Release 构建，`out/build/ue_shell_harness` 和 `out/build/baker` 用 Visual Studio（另见根目录 [CMakePresets.json](CMakePresets.json)）。主工程完整验收包含[双客户端直连](scripts/run_udp_duel.py)和[全栈战报](scripts/run_fullstack.py)等用例。窗口测试需要图形桌面。[主工程 CMake](CMakeLists.txt)给大厅与全栈测试传的是 `platform_srv.exe`，平台构建脚本生成的是 `platform_srv_w11.exe`。核对测试实际使用的版本及单独运行方法，见[手册第 2 至 6 节](docs/03_构建运行调试与常见问题速查.md)。

### UE 5.8 编辑器验收

[7 项 UE 自动化测试](docs/03_构建运行调试与常见问题速查.md#七项-ue-自动验收)单独在编辑器运行。按测试名逐项核对成功记录、警告和错误，验收要求为 7 项通过、0 警告、0 错误。

- [地图导出](ue_client/Plugins/Baker/Source/BfBaker/Private/BfSimBakerCommandlet.cpp)注册 `BfBaker.MapExport`。
- [视角检查](ue_client/Source/BfClient/Private/BfLookVerification.cpp)注册 `BfClient.PIE.VerticalLook`。
- [其余五项编辑器试玩检查](ue_client/Source/BfClient/Private/BfPIEVerification.cpp)为 `BfClient.PIE.Rotterdam`、`BfClient.PIE.Menu`、`BfClient.PIE.Redeploy`、`BfClient.PIE.MultiMapAndWeapon` 和 `BfClient.PIE.OverlaysAndControls`。

## 两个可以跟着源码做的实验

### 实验一 · 一秒钟能走多远

```powershell
.\build\headless_bots.exe --fast --ticks 60
.\build\headless_bots.exe --ticks 180
```

第一行模拟 1 秒，第二行按接近实时的节奏运行 3 秒。`--fast` 只省去两步之间的等待。打开 [test_main.cpp](apps/headless_bots/test_main.cpp)，从 `forward_input` 跟到 `world.Step`，再对照输出。

| 看哪一行 | 应该看到什么 | 代码实际检查什么 |
| --- | --- | --- |
| `Pos` 与 `Ground / No-Tunnel` | 初始 Y 为 0.10 米，落到接近 0 的地面，从 `InAir` 变为 `OnGround` | 最低 Y 不低于 −0.001 米，且最终接地 |
| `Forward Progress` | 向 +Z 以 5 米/秒前进，每步约 0.0833 米。60 步约 5 米，180 步约 15 米 | 持续向前且最终 Z 大于 0.5 米 |
| `Final IEEE-754 Hex` 与 `Bit-Exact Replay` | 末尾显示坐标的十六进制编码和 `PASS` | 新建第二个世界重放相同输入，逐位比较两次终点的 X、Y、Z |

[构建配置](CMakeLists.txt)开启 `CROSS_PLATFORM_DETERMINISTIC`，关闭 `USE_FMADD`，并限制浮点优化。这个实验验证同一次运行中的两次重放。跨机器、跨编译器的一致性仍要用相应环境验证。

### 实验二 · 为什么已经走过的 12 步要再走一遍

```powershell
.\build\headless_bots.exe --prediction-check
```

1. 在 [VerifyPrediction](apps/headless_bots/test_main.cpp) 先看台阶、墙、30° 和 50° 斜坡，再看 `CheckRollback`。[PredictionSandbox::Step](apps/headless_bots/prediction_sandbox.hpp) 让上行和下行各延迟 6 步。
2. 本机走到第 **140** 步时，服务端正处理第 **134** 步的跳跃输入。测试只把服务端角色沿 X 横推 0.5 米。到本机第 **146** 步才收到第 134 步的确认，必须回到 134，再重演 135 至 146，共 **12 步**。
3. [ClientPredictor::Reconcile](core/src/client/client_predictor.cpp) 从 128 格历史中找同一步。位置误差达到 1 厘米，或建筑掩码、生命值等关键状态改变时，恢复权威状态。[SetCharacterState](core/src/world/sim_world.cpp) 让存活角色刷新 Jolt 接触，再用存下的指令追到当前步。
4. 物理位置已经纠正，显示偏移按 `exp(-20 × render_dt)` 逐帧缩小。累计偏移超过 2 米会直接清零。用 CLion 时也可打开 `.run/Prediction Check.run.xml` 配置。

**窗口里的 K 为什么没反应？** K 的横推只在 [FfiSandbox](apps/viewer/ffi_sandbox.hpp) 分支生效，默认单程延迟 2 步。该分支可以用绿色本机角色和半透明红色权威角色观察差异，F2 切换权威显示。资源和接口齐全时，默认鹿特丹局由 DLL 主持。要复现实验中的 12 步，请用上面的无窗口检查。

想亲眼看到 K 的效果，可以在临时目录里只放查看器和它的 DLL。查看器从程序目录的上一级查找地图，找不到就进入内置场景。下面的命令只复制程序，保留仓库原有的烘焙文件。

```powershell
$demo = Join-Path $env:TEMP ([guid]::NewGuid().ToString())
$bin = New-Item -ItemType Directory -Path (Join-Path $demo 'bin') -Force
$files = 'sim_viewer.exe', 'bf_core.dll', 'libgcc_s_seh-1.dll', 'libstdc++-6.dll', 'libwinpthread-1.dll'
foreach ($file in $files) {
    Copy-Item -LiteralPath (Join-Path .\build $file) -Destination $bin.FullName
}
& (Join-Path $bin.FullName 'sim_viewer.exe')
```

继续读多人代码时，先分清账号 ID 和槽号。平台用账号保存跨局战绩，独服用槽号索引本局数组。再看[64 人测试](apps/headless_bots/net_64p_check.cpp)如何先预热 180 步，再统计 600 步的耗时和分配次数。为什么先预热、怎样理解“零分配”，见[术语词典](docs/02_术语白话词典与核心设计决策.md)。
