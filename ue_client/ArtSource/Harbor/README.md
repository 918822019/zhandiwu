# 鹿特丹港区美术来源与重建

此目录保存从 [Poly Haven](https://polyhaven.com/) 下载的原始材质、模型、HDRI 以及供本地检查哈希的文件记录。下列美术资产按 [CC0](https://polyhaven.com/license) 提供。UE 引擎内容、Niagara 模板和本项目代码另有各自的许可。游戏只依赖已经导入到 `Content/Harbor` 的资产，运行时不联网下载素材。

## 表面贴图

- [cobblestone_05](https://polyhaven.com/a/cobblestone_05)
- [red_brick_03](https://polyhaven.com/a/red_brick_03)
- [concrete_wall_004](https://polyhaven.com/a/concrete_wall_004)
- [cobblestone_embedded_asphalt](https://polyhaven.com/a/cobblestone_embedded_asphalt)
- [rough_plaster_broken](https://polyhaven.com/a/rough_plaster_broken)
- [grey_roof_tiles](https://polyhaven.com/a/grey_roof_tiles)
- [worn_planks](https://polyhaven.com/a/worn_planks)
- [rusty_metal_03](https://polyhaven.com/a/rusty_metal_03)

## 道具模型

- [wooden_crate_01](https://polyhaven.com/a/wooden_crate_01)
- [barrel_03](https://polyhaven.com/a/barrel_03)
- [street_lamp_01](https://polyhaven.com/a/street_lamp_01)
- [cement_bag](https://polyhaven.com/a/cement_bag)
- [fire_hydrant](https://polyhaven.com/a/fire_hydrant)
- [painted_wooden_bench](https://polyhaven.com/a/painted_wooden_bench)
- [dead_tree_trunk](https://polyhaven.com/a/dead_tree_trunk)

## 4K 环境光照与天空

- [industrial_sunset_02](https://polyhaven.com/a/industrial_sunset_02)
- [kloofendal_48d_partly_cloudy_puresky](https://polyhaven.com/a/kloofendal_48d_partly_cloudy_puresky)

## 在本机重新生成

从仓库根目录运行以下 PowerShell 命令。首次导入前应先编译 BfClientEditor，关闭打开资产的编辑器。原始素材已存在时可跳过下载。脚本会复用相同路径的模型与贴图，重建七个 M_ 材质的节点图并保存，请先备份在这些材质上做的手工修改。

```powershell
python ue_client/Tools/fetch_harbor.py
$project = (Resolve-Path ue_client/BfClient.uproject).Path
$script = (Resolve-Path ue_client/Tools/build_harbor.py).Path
& 'E:\UE_5.8\Engine\Binaries\Win64\UnrealEditor-Cmd.exe' $project -run=pythonscript "-script=$script" -EnablePlugins=PythonScriptPlugin -nullrhi -unattended -nosplash -nosound -NoLiveCoding -stdout
```

材质使用 DirectX 法线，ORM 三通道依次表示环境遮蔽、粗糙度与金属度。`M_Sky` 将远景和云层合成，天空光与水面反射以工业港区全景为基准。`NS_MasonryBurst` 从本机 UE 5.8 自带的 Niagara SimpleExplosion 模板派生。倒塌事件的冷却时间在渲染导演里控制，细碎的瓦砾仍由港区粒子池处理。

## 运行与检查

游戏世界由 `rotterdam_greybox.simmap` 和核心 DLL 驱动。四栋可破坏建筑的装饰跟随对应墙块消失。远景排屋、路灯及道具没有附加阻挡体。第一人称和士兵的轮廓、关节动画及混音均由本项目代码生成。

编辑器自动化组 `BfClient.PIE` 同时检查菜单、对局、垂直视角。附加 `-BfMenuGallery` 可以截取中英文四页菜单，附加 `-BfHarborPreview` 可把对局截图推迟到预测步 330。结果图保存在 `Saved/Verification`。UE 编辑器内使用菜单语言按钮，独立游戏也支持 F8。
