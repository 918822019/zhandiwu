# BfClient 四张地图、界面与截图验收

普通 PIE（在编辑器内试玩）会直接进入对局。按 **Esc** 打开或收起菜单，按住 **Tab** 查看计分板，**Q** 切换队友，按住 **V** 打开通讯轮盘，按 **G** 使用道具，**F9** 展开或收起遥测。首次启动时遥测默认收起。侧栏和设置页都能切换中英文。独立客户端也可用 **F8** 切换语言，PIE 把这个按键留给编辑器。

## 从哪里读代码

进入关卡时，`BfShellGameMode.cpp` 指定玩家角色（Pawn）和画面信息层（HUD），并检查关卡中有没有场景导演。导演是放在场景里的一个 Actor，负责驱动模拟核心，把一帧数据交给角色和画面。玩家按 Esc 时，`BfFirstPersonPawn.cpp` 的 `SetMenuOpen` 处理焦点、鼠标和按键状态。关闭菜单后恢复第一人称操作。

| 想调整的内容 | 在 `Source/BfClient/Private/` 中找 |
| --- | --- |
| 地图解码、坐标换算和可破坏墙块 | [BfBattlefield.cpp](Source/BfClient/Private/BfBattlefield.cpp) 与 [共享读取器](../shared/include/bf_format/smap_format.hpp) |
| 斜坡网格、靶场地坪与掩体 | [BfWedgeMesh.cpp](Source/BfClient/Private/BfWedgeMesh.cpp) 与 [BfMapThemeTrainingRange.cpp](Source/BfClient/Private/BfMapThemeTrainingRange.cpp) |
| 顶部票数、旗点、主绘制顺序与遥测 | [BfTacticalHUD.cpp](Source/BfClient/Private/BfTacticalHUD.cpp) |
| 播报、右下装备和队员、地图、计分板 | [BfHudCombat.cpp](Source/BfClient/Private/BfHudCombat.cpp)、[BfHudKit.cpp](Source/BfClient/Private/BfHudKit.cpp)、[BfHudMap.cpp](Source/BfClient/Private/BfHudMap.cpp)、[BfHudScoreboard.cpp](Source/BfClient/Private/BfHudScoreboard.cpp) |
| 菜单导航、卡片、滚动区域和底栏 | [SBfGameMenuOverlay.cpp](Source/BfClient/Private/SBfGameMenuOverlay.cpp) 与 [BfMenuWidgets.h](Source/BfClient/Private/BfMenuWidgets.h) |
| 当前对局与直连、大厅与配装、生涯战绩、系统设置 | [BfMenuPlay.cpp](Source/BfClient/Private/BfMenuPlay.cpp)、[BfMenuLobby.cpp](Source/BfClient/Private/BfMenuLobby.cpp)、[BfMenuCareer.cpp](Source/BfClient/Private/BfMenuCareer.cpp)、[BfMenuSettings.cpp](Source/BfClient/Private/BfMenuSettings.cpp) |
| 按钮、滚动条、输入框、颜色和字体 | [BfSlateStyle.cpp](Source/BfClient/Private/BfSlateStyle.cpp) 与 [BfLanguage.cpp](Source/BfClient/Private/BfLanguage.cpp) |

菜单用 Slate 组装控件，四个页面各自编译。客户端源文件目录中没有 `.inl` 文件。每页保留独立的滚动位置，切换语言时只更新显示的文字。生涯页使用平台返回的场次、胜负、击杀、死亡和爆头等数据计算汇总指标。近期对局与排行榜由大厅客户端异步刷新。

战斗 HUD 用 UCanvas 逐帧绘制。它和菜单共用一个运行时 UFont，内部登记了五种 Roboto 字形和中文回退字体 DroidSansFallback。引擎清理无用对象时会保留 RootSet 里的字体。若能量出字宽却画不出字，先检查传入画布的字体信息能否找到这个 UFont。

## 在 PowerShell 里复查

从仓库根目录运行，使用主流程已经编好的核心 DLL 和烘焙数据。先检查两个冻结的头文件、共享读取器和源码结构，再直接调用 UE 5.8 的构建工具。

```powershell
$expected = '2421A73C699F781A959B5B474F0CDE9A4C28D68EEC4B4C2401355DF37C041454'
foreach ($header in 'core\include\sim_ffi.h', 'ue_client\Source\BfClient\Public\sim_ffi_c_abi.h') {
    if ((Get-FileHash $header -Algorithm SHA256).Hash -ne $expected) { throw "ABI modified! $header" }
}
if (Get-ChildItem ue_client\Source\BfClient -Recurse -Filter *.inl) { throw "Found .inl files!" }
if (-not (Select-String -Path ue_client\Source\BfClient\Private\BfBattlefield.cpp -Pattern 'bf_format/smap_format\.hpp' -Quiet)) {
    throw "Missing shared SMAP reader!"
}

$localSDK = Join-Path (Resolve-Path .).Path 'build\ue58-tools'
if (Test-Path (Join-Path $localSDK 'HostWin64\Win64\VS2022')) { $env:UE_SDKS_ROOT = $localSDK }
$project = (Resolve-Path .\ue_client\BfClient.uproject).Path
& 'E:\UE_5.8\Engine\Build\BatchFiles\Build.bat' BfClientEditor Win64 Development "-Project=$project" -WaitMutex -NoHotReloadFromIDE
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
```

运行下列命令时要保留图形设备和正常渲染器。不要加 `-nullrhi` 或强制打开菜单的 `-BfMainMenu`。工程位置不同时，请替换引号内的完整工程路径。退出码和本次日志都要检查，七项测试应分别出现一次成功记录。

```powershell
& 'E:\UE_5.8\Engine\Binaries\Win64\UnrealEditor-Cmd.exe' --% "E:\code\phase1_jolt_character_core\ue_client\BfClient.uproject" -unattended -nop4 -nosplash -ExecCmds="Automation RunTests BfClient.PIE.Rotterdam+BfClient.PIE.VerticalLook+BfClient.PIE.Menu+BfClient.PIE.Redeploy+BfClient.PIE.MultiMapAndWeapon+BfClient.PIE.OverlaysAndControls+BfBaker.MapExport" -TestExit="Automation Test Queue Empty"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$hits = Select-String -Path .\ue_client\Saved\Logs\BfClient.log -Pattern 'Test Completed.*Result=\{Success\}.*Path=\{(BfClient\.PIE\.|BfBaker\.MapExport)'
if ($hits.Count -lt 7) { Write-Error "Expected >= 7 passing automation tests, got $($hits.Count)"; exit 1 }
$hits | ForEach-Object { $_.Line }
```

| 测试 | 验收重点 |
| --- | --- |
| `BfClient.PIE.Menu` | 申请独立的 1280 × 720 试玩窗口，等本地预测步数达到 30，打开菜单，等八帧，再检查菜单和四个导航按钮。Slate 连同背景模糊一起截入 [Rotterdam-Menu-PIE.png](Saved/Verification/Rotterdam-Menu-PIE.png)，最后关菜单并结束试玩。 |
| `BfClient.PIE.Rotterdam` | 从真实游戏画面读取蓝红票数条并保存 [Rotterdam-PIE.png](Saved/Verification/Rotterdam-PIE.png)，随后检查移动、鼠标左右键和 F9。票数条只按视口缩放，采样范围为纵向 51 至 54、中心左右各 12 至 118 个布局单位。 |
| `BfClient.PIE.VerticalLook` | 八个装备槽分别检查普通视角、开镜状态的向上和向下输入，共 32 组。 |
| `BfClient.PIE.Redeploy` | 主动重部署、回看、选点、倒计时、菜单焦点、满血复活和镜头恢复。保存 [倒地画面](Saved/Verification/Rotterdam-Killcam-PIE.png) 和 [部署画面](Saved/Verification/Rotterdam-Deploy-PIE.png)。 |
| `BfClient.PIE.MultiMapAndWeapon` | 依次进入鹿特丹港区 → [港口靶场](Saved/Verification/ProvingGround-PIE.png) → [船坞货场](Saved/Verification/DockyardDepot-PIE.png) → [战壕前哨](Saved/Verification/TrenchOutpost-PIE.png) → 鹿特丹港区。逐槽比对八项目录与核心数据，检查第五槽部署、第八槽切换与返回港区时的场景清理。 |
| `BfClient.PIE.OverlaysAndControls` | 检查合成采样与独立静音，用离线示例验证配装、房间、票据和排行榜解析。按 G 前后从右下角文字区读取绿色就绪提示和冰蓝色倒计时，松键后检查剩余时间继续减少。模拟 Tab、M、V、双向滚轮和切换开镜，核对真实模型显隐。读写 `Saved` 下的独立临时配置，点击设置页的恢复默认按钮，确认两个地址和账号均保留。 |
| `BfBaker.MapExport` | 在预览世界里创建旗点和出生点，导出 SMAP v1、v2 及配套 JSON。逐字节比对共享编码器输出。每次使用 `Saved/Verification/BfBaker` 下的新子目录。 |

换图时先等新对局收到输入确认，再核对数据。下表的建筑数来自实时对局，斜坡和斜放掩体数来自已经注册的场景实例。

| 地图 | 旗点 | 建筑 | 斜坡 | 斜放掩体 |
| --- | ---: | ---: | ---: | ---: |
| 鹿特丹港区 | 3 | 4 | 0 | 0 |
| 港口靶场 | 3 | 2 | 0 | 0 |
| 船坞货场 | 5 | 4 | 6 | 4 |
| 战壕前哨 | 4 | 3 | 10 | 8 |

两张新图的场地底板都应只有一块。测试会把楔形网格的坡脚和坡顶变换到场景坐标，抽查两个互相垂直的上坡方向、坡宽和高差。模拟角度为 +30° 时，局部向右的单位向量应向上抬 0.5，−30° 时应向下倾 0.5。战壕拐角的高台属于掩体，应保留原尺寸。

需要双语菜单截图时，在编辑器命令的 `-nosplash` 后追加 `-BfMenuGallery`，部署画面可再加 `-BfDeployGallery`。菜单测试会依次点击四个导航按钮并切换一次内存中的语言，在 `Saved/Verification` 额外生成 `Menu-页面-zh.png` 和 `Menu-页面-en.png`。测试结束会恢复原语言，不保存偏好，也不登录平台。

## 补充手工检查

- 在 1280 × 720 窗口中分别查看中英文的[系统设置](Saved/Verification/Menu-Settings-zh.png)和[大厅](Saved/Verification/Menu-Lobby-en.png)。无需滚动就能看到设置页的应用与重置按钮，以及大厅的匹配按钮。检查长英文按钮、输入框、侧栏与固定底栏是否互相遮挡。
- 房间或战绩列表超过一屏时，在正文区域滚动鼠标滚轮，侧栏和底栏应留在原位，装备不应切换。活跃房间列表滚到底后，继续向下滚动应能看到军械库内的道具和技能。
- 在隔离测试平台上登录，选择模式、道具和多项技能，保存后重新登录核对。检查房间快捷填址、就绪票据退出、联机赛后返回大厅、排行榜和退出登录。六项离线试玩不会写入真实平台数据库。
- 在提供更多据点的地图上，核对 A 至 H 与地图的实际据点数一致。部署编码 0 表示大本营，1 至 6 表示旗点，7 表示小队。第七、第八个旗点仅供定位。占点提示优先使用各自的地图半径。
- 核对局内计时、积分排序、阵亡队友灰显和个人获奖名称。切换两种语言，检查大本营、空格键、延迟单位、房间人数和错误提示。
- 将音效调到零，确认风声和水声仍在，再单独关闭环境声。检查 30 点及以下存活时的心跳、占点和赛果提示。观察四张地图上的碎块颜色、本机短暂枪口光与远处的粗曳光。
- 冻结的渲染视图没有逐条弹迹类型和落地标志。客户端按轨迹步距和目录速度估计远端爆炸物，按脚底下降后高度趋稳估计落地。截短的轨迹或高度突变可能造成误判，这些判断只影响声音与画面。

## 港区文件为什么保留

- `BfRenderDirectorActor.cpp` 创建 `UBfHarborFX`，每帧调用 `Present`。`BfHarborFX.cpp` 与 `BfHarborAudio.cpp` 各自编译，音频线程从队列取事件，生成左右声道的声音。
- `BfFirstPersonArms.cpp` 与 `BfFigures.cpp` 共用 `BfTailoring.h/.cpp` 提供的网格和关节位置计算。它们通过 C++ 创建和复用形状。
- `Tools/fetch_harbor.py` 准备 `ArtSource/Harbor`，`Tools/import_harbor.py` 由 UE 的 PythonScript 命令行工具执行，生成 `Content/Harbor` 下的资源。运行时 `BfHarborPalette.cpp` 和 `BfHarborLight.cpp` 通过 `/Game/Harbor` 加载这些资源。现有资源齐全时，日常编译和截图无需重新下载或导入。
