"""在 UE 编辑器中复制引擎自带的简单爆炸粒子，作为鹿特丹墙体坍塌砖石飞溅特效资产。"""
# 文件导读：生成 /Game/Harbor/NS_MasonryBurst 砖石爆裂粒子资产（供 build_harbor.py 调用）
# 逻辑：若目标资产尚不存在，则从引擎内置 Niagara 模板复制一份并保存。
import unreal as u

e = u.EditorAssetLibrary
src = '/Niagara/DefaultAssets/Templates/Systems/SimpleExplosion'  # UE 内置粒子模板路径
dst = '/Game/Harbor/NS_MasonryBurst'                              # 本项目港区粒子保存路径

if not e.does_asset_exist(dst):
    template = u.load_object(None, src + '.SimpleExplosion')
    assert isinstance(template, u.NiagaraSystem), src
    # 复制模板到 /Game/Harbor 目录并落盘保存，供客户端墙体破坏时播放碎屑特效。
    a = u.AssetToolsHelpers.get_asset_tools().duplicate_asset('NS_MasonryBurst', '/Game/Harbor', template)
    assert a is not None
    u.log('HARBOR_NIAGARA ' + str(a))
    assert e.save_loaded_asset(a, False)
