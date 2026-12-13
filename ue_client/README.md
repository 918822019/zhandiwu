# BfClient 第一人称客户端

本页介绍 UE 5.8.4 编辑器试玩版。已有的 [Windows 独立版](../dist/BfClient_Win64/Windows/BfClient.exe) 仍是之前打包的版本。港区使用随包附带的地表、道具与环境光照资源，来源及重建步骤见[港区美术说明](ArtSource/Harbor/README.md)。

打开本目录的 `BfClient.uproject`，在 UE 编辑器工具栏点 **Play**。工程默认打开引擎的空白 Entry 地图。进入游戏后，GameMode 会创建战场、玩家和 HUD，编辑模式中的空白视口是正常的。

默认对局有 1 名玩家、15 名 AI、3 个旗点和每队 200 张兵力票。模拟以 60 Hz 运行在 `bf_core.dll` 内，输入、碰撞、命中、破坏、AI 和战术 HUD 使用同一个本地战局。无需启动服务器。打开菜单会暂停本地对局，联机房间仍按服务器时间推进。

首次启动使用简体中文。按 **Esc**，在菜单顶部或设置页选择 **中文 / English**，菜单和战斗 HUD 会立即切换。独立版也支持按 **F8** 随时切换。语言选择自动写入游戏目录下的 `Saved/Config/BfUserSettings.ini`，无需重开对局或额外点击保存。编辑器 PIE 保留 F8 原有的弹出功能，请使用菜单切换。

| 操作 | 按键 |
| --- | --- |
| 移动、转向 | WASD、鼠标 |
| 射击、瞄准、换弹 | 左键、按住右键、R |
| 跳跃、蹲下、冲刺、滑铲 | 空格、左 Ctrl、左 Shift、C |
| 按目录顺序选择装备 | 数字键 1 至 8，也可向上或向下滚动鼠标滚轮循环选择 |
| 使用当前战术道具 | 按 G，右下角的绿色“就绪”变成冰蓝色的剩余秒数 |
| 查看计分板、打开战术地图、缩放小地图 | 按住 Tab、按 M、按 N |
| 通讯轮盘 | 按住 V，移动鼠标选择，松开或单击确认 |
| 手动重新部署 | 在菜单申请，倒地后按空格跳过回看，选好位置与装备再按空格确认 |
| 切换到存活的小队成员 | Q |
| 打开或关闭菜单 | Esc |
| 切换简体中文与英文（独立版） | F8 |
| 展开或收起调试面板 | F9 |
| 释放鼠标、结束 PIE | Shift + F1、编辑器的停止按钮 |

## 四张地图与八种装备

| 地图 | 据点 | 可破坏建筑 | 试玩时可以观察 |
| --- | ---: | ---: | --- |
| 鹿特丹港区（Rotterdam Harbor） | 3 | 4 | 默认战场，运河两岸有三座桥 |
| 港口靶场（Coastal Proving Ground） | 3 | 2 | 外墙靶面与普通水泥墙的命中反馈不同 |
| 船坞货场（Dockyard Depot） | 5 | 4 | 4 个倾斜货箱，6 条通往装卸台和楼面的坡道 |
| 战壕前哨（Trench Outpost） | 4 | 3 | 8 块倾斜挡板，10 条通往土堤和观察台的坡道 |

四张地图共用八个装备槽。按 G 后松开，右下角的道具栏会继续倒数。本地默认道具的冷却时间为 12 秒。界面按本地模拟步数估算剩余时间，联机时实际使用结果由服务器决定。

地图文件里的坐标以米为单位，Y 轴向上。[场景搭建代码](Source/BfClient/Private/BfBattlefield.cpp) 调用[共享 SMAP 读取器](../shared/include/bf_format/smap_format.hpp) 校验并读取地图，再按 `(Z, X, Y) × 100` 转为 UE 厘米。模拟绕 Z 轴的正转角在 UE 中绕 X 轴，让本地右侧向上抬。六个角的坡道共用[楔形网格](Source/BfClient/Private/BfWedgeMesh.cpp)，每个实例按高边方向、坡道水平长度、宽度和高度摆放。碰撞仍由核心中的 Jolt 处理。

## 画面、操作与声音

在 **Esc → 系统设置** 中选择反转鼠标纵轴、切换式开镜和切换式蹲伏。默认需要按住右键或左 Ctrl。准星可选经典、紧凑、十字点。开火会短暂扩大准星，停止后逐渐收回。完全开镜时，狙击镜标线接替手持模型。受击和近处建筑坍塌会让镜头轻微晃动。

帧率上限可选不限、60、120、144、240 帧/秒，垂直同步单独控制。独立游戏支持无边框、窗口、全屏。编辑器试玩保留原来的窗口模式。点击 **应用并保存** 后下次启动继续使用。**恢复默认** 保留语言、平台地址、直连地址和用户名。登录和直连会单独记住联机信息，不会写入密码或登录令牌。

总音量控制全部声音，音效控制战斗、脚步和提示音，环境音量单独控制风声和水声，默认 85%。关闭音效仍能听到环境声。击杀确认、占点、胜负、换装和低血量心跳等提示由客户端合成。

## 联机、部署与战绩

1. 打开 **大厅**，填写平台地址并登录。大厅与生涯会刷新房间、近期对局和排行榜。活跃房间的快捷按钮可填入直连地址，实际进入受限房间仍需有效票据。
2. 在军械库选择主武器、一个战术道具和任意组合的被动技能，点击 **保存配装**。道具和技能目录缺失时，界面分别使用内置的四项默认数据。平台和服务器决定最终生效的配装。
3. 选择地图和模式再匹配。已就绪的票据卡住时使用 **离开匹配**。联机结算后可返回大厅重新匹配，或主动选择本地试玩。**退出登录** 会清空本地会话。
4. 计分板按战术积分从高到低排列。每次击杀加 100 分，爆头额外加 25 分，占点加 250 分，拆楼加 75 分。地图最多显示八个据点，其中前六个可按归属和争夺状态部署。另外两个部署编号留给大本营与小队。

## 在本机重新构建

先确认仓库中已有 `build\bf_core.dll` 和完整的 `cooked_sim_data\`。在仓库根目录打开 PowerShell，直接调用 UE 构建工具。客户端和烘焙插件各自在模块配置里登记了 `shared/include`，无需手动传入头文件路径。

```powershell
$localSDK = Join-Path (Resolve-Path .).Path 'build\ue58-tools'
if (Test-Path (Join-Path $localSDK 'HostWin64\Win64\VS2022')) { $env:UE_SDKS_ROOT = $localSDK }
$project = (Resolve-Path .\ue_client\BfClient.uproject).Path
& 'E:\UE_5.8\Engine\Build\BatchFiles\Build.bat' BfClientEditor Win64 Development "-Project=$project" -WaitMutex -NoHotReloadFromIDE
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
```

构建时，[BfClient.Build.cs](Source/BfClient/BfClient.Build.cs) 登记已有核心 DLL、相邻的 MinGW 运行库和烘焙数据。UE 将文件部署到 `ue_client\Binaries\Win64`，保留 `cooked_sim_data` 的子目录。这里直接使用主流程提供的文件，跳过会重新编译核心的 `build_ue5_client.ps1`。

## 编辑器回归测试

在编辑器的 Session Frontend → Automation 中运行 `BfClient.PIE` 下的六项测试和 `BfBaker.MapExport`。试玩测试需要实际的图形设备。命令、截图路径和手工检查项目见[界面与截图验收](UI_Verification.md)。
