"""在单次 UE 编辑器命令执行中，按顺序串联运行鹿特丹港区美术资产导入与材质生成脚本。"""
# 文件导读：鹿特丹港区资产一键构建入口脚本（供 UE 编辑器 Python 命令行调用）
# 执行顺序：
#   1. import_harbor.py        —— 导入港区贴图与静态网格道具
#   2. make_harbor_materials.py —— 生成建筑/路面/运河水面材质
#   3. import_burst.py          —— 复制砖石碎裂 Niagara 粒子模板
import runpy
from pathlib import Path

for script in ('import_harbor.py', 'make_harbor_materials.py', 'import_burst.py'):
    runpy.run_path(str(Path(__file__).with_name(script)), run_name='__main__')
