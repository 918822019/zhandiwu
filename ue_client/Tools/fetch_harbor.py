"""港区美术资源的准备步骤。用普通 Python 下载原始文件到 ArtSource/Harbor，
再由编辑器运行 import_harbor.py 导入工程。启动游戏时不需要联网执行这个脚本。
"""
from pathlib import Path
import json,concurrent.futures as cf,urllib.request as req,time,hashlib
root=Path(__file__).resolve().parents[1]/"ArtSource"/"Harbor"
root.mkdir(exist_ok=True,parents=True)
def fetch(url,out,md5=None):
    # 已下载且校验值匹配的文件可以复用，意外中断后再次运行时只补缺失或损坏的文件。
    if out.exists() and (not md5 or hashlib.md5(out.read_bytes()).hexdigest()==md5): return out
    for retry in range(3):
        try:
            with req.urlopen(req.Request(url,headers={'User-Agent':'BfClientHarbor/1.0 (UE local asset import)'}),timeout=40) as r:
                data=r.read()
            if md5:assert hashlib.md5(data).hexdigest()==md5
            out.parent.mkdir(exist_ok=True,parents=True)
            out.write_bytes(data)
            return out
        except Exception as e:
            if retry==2:print(out,e,flush=True);raise
            time.sleep(1)
def records(name):
    p=fetch('https://api.polyhaven.com/files/'+name,root/(name+'.json'))
    return json.loads(p.read_text())
def tex(name):
    # Base 是表面底色，Normal 记录表面凹凸方向，ORM 在一张图中存放遮蔽、粗糙度和金属度。
    # 文件名后缀要与导入脚本一致，这样编辑器才能为各类贴图选对颜色空间。
    files=records(name)
    for channel,tag in [('Diffuse','Base'),('nor_dx','Normal'),('arm','ORM')]:
        f=files[channel]['2k' if name in ['cobblestone_05','cobblestone_embedded_asphalt','red_brick_03'] else '1k']['jpg']
        fetch(f['url'],root/('T_'+name+'_'+tag+'.jpg'),f['md5'])
    print('surface',name, flush=True)
def mesh(name):
    # glTF 文件会引用同目录下的模型数据和纹理，下载时保留它们之间的相对路径。
    files=records(name)
    f=files['gltf']['1k']['gltf']
    dest=root/name
    fetch(f['url'],dest/(name+'.gltf'),f['md5'])
    for path,s in f['include'].items():
        if '..' in path or ':' in path or path.startswith('/'):raise ValueError(path)
        fetch(s['url'],dest/path,s['md5'])
    print("model",name,flush=True)
def sky(name):
    f=records(name)['hdri']['4k']['hdr']
    fetch(f['url'],root/('T_'+name+'.hdr'),f['md5'])
    print('sky',name,flush=True)
if __name__=='__main__':
    with cf.ThreadPoolExecutor(6) as pool:
        tasks=[pool.submit(tex,name) for name in ['cobblestone_05','red_brick_03','concrete_wall_004','cobblestone_embedded_asphalt','rough_plaster_broken','grey_roof_tiles','worn_planks','rusty_metal_03']]
        tasks+=[pool.submit(sky,name) for name in ['industrial_sunset_02','kloofendal_48d_partly_cloudy_puresky']]
        tasks+=[pool.submit(mesh,name) for name in ['wooden_crate_01','barrel_03','street_lamp_01','cement_bag','fire_hydrant','painted_wooden_bench','dead_tree_trunk']]
        for t in cf.as_completed(tasks):
            t.result()
