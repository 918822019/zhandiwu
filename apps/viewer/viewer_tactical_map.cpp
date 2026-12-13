// 旗点、战场地图和部署总览共用一套坐标与名称，避免阵亡后地图上的据点发生偏移。
#include "viewer_tactical_map.hpp"

#include <raymath.h>
#include <cmath>
#include <span>

namespace viewer_ui {

// 用四边的规则多边形画地图或目标标记，pos 是屏幕中心点，size 控制标记大小。
static void Diamond(Vector2 pos, float size, Color color) {
    DrawPoly(pos,4,size,0,color);
}

// 联机时可能先收到击杀事件，下一份快照才更新本机生命。因此即使本帧还看得到自己，
// 也先记下这一次的击杀者和部位。换人或复活后整份记录清空，不能带到下一条命。
static constexpr void RecordElimination(Deployment& dep, const SimRenderView& v) {
    for (unsigned i=0; i<v.fx_event_count; ++i) {
        const auto& event=v.fx_events[i];
        if (event.fx_type!=SIM_FX_PLAYER_KILL || event.target_slot!=dep.slot) continue;
        // 编号 255 表示主动重新部署，没有击杀者。
        dep.voluntary=event.shooter_slot==UINT8_MAX;
        dep.attacker.reset();
        dep.attacker_hp.reset();
        dep.killer=-1;
        if (event.shooter_slot>=SIM_MAX_PLAYERS) continue;
        dep.killer=event.shooter_slot;
        dep.hit_zone=event.hit_zone;
        const int shooter=ViewIndex(v,dep.killer);
        if (shooter>=0) {
            const auto p=FromSoA(v.player_positions+3*shooter);
            dep.attacker=Vector3{p.x,p.y,p.z};
            // 只保留收到击杀事件时看到的生命值。对方之后受伤或恢复，都不应改变这次复盘。
            dep.attacker_hp=v.player_health[shooter];
        }
    }
}

// 在画世界之前更新阶段，这样三维相机和二维面板看到的是同一次阵亡。
void UpdateDeployment(TacticalDisplay& d, const SimMatchHudState& h, const SimRenderView& v,
                      const SimLocalUiExtras& extras, std::uint16_t sent, float dt) {
    auto& dep = d.deploy;
    const unsigned local = h.local_slot_id;
    if (h.match_over || local >= SIM_MAX_PLAYERS) {
        dep = {};
        return;
    }
    if (dep.slot != int(local)) {
        dep = {};
        dep.slot = int(local);
    }
    RecordElimination(dep,v);
    // 高帧率时一帧可能还不够模拟一步。等上一条换装指令真正提交后，才排入确认指令。
    if (dep.confirm_after_selection && v.submitted_input_count) {
        dep.confirm_after_selection = false;
        dep.buttons = dep.ConfirmButtons();
    }
    // 窗口可能一帧走零步或多步。确认只会落在第一步，没走步时就等下一步。
    if ((sent & SIM_BTN_DEPLOY_CONFIRM) || (dep.Active() && (sent & SIM_BTN_SQUAD_SWAP)))
        dep.waiting_tick = v.local_pred_tick + 1 - v.submitted_input_count;
    const bool requested = !dep.Active() && dep.waiting_tick.has_value();
    if (dep.waiting_tick && std::int32_t(v.last_ack_tick - *dep.waiting_tick) >= 0)
        dep.waiting_tick.reset();

    const int self = ViewIndex(v, local);
    if (self >= 0 && v.player_health[self]) {
        if (dep.Active()) dep = {};
        return;
    }
    if (dep.Active()) {
        dep.seconds += dt;
        if (dep.phase == DeployPhase::Killcam && dep.seconds >= 1.2f) dep.Overview();
        return;
    }

    // 核心只把存活角色放进渲染数组。连接初期也可能找不到自己，必须有阵亡证据才打开面板。
    // 进入后即使倒计时为零也继续等，直到核心再次画出存活的本机角色。
    if (self < 0 && dep.killer < 0 && !dep.voluntary && !extras.respawn_ticks && !h.stats[local].deaths) return;
    dep.waiting_tick.reset();
    dep.weapon = h.weapon;
    dep.weapon_page = dep.weapon / Deployment::cards_per_page;
    dep.fallen = {v.camera_pos[0], v.camera_pos[1], v.camera_pos[2]};
    d.big_map = d.choosing_call = false;
    // 如果短暂的特效包丢了，可用刚发出的重新部署请求判断。
    if (requested && dep.killer < 0) dep.voluntary = true;
    if (dep.voluntary) dep.Overview();
    else dep.phase = DeployPhase::Killcam;
}

// 顶部标牌、战绩和赛果都显示正在玩的地图与模式，菜单里尚未确认的选择不会改动这些文字。
const char* MatchName(const UiText& ui) {
    return TextFormat(ui.label("%s  /  %s","%s · %s"),ui.content.CurrentMap().Name(ui.chinese),
                      ui.content.CurrentMode().Name(ui.chinese));
}

// 新地图自带据点名称。旧地图只给坐标，按原来的 A、B、C 顺序标记。
const char* FlagName(const bf_format::SmapData& map, unsigned i) {
    return i<map.flag_count ? map.flags[i].name : TextFormat("%c",'A'+i);
}

// 雷达和三维视角用同一时钟画呼吸圈。内侧的深边让亮色天空上的指令也清晰可见。
static void DrawOrderPulse(Vector2 at, float radius, double now) {
    const float wave=.5f+.5f*std::sin(float(now*7));
    const float edge=radius+2+5*wave;
    DrawRing(at,edge-1,edge+3,0,360,36,Fade(frost::inset,.85f));
    DrawRing(at,edge,edge+2,0,360,36,Fade(GOLD,.6f+.4f*wave));
}

// 把世界中的旗点投影到屏幕，绘制归属、进度和距离。相机背后的点改放在边缘提示位置，同队角色则只在相机前方显示图标。
void DrawObjectives(const UiText& ui, const TacticalDisplay& d, const SimMatchHudState& h,
                           const SimRenderView& v, const ViewerTeams& teams, const bf_format::SmapData& map,
                           Camera3D camera, double now) {
    const int w=GetScreenWidth(), height=GetScreenHeight(), team=teams.Team(h.local_slot_id);
    const Vector3 forward=Vector3Normalize(Vector3Subtract(camera.target,camera.position));
    // 不同据点可能正好在同一方向。先保留原投影，标签撞在一起时找附近的空位。
    // 数组在每帧结束后丢弃，不用为布局临时申请内存。
    std::array<Vector2,SIM_MAX_FLAGS> placed{};
    unsigned count=0;
    const auto free_at=[&](Vector2 p) {
        for (unsigned j=0; j<count; ++j)
            if (std::abs(p.x-placed[j].x)<66 && std::abs(p.y-placed[j].y)<72) return false;
        return true;
    };
    const auto draw_flag=[&](unsigned i, bool ordered) {
        const auto& flag=h.flags[i];
        Vector3 world{flag.center[0],flag.center[1]+4,flag.center[2]};
        const Color tint=FactionColor(ui.content,flag.owner);
        auto delta=Vector3Subtract(world,camera.position);
        // 把旗点相对相机的方向投到相机前向上，得到深度。点在镜头后方或投影无效时，根据左右方向在屏幕边缘画指示，随后统一限制坐标，避免标签越出窗口。
        float depth=Vector3DotProduct(delta,forward);
        Vector2 pos=GetWorldToScreen(world,camera);
        if (depth<=.01f || !std::isfinite(pos.x) || !std::isfinite(pos.y)) {
            float side=Vector3DotProduct(delta,Vector3CrossProduct(forward,camera.up));
            pos={side>=0 ? float(w)-26:26.f,ordered ? height*.5f : height*.76f};
        }
        // 指令图标给队员列表和底部装备栏留出空间。遇到同一方向的点，优先上下错开。
        const float left=ordered ? 238.f : 34.f, right=std::max(left,w-34.f);
        const float top=ordered ? 166.f : 108.f;
        const float bottom=std::max(top,height-(ordered ? 212.f : 46.f));
        pos={std::clamp(pos.x,left,right),std::clamp(pos.y,top,bottom)};
        if (!free_at(pos)) {
            const auto anchor=pos;
            for (unsigned step=1; step<=count; ++step) {
                const float dx=step*66.f, dy=step*72.f;
                for (Vector2 offset : {Vector2{0,dy}, {0,-dy}, {dx,0}, {-dx,0}}) {
                    const auto candidate=Vector2Add(anchor,offset);
                    if (candidate.x<left || candidate.x>right || candidate.y<top || candidate.y>bottom) continue;
                    if (free_at(candidate)) { pos=candidate; break; }
                }
                if (free_at(pos)) break;
            }
        }
        placed[count++]=pos;
        if (ordered) DrawOrderPulse(pos,20,now);
        Diamond(pos,20,hud_panel);
        DrawRing(pos,17,20,-90,-90+3.6f*std::abs(flag.progress),32,tint);
        ui.fit(FlagName(map,i),{pos.x-14,pos.y-10,28,20},20,tint);
        // 走到据点边缘前半米就展开提示。旧图没有半径字段时读当前模式的默认值。
        const float radius=i<map.flag_count ? map.flags[i].radius_m : ui.content.CurrentMode().capture_radius_m;
        float meters=std::hypot(v.camera_pos[0]-flag.center[0],v.camera_pos[2]-flag.center[2]);
        // 白色天空和灰色建筑都会经过标签背后，先铺深色底再写距离。
        const char* distance=TextFormat(ui.label("%.0fm","%.0f 米"),meters);
        const float width=ui.width(distance,14)+10;
        const float padding=width*.5f+2;
        const float center=std::clamp(pos.x,padding,std::max(padding,w-padding));
        DrawRectangleRounded({center-width*.5f,pos.y+21,width,18},1,5,frost::inset);
        ui.center(distance,{center,pos.y+30},14);
        if (meters<=radius+.5f && team>=0 && team<=1) {
            int x=w/2-146;
            frost::GlassCard({float(x),88,292,45});
            ui.fit(TextFormat(ui.label("%s   ALLY %u vs ENEMY %u    %d%%","%s   友军 %u   敌军 %u    %d%%"),FlagName(map,i),
                unsigned(flag.occupants[team]),unsigned(flag.occupants[1-team]),std::abs(flag.progress)),
                {x+10.f,94,272,24},18,WHITE);
            frost::Progress({x+10.f,120,272,6},float(std::abs(flag.progress))/100,tint);
        }
    };
    for (unsigned i=0; i<h.flag_count; ++i)
        if (!d.Ordered(i,now)) draw_flag(i,false);
    for (unsigned i=0; i<v.active_player_count; ++i) {
        const auto slot=v.player_slot_ids[i];
        if (!v.player_health[i] || slot==h.local_slot_id || teams.Team(slot)!=team) continue;
        const auto p=FromSoA(v.player_positions+3*i);
        Vector3 head{p.x,p.y+2.35f,p.z};
        if (Vector3DotProduct(Vector3Subtract(head,camera.position),forward)<.1f) continue;
        const auto at=GetWorldToScreen(head,camera);
        Color tint=PlayerColor(ui.content,teams,h.local_slot_id,slot);
        Diamond(at,8,frost::inset);
        Diamond(at,6,tint);
        frost::Progress({at.x-13,at.y+9,26,3},v.player_health[i]/100.f,tint);
        if (teams.Squad(slot)==teams.Squad(h.local_slot_id)) {
            DrawRectangleRounded({at.x+9,at.y-9,34,18},.5f,4,frost::inset);
            ui.center(ui.label("SQ","小队"),{at.x+26,at.y},13,tint);
        }
    }
    // 多个据点投影接近时，最后画被选中的据点，避免它被普通标记盖住。
    if (d.order>=0 && d.order<h.flag_count && now<d.order_until) draw_flag(d.order,true);
}

// 从上方看，核心的水平坐标是 X、Z。用旋转后的盒子尺寸或凸包顶点求出水平包围矩形，为地图轮廓提供近似形状。
static Rectangle MapFootprint(const bf_format::SmapGeometry& geometry) {
    const auto& box=geometry.box;
    float c=std::cos(box.rotation_z_degrees*DEG2RAD), s=std::sin(box.rotation_z_degrees*DEG2RAD);
    float ex=std::abs(c)*box.half_extent.x+std::abs(s)*box.half_extent.y;
    float x0=-ex, x1=ex, z0=-box.half_extent.z, z1=box.half_extent.z;
    if (geometry.vertex_count) {
        const auto first=geometry.vertices[0];
        x0=x1=first.x*c-first.y*s;
        z0=z1=first.z;
        for (unsigned i=1; i<geometry.vertex_count; ++i) {
            const auto p=geometry.vertices[i];
            const float x=p.x*c-p.y*s;
            x0=std::min(x0,x); x1=std::max(x1,x);
            z0=std::min(z0,p.z); z1=std::max(z1,p.z);
        }
    }
    return {box.center.x+x0,box.center.z+z0,x1-x0,z1-z0};
}

// 小队面板和小地图共用这个尺寸，在窗口缩放时一起移动。
int RadarSize() { return std::clamp(GetScreenHeight()/4,92,184); }

RadarBounds BattlefieldBounds(const bf_format::SmapData& map, const SimMatchHudState& h, Vector2 origin) {
    float x0=origin.x,x1=x0,z0=origin.y,z1=z0;
    auto include=[&](Rectangle b) {
        x0=std::min(x0,b.x); x1=std::max(x1,b.x+b.width);
        z0=std::min(z0,b.y); z1=std::max(z1,b.y+b.height);
    };
    for (size_t i=0; i<map.geometry_count; ++i) include(MapFootprint(map.geometry[i]));
    for (size_t b=0; b<map.building_count; ++b)
        for (size_t i=0; i<map.buildings[b].piece_count; ++i)
            include(MapFootprint(map.buildings[b].pieces[i]));
    for (unsigned i=0;i<h.flag_count;++i) include({h.flags[i].center[0],h.flags[i].center[2],0,0});
    return {{(x0+x1)*.5f,(z0+z1)*.5f},std::max(x1-x0,z1-z0)*.55f+1};
}

// 普通小地图和部署图共用底图。to_map 负责把米换成屏幕像素，倒塌的建筑构件不再绘制。
static void DrawRadarField(const UiText& ui, const TacticalDisplay& d, const SimMatchHudState& h,
                           const SimRenderView& v, const bf_format::SmapData& map, const ViewerTeams& teams,
                           const auto& to_map, double now) {
    auto outline=[&](const bf_format::SmapGeometry& g, Color tint) {
        Rectangle b=MapFootprint(g);
        Vector2 p[]={to_map(b.x,b.y),to_map(b.x+b.width,b.y),
                     to_map(b.x+b.width,b.y+b.height),to_map(b.x,b.y+b.height)};
        for (int i=0; i<4; ++i) DrawLineV(p[i],p[(i+1)%4],tint);
    };
    for (size_t i=0; i<map.geometry_count; ++i) outline(map.geometry[i],Color{110,146,150,205});
    for (size_t b=0; b<std::min(map.building_count,size_t(v.building_count)); ++b)
        for (size_t i=0; i<map.buildings[b].piece_count; ++i)
            if ((v.building_alive_masks[b]>>i)&1) outline(map.buildings[b].pieces[i],Color{160,170,173,230});
    int team=teams.Team(h.local_slot_id);
    // 部署图稍后会在同一位置画可点击的据点。
    if (!d.deploy.Active()) {
        for (unsigned i=0; i<h.flag_count; ++i) {
            if (d.Ordered(i,now)) continue;
            const auto& f=h.flags[i];
            Vector2 at=to_map(f.center[0],f.center[2]);
            Diamond(at,10,FactionColor(ui.content,f.owner));
            ui.fit(FlagName(map,i),{at.x-8,at.y-7,16,14},13,BLACK);
        }
    }
    // 敌方标记使用还没过期的接触记录，临近到期时逐渐淡出。友方用下一段的活跃玩家位置绘制，本机留到最后画朝向三角。
    for (unsigned slot=0; slot<d.contacts.size(); ++slot) {
        const auto& contact=d.contacts[slot];
        if (teams.Team(slot)!=team && contact.until>now)
            DrawCircleV(to_map(contact.x,contact.z),3.5f,
                        Fade(FactionColor(ui.content,teams.Team(slot)),std::min(1.f,float(contact.until-now)*2)));
    }
    for (unsigned i=0; i<v.active_player_count; ++i) {
        const unsigned slot=v.player_slot_ids[i];
        if (!v.player_health[i] || teams.Team(slot)!=team || slot==h.local_slot_id) continue;
        auto p=FromSoA(v.player_positions+3*i);
        DrawCircleV(to_map(p.x,p.z),3,PlayerColor(ui.content,teams,h.local_slot_id,slot));
    }
}

// 小地图以本地角色为中心并可随朝向旋转，展开的地图始终保持同一方向。
void DrawRadar(const UiText& ui, const TacticalDisplay& d, const SimMatchHudState& h, const SimRenderView& v,
                      const bf_format::SmapData& map, const ViewerTeams& teams, float yaw, bool rotate, bool large,
                      int hp, double now) {
    const int w=GetScreenWidth(), height=GetScreenHeight();
    const int size=large ? std::max(80,std::min(w-44,height-96)) : RadarSize();
    const int x=large ? (w-size)/2 : 14, y=large ? (height-size)/2 : height-size-50;
    constexpr float ranges[]={44,28,16};
    RadarBounds bounds{{v.camera_pos[0],v.camera_pos[2]},ranges[d.zoom_level]};
    if (large) bounds=BattlefieldBounds(map,h,bounds.origin);
    const auto [origin,range]=bounds;
    // 世界里的 X、Z 以米为单位。先减去地图中心、按显示方向旋转，再以 size/(2*range) 换成像素。
    const float heading=rotate && !large ? yaw : 0;
    float c=std::cos(heading),s=std::sin(heading),scale=size/(2*range);
    auto to_map=[&](float wx,float wz)->Vector2 {
        float dx=wx-origin.x,dz=wz-origin.y;
        return {x+size*.5f+(-dx*c+dz*s)*scale,y+size*.5f-(dx*s+dz*c)*scale};
    };
    const Rectangle panel{x-3.f,y-3.f,size+6.f,size+6.f};
    frost::GlassCard(panel,frost::inset,frost::edge);
    // 裁剪只包住地图内部。走出地图范围的轮廓线和敌我圆点不会盖住下面的生命条。
    BeginScissorMode(x,y,size,size);
    DrawRadarField(ui,d,h,v,map,teams,to_map,now);
    float label_y=y+4.f;
    if (d.order>=0 && d.order<h.flag_count && now<d.order_until) {
        const auto& flag=h.flags[d.order];
        const auto center=to_map(origin.x,origin.y);
        auto at=to_map(flag.center[0],flag.center[2]);
        // 远处目标跑出小地图时，沿原方向缩到边缘，缩放或旋转雷达后仍能看出方向。
        const auto delta=Vector2Subtract(at,center);
        const float span=std::max(std::abs(delta.x),std::abs(delta.y));
        const float limit=size*.5f-14;
        if (span>limit) at=Vector2Add(center,Vector2Scale(delta,limit/span));
        // 标点在上边缘时，把缩放说明移到底部，避免整块盖住金色标记。
        if (at.y<y+44) label_y=y+size-25.f;
        DrawOrderPulse(at,11,now);
        Diamond(at,12,GOLD);
        ui.fit(FlagName(map,d.order),{at.x-9,at.y-8,18,16},14,BLACK);
    }
    Vector2 player=to_map(v.camera_pos[0],v.camera_pos[2]);
    DrawPoly(player,3,7,-90-(yaw-heading)*RAD2DEG,WHITE);
    EndScissorMode();
    const char* label=large ? ui.label("[M] FIELD MAP","[M] 战术地图")
                            : TextFormat(ui.label("[N] %.0f m","[N] %.0f 米"),range);
    frost::GlassCard({x+4.f,label_y,ui.width(label,14)+14,21},frost::inset);
    ui.draw(label,x+11,label_y+3,14);
    if (!large) {
        frost::GlassCard({x-3.f,y+size+6.f,size+6.f,31});
        const Color health=hp<=30 ? frost::red : ui.content.Faction(teams.Team(h.local_slot_id)).signal_rgb;
        ui.draw(TextFormat(ui.label("HP  %d","生命  %d"),hp),x+6,y+size+8,15,health);
        frost::Progress({x+6.f,y+size+26.f,size-12.f,5},hp/100.f,health);
    }
}

// 出生点只占三位。0 表示大本营，1 到 6 留给据点，7 表示小队队友。
static unsigned DeployFlagCount(const SimMatchHudState& h) {
    return std::min(6u,unsigned(h.flag_count));
}

// 列表与雷达共用编号和位置。名字等绘制时才按编号查询，避免每帧给每个标签分配字符串。
struct DeploySite {
    unsigned id;
    const char* status;
    Color color;
    bool enabled;
    std::optional<Vector3> position;
};

static void FillDeploySites(std::span<DeploySite> sites, const UiText& ui, const TacticalDisplay& d,
                            const SimMatchHudState& h, const SimRenderView& v, const ViewerTeams& teams) {
    const unsigned local=h.local_slot_id;
    const int team=teams.Team(local);
    const auto& faction=ui.content.Faction(team);
    const char* ready=ui.label("Ready","可部署");
    sites[0]={0,ready,faction.accent_rgb,true,{}};
    if (d.roster[local]) sites[0].position=d.first_positions[local];
    for (unsigned i=0; i<DeployFlagCount(h); ++i) {
        auto& site=sites[i+1];
        site.id=i+1;
        site.color=frost::dim;
        const auto& flag=h.flags[i];
        site.position=Vector3{flag.center[0],flag.center[1],flag.center[2]};
        // 核心要求本队占领且圈内没有敌人。即使旗帜还没易主，敌人一进圈也要暂停部署。
        site.enabled=flag.owner==team && !flag.occupants[1-team];
        if (site.enabled) {
            site.status=ready;
            site.color=faction.accent_rgb;
        } else if ((flag.occupants[0] && flag.occupants[1]) || flag.owner==team) {
            site.status=ui.label("Contested","争夺中");
            site.color=frost::amber;
        } else if (flag.owner==1-team) {
            site.status=ui.label("Enemy","敌控");
            site.color=FactionColor(ui.content,flag.owner);
        } else {
            site.status=ui.label("Neutral","中立");
        }
    }

    // 自己已阵亡，此时 squad_alive 只统计还活着的队友。按当前房间分队规则找最近的一位画图。
    // 发给核心的仍是 7，实际落点由服务端结合最新位置和障碍物重新判断。
    auto& squad=sites.back();
    squad={7,h.squad_alive ? ready : ui.label("No survivors","无人存活"),
           h.squad_alive ? faction.signal_rgb : frost::dim,h.squad_alive!=0,{}};
    float nearest=0;
    unsigned nearest_slot=SIM_MAX_PLAYERS;
    for (unsigned i=0; squad.enabled && i<v.active_player_count; ++i) {
        const unsigned slot=v.player_slot_ids[i];
        if (slot==local || !v.player_health[i] || teams.Team(slot)!=team || teams.Squad(slot)!=teams.Squad(local)) continue;
        const auto p=FromSoA(v.player_positions+3*i);
        const Vector3 pos{p.x,p.y,p.z};
        const float distance=Vector3DistanceSqr(d.deploy.fallen,pos);
        if (!squad.position || distance<nearest || (distance==nearest && slot<nearest_slot)) {
            squad.position=pos;
            nearest=distance;
            nearest_slot=slot;
        }
    }
}

// 击杀镜头与总览复用同一份记录。缺少事件、位置或生命值时显示未知。
static Color RecapColor(const UiText& ui, const Deployment& dep, const ViewerTeams& teams) {
    const int slot=dep.voluntary ? dep.slot : dep.killer;
    return slot<0 ? frost::muted : ui.content.Faction(teams.Team(slot)).signal_rgb;
}

static void DrawRecap(const UiText& ui, const Deployment& dep, const ViewerTeams& teams, Rectangle box) {
    const auto title=dep.voluntary ? ui.label("REDEPLOY","主动重新部署") :
        dep.killer<0 ? ui.label("ELIMINATED","已阵亡") :
        TextFormat(ui.label("KILLED BY  #%02d   %s HP","击杀者 #%02d  剩余生命 %s"),dep.killer,
                   dep.attacker_hp ? TextFormat("%u",*dep.attacker_hp) : "--");
    ui.fit(title,{box.x,box.y,box.width,30},21,RecapColor(ui,dep,teams));
    const char* zone=dep.hit_zone==1 ? ui.label("Head","头部") : dep.hit_zone==2 ? ui.label("Torso","躯干") :
                     dep.hit_zone==3 ? ui.label("Limbs","四肢") : ui.label("Unknown","部位未知");
    const char* range=dep.attacker ? TextFormat(ui.label("%.1f m","%.1f 米"),Vector3Distance(dep.fallen,*dep.attacker)) : "--";
    const char* detail=dep.voluntary ? ui.label("Team ticket  -1","本队扣除 1 票") :
        TextFormat(ui.label("%s  /  %s","%s  ·  %s"),zone,range);
    ui.fit(detail,{box.x,box.y+31,box.width,23},17,frost::muted);
}

// 核心每秒走 60 步。总时长读模式，剩余步数读核心，暂停或网络等待时不会提前解锁。
static void DrawDeployTimer(const UiText& ui, const Deployment& dep, unsigned ticks, Rectangle box, Color ready) {
    const Color tint=ticks ? frost::amber : ready;
    const char* message=dep.waiting_tick ? ui.label("Confirming...","等待确认") :
        ticks ? TextFormat(ui.label("Ready in  %.1f s","部署准备中  %.1f 秒"),std::ceil(ticks/6.f)/10.f) :
                ui.label("READY TO DEPLOY","部署就绪");
    ui.fit(message,{box.x,box.y,box.width,28},18,tint);
    const auto& mode=ui.content.CurrentMode();
    const unsigned total=dep.voluntary ? mode.redeploy_ticks : mode.respawn_ticks;
    frost::Progress({box.x,box.y+36,box.width,6},1-ticks/float(std::max(1u,total)),tint);
}

// 所有部署控件都用同一套面板坐标。禁用时仍可看到操作和状态，但不会产生按键。
static bool DeployButton(const UiText& ui, Rectangle box, Vector2 mouse, const char* text,
                         bool enabled, bool selected, Color accent=frost::blue) {
    const bool hover=enabled && CheckCollisionPointRec(mouse,box);
    frost::GlassCard(box,!enabled ? frost::inset : selected ? accent : hover ? frost::raised : frost::glass,
                     hover ? frost::white : selected && enabled ? accent : frost::edge);
    ui.fit(text,{box.x+6,box.y,box.width-12,box.height},17,
           !enabled ? frost::dim : selected ? frost::inset : frost::white);
    return hover && IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
}

// 左侧列表和中央雷达一起响应选点。两处都用同一个复活点编号，高亮和点击区域随窗口一起缩放。
static void DrawSpawnChoices(const UiText& ui, TacticalDisplay& d, const SimMatchHudState& h, const SimRenderView& v,
                             const bf_format::SmapData& map, const ViewerTeams& teams, Vector2 mouse, bool interactive,
                             const Camera2D& panel, double now) {
    auto& dep=d.deploy;
    // 最多六个据点，再加大本营和小队。span 只覆盖本局用到的前几项。
    std::array<DeploySite,8> storage{};
    const auto sites=std::span{storage}.first(DeployFlagCount(h)+2);
    FillDeploySites(sites,ui,d,h,v,teams);
    const auto& own=ui.content.Faction(teams.Team(h.local_slot_id));
    const auto [origin,range]=BattlefieldBounds(map,h,{dep.fallen.x,dep.fallen.z});
    const Rectangle radar{252,80,456,456};
    const Vector2 center{480,308};
    const auto to_map=[&](float x,float z) -> Vector2 {
        return {center.x+(origin.x-x)*206/range,center.y+(origin.y-z)*206/range};
    };
    // 拉升时先让玩家看清下方的战场，随后加深底色，方便分辨地图标记。
    frost::GlassCard(radar,Fade(frost::inset,Lerp(.36f,.76f,dep.LiftProgress())));
    // Raylib 的裁剪框用窗口像素，其余绘制仍在面板坐标中完成。
    const auto corner=GetWorldToScreen2D({radar.x,radar.y},panel);
    BeginScissorMode(int(corner.x),int(corner.y),int(radar.width*panel.zoom),int(radar.height*panel.zoom));
    for (int i=1; i<8; ++i) {
        const float offset=57.f*i;
        DrawLineV({radar.x+offset,80},{radar.x+offset,536},Fade(own.signal_rgb,.13f));
        DrawLineV({252,radar.y+offset},{708,radar.y+offset},Fade(own.signal_rgb,.13f));
    }
    DrawRadarField(ui,d,h,v,map,teams,to_map,now);
    const auto fallen=to_map(dep.fallen.x,dep.fallen.z);
    if (dep.attacker) {
        const auto from=to_map(dep.attacker->x,dep.attacker->z);
        const auto color=RecapColor(ui,dep,teams);
        DrawLineEx(fallen,from,1.5f,Fade(color,.75f));
        Diamond(from,6,color);
    }
    for (float sign : {-1.f,1.f})
        DrawLineEx({fallen.x-6,fallen.y-6*sign},{fallen.x+6,fallen.y+6*sign},3,frost::white);
    EndScissorMode();

    // 据点可能在倒计时期间失守。先检查上一帧的选择，本帧仍可重新选择别处。
    for (const auto& site : sites) {
        if (dep.spawn_id==site.id && !site.enabled) {
            dep.spawn_id=0;
            dep.fallback_hq=true;
        }
    }
    // 两个固定选项加上最多六个据点。条目多时缩短行高，给底部的队友按钮留出空间。
    std::array<Vector2,8> nodes{};
    std::array<Rectangle,8> rows{};
    const float stride=std::min(62.f,310.f/sites.size());
    int hovered=-1;
    for (unsigned i=0; i<sites.size(); ++i) {
        const auto& site=sites[i];
        rows[i]={12,130+stride*i,212,stride-6};
        if (site.position) {
            const auto anchor=to_map(site.position->x,site.position->z);
            auto& node=nodes[i];
            node=Vector2Clamp(anchor,{276,104},{684,512});
            // 队友站在旗点旁时把图标稍微错开，细线仍然指向真实位置。
            for (unsigned j=0; j<i; ++j) {
                if (sites[j].position && Vector2Distance(node,nodes[j])<40)
                    node.x=nodes[j].x+(nodes[j].x<center.x ? 42 : -42);
            }
            if (Vector2DistanceSqr(anchor,node)>1) {
                const auto edge=Vector2Clamp(anchor,{252,80},{708,536});
                DrawLineEx(edge,node,1.5f,site.color);
            }
        }
        if (!interactive || !site.enabled) continue;
        const bool row=CheckCollisionPointRec(mouse,rows[i]);
        const bool node=site.position && CheckCollisionPointCircle(mouse,nodes[i],20);
        if (row || node) hovered=int(i);
        const bool shortcut=site.id==0 ? IsKeyPressed(KEY_ZERO) || IsKeyPressed(KEY_H) :
                            site.id==7 ? IsKeyPressed(KEY_F) ||
                                ((!dep.weapon_keys || ui.content.weapons.size()<7) && IsKeyPressed(KEY_SEVEN)) :
                            !dep.weapon_keys && IsKeyPressed(KEY_ZERO+int(site.id));
        if (shortcut || ((row || node) && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))) {
            dep.spawn_id=site.id;
            dep.weapon_keys=false;
            dep.fallback_hq=false;
        }
    }

    // 先处理完点击再统一绘制，这样鼠标改选后不会同时亮起两行。
    ui.fit(ui.label("SPAWN POINT","选择复活点"),{12,89,212,32},20,dep.weapon_keys ? frost::muted : own.signal_rgb);
    for (unsigned i=0; i<sites.size(); ++i) {
        const auto& site=sites[i];
        const auto row=rows[i];
        const bool selected=dep.spawn_id==site.id, over=hovered==int(i);
        frost::GlassCard(row,selected ? frost::selection : over ? frost::raised : frost::inset,
                         selected || over ? site.color : frost::edge);
        frost::AccentEdge(row,site.color);
        const float half=row.height*.5f;
        const char* marker=site.id==0 ? "HQ" : site.id==7 ? "SQ" : FlagName(map,site.id-1);
        const char* name=site.id==0 ? ui.label("[0/H] HQ","[0/H] 大本营 HQ") :
            site.id==7 ? ui.label("[7/F] Near squad","[7/F] 小队队友身旁") :
            TextFormat(ui.label("[%u] Point %s","[%u] 据点 %s"),site.id,marker);
        ui.fit(name,{row.x+9,row.y,row.width-18,half},std::min(17.f,half),site.enabled ? frost::white : frost::muted);
        ui.fit(site.status,{row.x+9,row.y+half,row.width-18,half},15,selected ? frost::white : site.color);
        if (!site.position) continue;
        const Vector2 at=nodes[i];
        if (selected) {
            DrawLineEx(fallen,at,2,Fade(site.color,.7f));
            DrawCircleLinesV(at,21+2*std::sin(float(now)*5),frost::white);
        }
        DrawCircleV(at,over ? 19 : 16,frost::inset);
        DrawCircleV(at,over ? 17 : 14,site.color);
        ui.fit(marker,{at.x-12,at.y-9,24,18},15,frost::inset);
    }
    const char* note=dep.fallback_hq ? ui.label("Point lost  /  HQ selected","复活点不可用，已改选大本营") :
                     TextFormat(ui.label("Squad  /  %u alive","小队  ·  %u 人存活"),unsigned(h.squad_alive));
    ui.fit(note,{12,440,212,28},16,dep.fallback_hq ? frost::amber : own.signal_rgb);
}

// 数字键与复活点重叠时用 Tab 切换焦点。没有对应复活点的数字键可以直接换装。
static void DrawDeployLoadout(const UiText& ui, Deployment& dep, unsigned flag_count, Vector2 mouse, bool interactive, Color tint) {
    // 选装指令只有五位，可以在对局中切换前 32 项。每页最多放五张卡，避免挡住部署倒计时。
    const unsigned count=std::min(32u,unsigned(ui.content.weapons.size()));
    constexpr unsigned rows=Deployment::cards_per_page;
    const unsigned pages=std::max(1u,(count+rows-1)/rows);
    dep.weapon_page=std::min(dep.weapon_page,pages-1);
    auto select=[&](unsigned i) {
        dep.weapon_keys=true;
        dep.weapon=i;
        dep.weapon_page=i/rows;
        dep.buttons=WeaponButtons(i);
    };
    for (unsigned i=0; interactive && i<std::min(9u,count); ++i) {
        const bool spawn_key=i+1<=flag_count || i+1==7;
        if ((dep.weapon_keys || !spawn_key) && IsKeyPressed(KEY_ONE+int(i))) select(i);
    }
    const char* title=ui.label("LOADOUT","快速换装");
    if (pages>1) {
        if (DeployButton(ui,{736,155,32,32},mouse,"<",interactive && dep.weapon_page>0,false)) --dep.weapon_page;
        if (DeployButton(ui,{916,155,32,32},mouse,">",interactive && dep.weapon_page+1<pages,false)) ++dep.weapon_page;
        title=TextFormat("%s  %u/%u",title,dep.weapon_page+1,pages);
    }
    ui.fit(title,{771,155,142,32},19,dep.weapon_keys ? tint : frost::muted);
    const unsigned start=rows*dep.weapon_page;
    for (unsigned i=start; i<std::min(count,start+rows); ++i) {
        const auto* name=ui.content.weapons[i].Name(ui.chinese);
        const auto* label=i<9 ? TextFormat("[%u] %s",i+1,name) : name;
        if (DeployButton(ui,{736,193+42.f*(i-start),212,37},mouse,label,interactive,i==dep.weapon,tint)) select(i);
    }
}

// 以 960 × 560 为设计尺寸。Camera2D 把它缩放到窗口，再把鼠标反向换算回面板坐标。
// 因此最小的 800 × 540 窗口也能点中同一张卡片。ESC 菜单打开时只画背景，不收操作。
void DrawDeployment(const UiText& ui, TacticalDisplay& d, const SimMatchHudState& h, const SimRenderView& v,
                           const bf_format::SmapData& map, const ViewerTeams& teams, unsigned ticks, bool interactive, double now) {
    auto& dep=d.deploy;
    // 换装和确认分两步发送时，先锁住选择，避免中途换成另一个复活点。
    interactive=interactive && !dep.waiting_tick && !dep.confirm_after_selection && !(dep.buttons & SIM_BTN_DEPLOY_CONFIRM);
    const float w=float(GetScreenWidth()), height=float(GetScreenHeight());
    const float scale=std::clamp(std::min((w-24)/960,(height-24)/560),.01f,1.4f);
    const Camera2D panel{{w/2,height/2},{480,280},0,scale};
    const auto mouse=GetScreenToWorld2D(GetMousePosition(),panel);
    const auto swap=ui.label("[Q] Take over squadmate","[Q] 立即接管存活队友");
    const bool can_swap=interactive && h.squad_alive;
    const bool killcam=dep.phase==DeployPhase::Killcam;
    const auto& own=ui.content.Faction(teams.Team(h.local_slot_id));
    DrawRectangle(0,0,int(w),int(height),Fade(frost::inset,killcam ? .12f : .32f));
    BeginMode2D(panel);
    bool takeover=false;
    if (killcam) {
        // 跳过只改变镜头阶段。即使倒计时恰好归零，同一次空格也不会落到下面的确认分支。
        const Rectangle banner{174,393,612,143};
        frost::GlassCard(banner,frost::inset);
        frost::AccentEdge(banner,RecapColor(ui,dep,teams),true);
        DrawRecap(ui,dep,teams,{190,411,278,56});
        DrawDeployTimer(ui,dep,ticks,{495,416,259,48},own.signal_rgb);
        takeover=DeployButton(ui,{190,480,278,40},mouse,swap,can_swap,false);
        const bool skip=DeployButton(ui,{485,480,285,40},mouse,ui.label("[SPACE] Skip killcam","[SPACE] 跳过击杀镜头"),
                                     interactive,true);
        if (skip || (interactive && IsKeyPressed(KEY_SPACE))) dep.Overview();
    } else {
        if (interactive && IsKeyPressed(KEY_TAB)) dep.weapon_keys=!dep.weapon_keys;
        frost::GlassCard({0,12,960,56},frost::inset);
        frost::AccentEdge({0,12,960,56},own.accent_rgb);
        ui.fit(ui.label("DEPLOYMENT","战术部署总览"),{12,15,212,26},20);
        ui.fit(MatchName(ui),{12,41,212,22},16,own.signal_rgb);
        for (int team=0; team<2; ++team) {
            const auto& side=ui.content.Faction(team);
            ui.fit(TextFormat(ui.label("%s  /  %u tickets","%s  ·  %u 票"),side.Name(ui.chinese),unsigned(h.tickets[team])),
                   {258+228.f*team,12,216,56},19,side.signal_rgb);
        }
        frost::GlassCard({0,80,236,456});
        frost::GlassCard({724,80,236,456});
        DrawSpawnChoices(ui,d,h,v,map,teams,mouse,interactive,panel,now);
        DrawRecap(ui,dep,teams,{736,92,212,56});
        const unsigned flags=DeployFlagCount(h);
        DrawDeployLoadout(ui,dep,flags,mouse,interactive,own.signal_rgb);
        const unsigned keys=std::min(9u,unsigned(ui.content.weapons.size()));
        const char* focus=dep.weapon_keys ? TextFormat(ui.label("1-%u  LOADOUT","数字键 1-%u  换装"),keys) :
            flags ? TextFormat(ui.label("1-%u  SPAWN","数字键 1-%u  选点"),flags) : ui.label("0 / 7  SPAWN","数字键 0 / 7  选点");
        ui.fit(focus,{736,16,212,24},17,own.signal_rgb);
        ui.fit(ui.label("[TAB] Switch controls","[TAB] 切换选点 / 换装"),{736,40,212,22},15,frost::muted);
        DrawDeployTimer(ui,dep,ticks,{736,405,212,48},own.signal_rgb);
        takeover=DeployButton(ui,{12,478,212,44},mouse,swap,can_swap,false);
        const bool ready=interactive && ticks==0;
        const bool confirm=DeployButton(ui,{736,478,212,44},mouse,ui.label("[SPACE] DEPLOY","[SPACE] 立即部署"),ready,true,own.signal_rgb);
        if (confirm || (ready && IsKeyPressed(KEY_SPACE))) dep.RequestDeploy();
    }
    // 接管不需要等冷却。核心先处理 Q 再处理确认，所以两者同时按下时只发 Q，避免让新队友重新部署。
    if (takeover || (can_swap && IsKeyPressed(KEY_Q))) {
        dep.confirm_after_selection=false;
        dep.buttons=SIM_BTN_SQUAD_SWAP;
    }
    EndMode2D();
}


} // namespace viewer_ui
