"""用 UE 的 PythonScript 命令行工具导入 fetch_harbor.py 准备好的原始资源。
这里需要编辑器提供的 unreal 模块。导入后 BfHarborPalette.inl 从 /Game/Harbor 读取贴图和模型。
"""
import unreal as u
from pathlib import Path
root=Path(u.Paths.convert_relative_path_to_full(u.Paths.project_dir()))/'ArtSource'/'Harbor'
assets=u.EditorAssetLibrary
tools=u.AssetToolsHelpers.get_asset_tools()
def ingest(file,dest):
    # 每次告诉编辑器原文件在哪里、放进哪个资源目录。保留已有资源，避免覆盖美术人员的调整。
    task=u.AssetImportTask()
    for k,v in dict(filename=str(file),destination_path=dest,automated=True,replace_existing=False,save=True).items():
        task.set_editor_property(k,v)
    tools.import_asset_tasks([task])
    for obj in task.get_objects():
        u.log('HARBOR_IMPORT '+obj.get_path_name())
        if isinstance(obj,u.Texture2D):
            # 表面颜色需要 sRGB 转换。法线和 ORM 的通道存放数值，转换会让材质读到错误的数据。
            if file.stem.endswith('_Normal'):
                obj.set_editor_property('compression_settings',u.TextureCompressionSettings.TC_NORMALMAP)
                obj.set_editor_property('srgb',False)
            elif file.stem.endswith('_ORM'):
                obj.set_editor_property('compression_settings',u.TextureCompressionSettings.TC_MASKS)
                obj.set_editor_property('srgb',False)
            elif file.stem.endswith('_Base'):
                obj.set_editor_property('compression_settings',u.TextureCompressionSettings.TC_DEFAULT)
                obj.set_editor_property('srgb',True)
            assets.save_loaded_asset(obj,False)
# /Game 是项目 Content 目录在 UE 里的名字。先导入贴图，再检查每个模型的配套二进制文件。
for f in sorted(root.glob('T_*')):
    if f.suffix in ('.jpg','.hdr') and not assets.does_asset_exist('/Game/Harbor/Maps/'+f.stem):
        ingest(f,'/Game/Harbor/Maps')
for f in sorted(root.glob('*/*.gltf')):
    dest='/Game/Harbor/Props/'+f.stem
    if f.with_suffix('.bin').exists() and not assets.list_assets(dest,True,False):
        ingest(f,dest)
for name in assets.list_assets('/Game/Harbor/Props',True,False):
    asset=assets.load_asset(name)
    if isinstance(asset,u.StaticMesh):
        u.log('HARBOR_MESH '+asset.get_path_name()+' '+str(asset.get_bounds().box_extent))
u.log('HARBOR_IMPORT_DONE')
