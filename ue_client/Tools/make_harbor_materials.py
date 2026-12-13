# 这个脚本在虚幻编辑器里用已导入的贴图搭建港区材质。每组代码从选定材质开始，连好节点后保存。
# 重新运行会清空同名材质原有的节点，手工调整过的材质请先备份。
"""Author UE material graphs for the harbor. Requires the imported Poly Haven maps."""
import unreal as u
lib=u.MaterialEditingLibrary
ed=u.EditorAssetLibrary
tools=u.AssetToolsHelpers.get_asset_tools()
out='/Game/Harbor'
# 打开已有材质或新建一个，清空节点后设置受光和透明方式。后面的节点都加到这份材质里。
def material(name,unlit=False,smoke=False):
    global m, row
    path=out+'/'+name
    m=ed.load_asset(path) if ed.does_asset_exist(path) else tools.create_asset(name,out,u.Material,u.MaterialFactoryNew())
    lib.delete_all_material_expressions(m)
    m.set_editor_property('shading_model',u.MaterialShadingModel.MSM_UNLIT if unlit else u.MaterialShadingModel.MSM_DEFAULT_LIT)
    m.set_editor_property('blend_mode',u.BlendMode.BLEND_TRANSLUCENT if smoke else u.BlendMode.BLEND_OPAQUE)
    m.set_editor_property('two_sided',name=='M_Sky')
    m.set_editor_property('tangent_space_normal',name not in ['M_Surface','M_Water'])
    if name=='M_Sky':m.set_editor_property('is_sky',True)
    lib.set_base_material_usage(m,u.MaterialUsage.MATUSAGE_INSTANCED_STATIC_MESHES,True)
    row=0
# 先把节点在编辑器里排好，再重新编译材质并保存到工程。
def save():
    lib.layout_material_expressions(m)
    lib.recompile_material(m)
    assert ed.save_loaded_asset(m,False)
    u.log('HARBOR_SAVED '+m.get_name())
# 每个节点代表一步计算。这里按名称创建节点，填好属性，返回节点供后续连线。
def expr(name,**props):
    global row
    row+=1
    e=lib.create_material_expression(m,getattr(u,'MaterialExpression'+name),-900,row*180)
    for key,v in props.items(): e.set_editor_property(key,v)
    return e
# 把粗糙度这类单个数值做成可调参数，材质实例可以覆盖默认值。
def scalar(name,value):
    return expr('ScalarParameter',parameter_name=name,default_value=float(value))
# 颜色参数默认是白色，和贴图颜色相乘时会保留原色。
def vector(name='Color'):
    return expr('VectorParameter',parameter_name=name,default_value=u.LinearColor(1,1,1,1))
# 把贴图交给后面的节点。颜色、法线和遮罩存的内容不同，读取时要选对应的采样类型。
def obj(name,asset,kind='COLOR'):
    return expr('TextureObjectParameter',parameter_name=name,texture=ed.load_asset(out+'/Maps/T_'+asset),sampler_type=getattr(u.MaterialSamplerType,'SAMPLERTYPE_'+kind))
# 把一段着色代码装进自定义节点。每个关键字参数的名字就是一个输入口的名字，代码通过它读取所连接的节点。
def code(label,size,src,**nodes):
    inputs=[]
    for key in nodes:
        inp=u.CustomInput()
        inp.set_editor_property('input_name',key)
        inputs.append(inp)
    h=expr('Custom',description=label,inputs=inputs,output_type=getattr(u.CustomMaterialOutputType,'CMOT_FLOAT'+str(size)),code=src)
    for key,node in nodes.items():
        assert lib.connect_material_expressions(node,'',h,key),key
    return h
# 把计算结果接到材质的最终输出端，例如底色或粗糙度。
def put(pin,node):
    assert lib.connect_material_property(node,'',getattr(u.MaterialProperty,'MP_'+pin)),pin
# 道具用木板贴图的明暗变化表现磨损，调节纹理缩放可以改变木纹的疏密。
material("M_Prop")
put("BASE_COLOR",code("Worn finish",3,"""float3 grain=Texture2DSample(Skin,SkinSampler,UVs*UVScale).rgb;
return Tint.rgb * (.35 + .65*min(3.3*grain,3.2));""",Skin=obj("Albedo","worn_planks_Base"),
    UVs=expr("TextureCoordinate"),UVScale=scalar("UVScale",1),Tint=vector()))
put("ROUGHNESS",scalar("Roughness",.55))
put("METALLIC",scalar("Metallic",.1))
save()
# 发光表面直接输出指定颜色，不受场景光照明暗的影响。
material('M_Glow',True)
put('EMISSIVE_COLOR',vector())
save()
# 在漆面底色上叠一层细小的明暗变化，让大块纯色也能看出纹理。
material('M_Painted')
put('BASE_COLOR',code('Fine grain',3,'''float2 uv = Coord * 8.0;
float grain=Texture2DSample(Grain, GrainSampler,uv).r;
return Tint.rgb * (.89 + .25 * grain);''',Tint=vector(),Coord=expr('TextureCoordinate'),Grain=obj('GrainMap','concrete_wall_004_ORM','MASKS')))
put('ROUGHNESS',scalar('Roughness',.65))
put('METALLIC',scalar('Metallic',0))
save()
# 让两层大小不同的纹理随时间移动来表现烟尘。视线越贴近平面，烟片越透明。
material('M_Smoke',True,True)
put('EMISSIVE_COLOR',vector())
put('OPACITY',code('Soft drifting soot',1,'''
float3 n = normalize(Parameters.TangentToWorld[2].xyz);
float v = saturate(dot(n,normalize(Eye)));
float2 uv=Coord*1.35+float2(0.017,-.032)*Clock;
float a=Texture2DSample(Cloud,CloudSampler,uv).r;
float b=Texture2DSample(Cloud,CloudSampler,uv*2.65+.046*Clock).r;
return saturate(Alpha*v*v*(.22+1.65*saturate((.8-a*.55-b*.45)*1.7)));''',
    Coord=expr('TextureCoordinate'),Clock=expr('Time'),Eye=expr('CameraVectorWS'),Alpha=scalar('Opacity',.4),Cloud=obj('SmokeNoise','rough_plaster_broken_Base')))
save()
# 沿视线方向读取两张全景图。靠近地平线时多保留港口远景，抬头时逐渐增加云层的比重。
material('M_Sky',True)
put('EMISSIVE_COLOR',code('Industrial sunset',3,'''
float3 ray = -normalize(ViewRay.xyz);
ray.xy = float2(ray.x*cos(Angle)-ray.y*sin(Angle),ray.y*cos(Angle)+ray.x*sin(Angle));
float elevation = saturate(ray.z);
ray.z = max(.015,ray.z*1.25+.04);
float3 c=TextureCubeSample(Panorama,PanoramaSampler,normalize(ray)).rgb;
float3 clouds=TextureCubeSample(Clouds,CloudsSampler,normalize(float3(ray.xy,ray.z*1.48))).rgb;
float3 horizon=min(c,2.2)*float3(1,.89,.81);
float3 weather=min(clouds,3.)*float3(.87,.99,1.12);
return lerp(horizon,weather,.30+.66*smoothstep(.015,.285,elevation))*Gain;''',
    ViewRay=expr('CameraVectorWS'),Angle=scalar('Rotation',0),Gain=scalar('Intensity',1),
    Panorama=obj('Sky','industrial_sunset_02','LINEAR_COLOR'),Clouds=obj('WeatherSky','kloofendal_48d_partly_cloudy_puresky','LINEAR_COLOR')))
save()
# 砖墙和路面按世界坐标铺贴图。根据表面朝向选择投影平面，避免墙上的砖纹被拉成长条。
material('M_Surface')
p=expr('WorldPosition')
uv=code('Real world box projection',2,'''
float3 n=abs(Parameters.TangentToWorld[2].xyz);
float2 q = n.z > .62 ? P.xy : float2(n.x>n.y?P.y:P.x,-P.z);
return q / max(1.0,Span);''',P=p,Span=scalar('Span',240))
base=obj('Albedo','red_brick_03_Base')
normal=obj('Bumps','red_brick_03_Normal','NORMAL')
orm=obj('Surface','red_brick_03_ORM','MASKS')
macro=obj('Weather','concrete_wall_004_Base')
# 同一份积水分布同时控制底色、凹凸和粗糙度，让湿处看起来更暗、更平滑。
wet=code('Rain collecting in worn stone',1,'''
float2 offset=P.xy*.00083;
float a=Texture2DSample(WeatherMap,WeatherMapSampler,offset).r;
float b=Texture2DSample(WeatherMap,WeatherMapSampler,offset*2.3+.53).g;
float t=0.28*sin(.005*P.x+.008*P.y)+.19*sin(.014*P.x-.019*P.y)+.15*sin(.003*P.y);
return smoothstep(.21,.43,t+(a+b)*.37)*Amount;''',P=p,WeatherMap=macro,Amount=scalar('Wet',0))
put('BASE_COLOR',code('Masonry, soot and splash marks',3,'''
float3 tint=Texture2DSample(Bricks,BricksSampler,UVs).rgb;
float3 dirt=Texture2DSample(WeatherMap,WeatherMapSampler,UVs*.241+float2(.17,.31)).rgb;
float ao=Texture2DSample(Params,ParamsSampler,UVs).r;
float damp=lerp(.65,1.,smoothstep(0.,87.,P.z+45.*dirt.g));
return tint*Tint.rgb*(.74+.95*dirt.g)*(.48+.52*ao)*lerp(1.,damp,Vertical)*(1.-.45*Pool);''',
   Bricks=base,WeatherMap=macro,Params=orm,UVs=uv,Tint=vector(),Vertical=scalar('Vertical',1),P=p,Pool=wet))
put('NORMAL',code('Stone relief',3,'''
float3 g=normalize(Parameters.TangentToWorld[2].xyz);
float3 a=abs(g);
float3 u=a.z>.62?float3(1,0,0):(a.x>a.y?float3(0,1,0):float3(1,0,0));
float3 v=a.z>.62?float3(0,1,0):float3(0,0,-1);
float2 nm=Texture2DSample(NormalMap,NormalMapSampler,UVs).rg*2.-1.;
return normalize(g+(u*nm.x+v*nm.y)*Strength*(1.-.9*Pool));''',UVs=uv,NormalMap=normal,Pool=wet,Strength=scalar('Relief',.95)))
put('ROUGHNESS',code('Surface roughness',1,'''return lerp(clamp(Texture2DSample(Params,ParamsSampler,UVs).g*Factor,.18,.98),.105,Pool);''',Params=orm,UVs=uv,Factor=scalar('Roughness',1),Pool=wet))
put('METALLIC',scalar('Metallic',0))
put('AMBIENT_OCCLUSION',code('Contact shadows',1,'return Texture2DSample(Params,ParamsSampler,UVs).r;',Params=orm,UVs=uv))
save()
# 把两组移动的波纹叠加起来，算出水面各处的朝向。下方的倒影也用这个朝向，所以会随波纹晃动。
material('M_Water')
p=expr('WorldPosition')
t=expr('Time')
ripple=code('Canal ripples',3,'''
float2 st=P.xy;
float2 a=Texture2DSample(River,RiverSampler,st*float2(.0017,.0051)+float2(.018,.013)*Clock).rg*2.-1.;
float2 b=Texture2DSample(River,RiverSampler,st.yx*.0026+float2(.008,-.027)*Clock).rg*2.-1.;
float2 slope=.19*a+.11*b.yx+float2(.026*sin(st.x*.094+1.3*Clock),.06*sin(st.y*.22+Clock*2.+a.x));
return normalize(float3(slope,1.));''',P=p,River=obj('RiverNormal','cobblestone_05_Normal','NORMAL'),Clock=t)
put('NORMAL',ripple)
put('BASE_COLOR',expr('Constant3Vector',constant=u.LinearColor(.009,.044,.048,1)))
put('METALLIC',scalar('Metallic',.28))
put('ROUGHNESS',scalar('Roughness',.17))
put('EMISSIVE_COLOR',code('Distant skyline reflection',3,'''
float3 r=reflect(-normalize(Eye.xyz),N);
r.xy=float2(r.x*cos(Angle)-r.y*sin(Angle),r.y*cos(Angle)+r.x*sin(Angle));
r.z=max(.04,r.z*.8);
return TextureCubeSample(Panorama,PanoramaSampler,r).rgb*Gain*(.06+.19*pow(1.-saturate(dot(Eye.xyz,N)),4.));''',
    N=ripple,Eye=expr('CameraVectorWS'),Panorama=obj('Sky','industrial_sunset_02','LINEAR_COLOR'),Angle=scalar('Rotation',0),Gain=scalar('Intensity',1)))
save()
u.log('HARBOR_MATERIALS_DONE')
