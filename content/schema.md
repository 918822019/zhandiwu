# 从源内容到游戏资源

改地图和游戏参数时，请编辑 `content/` 里的源文件。烘焙器会读取索引、检查数据，再生成游戏读取的二进制文件和方便人核对的 JSON 文件。直接编辑成品会导致它与源文件不一致，下次烘焙也会覆盖这些修改。

## 先跑一次

在仓库根目录打开 PowerShell。首次使用或改过烘焙器的 C++ 代码时，先配置和编译 Release 版本。

```powershell
cmake -S tools/baker -B out/build/baker
cmake --build out/build/baker --config Release
```

本轮只向 `out/build/baker/staged_cooked/` 写入成品。第一次演练时，先从只读样本目录复制旧地图、说明和两个动作包。以后改完源内容，从烘焙命令开始执行即可。每条命令成功后再执行下一条。

```powershell
$stage = "out\build\baker\staged_cooked"
New-Item -ItemType Directory -Force -Path $stage | Out-Null
foreach ($name in 'rotterdam_greybox.simmap','rotterdam_greybox.json','bf_tactical.simanim','bf_tactical_legacy.simanim') {
    Copy-Item -LiteralPath (Join-Path 'cooked_sim_data' $name) -Destination $stage
}
.\out\build\baker\Release\bf_asset_baker.exe --content content --out $stage --stats
python tools/baker/validate_cooked_assets.py $stage
.\out\build\baker\Release\test_core_asset_compat.exe $stage
```

`--stats` 在写入成功后列出各图的尺寸、数量、承重层数和文件大小。只看表格不会改动输出格式。需要给客户端打包时，在同一条烘焙命令末尾加 `--minify-json`。新生成的 JSON 会排成一行，字符串里的空格、中文和二进制内容保持原样。去掉该选项再烘焙即可恢复默认排版。

需要检查重复烘焙是否逐字节一致，或确认校验器能识别损坏文件时，再运行测试。

```powershell
ctest --test-dir out/build/baker -C Release --output-on-failure
```

**保护旧文件。** 请保留 `--content` 和 `--out`。内容模式默认保留已有的四份旧文件。在空目录中烘焙时，清单里的 `crc64_v1` 留空，并自动生成每秒 60 帧、每帧 10 根胶囊的七动作包 `bf_tactical.simanim`。在命令末尾加 `--with-anim` 可以刷新这一份动画，五动作兼容包仍保留。旧版的双参数场景命令会重写四个文件，只适合单独的预览目录。

## 找到要改的文件

| 源文件，相对于 `content/` | 负责的内容 | 生成的文件，相对于输出目录 |
| --- | --- | --- |
| `weapons/index.json` 和各武器 JSON | 按编号排列的游戏参数、双语文案和表现资源标识 | `weapons.simwep`、`weapons_catalog.json` |
| `maps/index.json` 和各地图的 `map.json` | 默认地图、名称、简介、主题、模式和精确出生点 | `maps_manifest.json` 和各地图文件 |
| `maps/<地图编号>/geometry.scene` | 地面、障碍物、建筑、据点和出生区 | `maps/<地图编号>.simmap`、`maps/<地图编号>.json` |
| `modes/index.json` 和各模式 JSON | 默认模式、票数、扣票与复活时间等规则 | `modes_catalog.json` |
| `factions/factions.json` | 两队的名称、配色、呼号和默认武器 | `factions_catalog.json` |
| `gadgets/gadgets.json` | 单选道具的编号、名称和说明 | `gadgets_catalog.json` |
| `perks/perks.json` | 多选技能的位号、掩码、名称和说明 | `perks_catalog.json` |

文件保存为 UTF-8。JSON 的键和字符串用双引号，数字和布尔值直接写，例如 `30` 和 `false`。同一对象内的键不能重复。JSON 不允许注释或末尾多余的逗号，`.scene` 可以用 `#` 写行内注释。

## 新增一把游戏武器

现有 8 条记录。编号 5 为精确射手步枪 `dmr_marksman`，编号 6 为战术卡宾枪 `carbine_cqb`，编号 7 为[战壕霰弹枪](weapons/07_trench_shotgun.json) `trench_shotgun`。它们复用已有的游戏外观和音效。原有 0 至 6 号源文件及打包记录保持不变。

1. 复制 `weapons/06_carbine_cqb.json`，在同一目录另存为 `08_training_variant.json`。保留原文件。
2. 新文件的 `id` 填 `8`，`slug` 填 `"training_variant"`。编号从 0 开始，连续且等于它在索引中的位置。短标识 `slug` 必须唯一，用 1 至 23 个小写英文字母、数字、下划线或连字符组成。
3. 更新 `name_*`、`short_*`、`summary_*` 的中英文文案。核对分类 `category`、外观 `visual_archetype` 和音效 `audio_profile`。二进制参数与清单使用同一份源数据。编号 0 至 4 的约定参数要保留，整个武器包最多 64 条记录。
4. 把文件名 `"08_training_variant.json"` 追加到 `weapons/index.json` 的 `weapons` 数组末尾。索引只写文件名。烘焙后在 `weapons_catalog.json` 中查找新标识，并运行独立校验。

模拟每秒走 60 步。例如 `reload_ticks` 填 120 表示 2 秒。`fire_interval_half_ticks` 用半步计数，每个模拟步减 2。`rpm_display` 只供界面显示。开关 `explosive` 为 `false` 时，`splash_radius_m` 必须为 0。各字段的单位和取值范围见[冻结契约第三节](../archive/autopilot/tasks/wave8a_contract.md)。

## 新增一张地图

索引至少保留两张图，默认图是 `rotterdam_greybox`。鹿特丹和港口靶场各有三个据点。[船坞货场](maps/dockyard_depot/geometry.scene)展示了五个据点、两座仓库、两座岗楼和六道斜坡。第四张图[战壕前哨](maps/trench_outpost/geometry.scene)长 104 米、宽 68 米，A、D 在两端的碉堡里，B、C 在南北两处开阔地。两条折线形战壕通往中央观察台下方，坡道通往台顶。

1. 复制整个 `maps/proving_ground/` 目录，例如命名为 `maps/quay/`。将新目录里的 `map.json` 的 `map_id` 设为 `"quay"`。修改双语名称和简介。新地图的 `legacy_v1_path` 填空字符串 `""`。
2. 设置主题 `theme_id` 和默认模式 `default_mode`。地图、主题、模式标识使用 1 至 64 个小写英文字母、数字、下划线或连字符。模式必须已经登记在 `modes/index.json` 引用的文件里。
3. 编辑 `geometry.scene`。先确定地面，再布置碰撞体、旗点和两队出生区。下面的例子截取自港口靶场。

```text
# 盒体一行依次写名称、中心 XYZ、半尺寸 XYZ，单位是厘米。
box range_floor 0 0 -49 3600 3600 50
# 据点一行依次写名称、中心 XYZ、半径。
flag A -1500 -800 1 600
# 出生区一行依次写队伍、中心 XYZ、半尺寸 XYZ。
spawn 0 -3000 0 1 350 550 100
```

4. 在 `map.json` 的 `local_spawns_sim_m` 中填写每个角色的精确出生点，例如 `{ "team": 0, "pos_sim_m": [-1.5, 0.1, -28] }`。按 0、1 两队交替排列，给角色留出站立空间，脚下要有支撑。靶场的地面高 0.01 米，出生时脚底高 0.1 米。
5. 在 `maps/index.json` 的 `maps` 数组末尾追加目录名 `"quay"`。保留 `default_map_id` 指向已登记的地图。烘焙后先查看 `maps_manifest.json`，再打开 `maps/quay.json` 核对几何和 `local_spawns`。

### 给角色留出站立空间

每图放 1 至 8 个名称互不重复的据点，名字用 1 至 16 个 UTF-8 字节。烘焙器和 Python 校验器都会沿标记中心的竖线寻找固定地面，包括斜坡在该点的真实高度。可破坏构件不能充当地面，以免楼塌后角色出生在空中。

- 据点沿用旧图的容差，中心可以低于地面最多 2 厘米，也可以高出最多 11 厘米。上方要留出 1.80 米的空间。
- 精确出生点表示脚底中心，允许离地 0 至 11 厘米。平地建议留 10 厘米。角色占用半径 0.35 米、高 1.80 米的竖直圆柱，和墙、柱、楼板或坡面相切可以通过，穿进去就会报错。上坡那一侧也要检查。
- 例如看到 `local spawn 8 blocked by cover_A_2`，打开该图的 `map.json`，从 0 数到第 8 号，也就是第 9 条。再到场景或审阅文件中查找 `cover_A_2`。鹿特丹这个旧点距墙仅 0.10 米，新源文件已将模拟 X 从 −8 米移至 −9 米。原地图地形和出生区保持不变。

### 看懂审阅文件的 summary

打开 `maps/trench_outpost.json`。在 `summary` 里，`bounds_min_m` 和 `bounds_max_m` 是包住所有固定物体和建筑构件的两个对角点，按模拟 X、Y、Z 排列，单位是米。两者相减可得宽、高、长，地板厚度也算在高度内。`max_support_depth` 从地基第 1 层逐层向上计数，取所有建筑中最大的层数，无建筑时为 0。`rotated_box_count` 统计角度非零的盒子，`hull_count` 包括斜坡和按凸包保存的物体。这些数字由烘焙器生成，无需填进源文件。

### 两套坐标的换算

`.scene` 使用 UE 厘米坐标，Z 朝上。`pos_sim_m` 使用核心米制坐标，Y 朝上。把轴顺序调好后再换单位，半尺寸也按同样的方法换算。半径只换单位。

| 方向 | 换算公式 | 示例 |
| --- | --- | --- |
| UE 厘米到核心米 | `(X, Y, Z) → (Y, Z, X) / 100` | `(-2800, -150, 10) → (-1.5, 0.1, -28)` |
| 核心米到 UE 厘米 | `(x, y, z) → (z, x, y) × 100` | `(-1.5, 0.1, -28) → (-2800, -150, 10)` |

### 布置地面和可破坏建筑

- 上例地板的半宽为 3600 厘米，全宽为 72 米。顶面高度是中心高度加半高，即 `-49 + 50 = 1` 厘米。放在地板上的柱子底面也应在此高度。
- `box` 和 `hullbox` 表示固定障碍物。两者写法相同，后者会把八个角保存为凸包顶点。每张图最多 128 个固定物体、16 栋建筑、8 个据点、16 个出生区、64 个精确出生点。
- `building north_bunker 1` 开始一栋楼，最后的 `1` 表示地面高 1 厘米。到 `end` 之间，每行 `piece` 或 `hullpiece` 是一个可破坏构件。每栋有 1 至 64 件，按行序从 0 编号。
- 柱底接地，梁底贴柱顶，楼板贴梁顶。上下两块从正上方看要有重叠面积，只碰到侧边无法承重。遇到 `building has unsupported pieces` 时，从悬空部件向下检查，直到能一路找到地面。

### 倾斜盒子、斜坡与模板

`box` 和 `piece` 可以在三个半尺寸后追加 `rot_z_deg`，范围为 −360 到 360 度，省略时为 0。角度沿用模拟核心的 Z 轴，换回 UE 对应 X 轴。正角度让 UE 的正 Y 一侧抬高。审阅文件保留旋转后的顶点，非零角度另记为 `rotation_z_degrees`。

`wedge` 使用相同的中心和半尺寸，末尾写上坡方向 `+x`、`-x`、`+y` 或 `-y`，方向按 UE 坐标读。下例的坡脚在 X 为 −300 厘米处，坡顶在 X 为 300 厘米处，高 120 厘米。

```text
wedge ramp 0 0 60 300 150 60 +x
box tipped 0 600 136.60254 260 100 100 30

# 定义时只记住两段矮墙，放置时才生成实际物体。
template pair
box left 0 -180 45 20 120 45
box right 0 180 45 20 120 45
end
place pair west_ -1200 0 0
place pair east_ 1200 0 0
```

`place` 依次写已定义的模板名、名称前缀和三个方向的厘米偏移。前缀原样拼接，例子中第一段墙叫 `west_left`。模板可包含静态物体和完整的楼，每栋楼要单独写 `end`。也可只定义一组 `piece` 或 `hullpiece`，随后在 `building` 内放置。两类内容不能混在同一模板里。模板内不嵌套模板或 `place`，据点与出生区单独写在外面。

## 模式与阵营

标准征服每队 200 票，快速征服每队 100 票。[硬核征服](modes/conquest_hardcore.json)每队 150 票，开启友军伤害，每 45 步扣票，复活等待 180 步，重新部署等待 60 步，小队上限 4 人。据点半径为 6 米。新增模式时复制一份模式文件，修改唯一的 `id`，再将文件名追加到模式索引。地图和模式中引用的默认编号都要存在。

阵营按 `team_id` 分成蓝方 0 和红方 1。三组颜色分别用于服装、强调色和旗灯，每组都按红、绿、蓝顺序写三个 0 至 255 的整数。小队呼号的中英文数组一一对应。修改 `default_weapon_id` 前，先确认对应的武器已经登记。

## 道具与技能

源文件分别用 `gadgets` 和 `perks` 数组保存四条记录。每条都要有 `slug`、`name_zh`、`name_en`、`summary_zh` 和 `summary_en`。编号、短标识和双语名称要与[跨端契约](../archive/autopilot/tasks/wave10_contract.md)一致，说明不能为空。输出格式分别为 `GADGETS_CATALOG v1` 和 `PERKS_CATALOG v1`。旧工程可以缺少其中任一目录，已有目录里必须放对应的 JSON。

| 道具 id | 道具 | 技能 bit | 技能 mask | 技能 |
| ---: | --- | ---: | ---: | --- |
| 0 | 医疗包 `medkit` | 0 | 1 | 快速换弹 `fast_reload` |
| 1 | 弹药箱 `ammo_crate` | 1 | 2 | 防爆护甲 `flak_armor` |
| 2 | 破片手雷 `frag_grenade` | 2 | 4 | 快速恢复 `quick_regen` |
| 3 | 烟雾弹 `smoke_grenade` | 3 | 8 | 疾行突击 `sprint_boost` |

道具用 `gadget_id` 单选。技能每项占一位，`mask = 1 << bit`。例如同时选择快速换弹和快速恢复，`perk_flags = 1 | 4 = 5`。不选技能时填 0。
