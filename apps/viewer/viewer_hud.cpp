// 战斗界面组合各个面板。地图与部署单独绘制，HUD 统一管理轮盘选择和击杀提示。
#include "viewer_hud.hpp"
#include "viewer_tactical_map.hpp"

#include <raymath.h>
#include <bit>
#include <cmath>

namespace viewer_ui {

// 据点和人物共用目录中的阵营色。中立据点的编号是 255，不能拿它当作数组下标。
Color FactionColor(const ViewerContent& content, int team) {
    return team==0 || team==1 ? content.Faction(team).accent_rgb : LIGHTGRAY;
}

// 同小队用本阵营更亮的信号色，换到另一方时整套标记跟着切换。
Color PlayerColor(const ViewerContent& content, const ViewerTeams& teams, unsigned local, unsigned slot) {
    const int side=teams.Team(slot);
    if (side==teams.Team(local) && teams.Squad(slot)==teams.Squad(local))
        return content.Faction(side).signal_rgb;
    return FactionColor(content,side);
}

// 击杀特效可能丢包，战绩则会随下一份快照补齐。只累计同一个人、同一条命增加的击杀数。
// 两帧之间若击杀多人，横幅直接显示累计数，声音只响一次。
static void TrackStreak(TacticalDisplay& d, const SimMatchHudState& h, int hp, double now) {
    const auto& stats=h.stats[h.local_slot_id];
    if (h.local_slot_id!=d.last_slot || stats.deaths!=d.last_deaths || stats.kills<d.last_kills || !hp) {
        d.streak=0;
        d.streak_until=0;
    } else if (stats.kills>d.last_kills) {
        d.streak+=stats.kills-d.last_kills;
        if (d.streak>=2 && !h.match_over) {
            d.streak_until=now+2.4;
            d.streak_cue=true;
        }
    }
    d.last_kills=stats.kills;
    d.last_deaths=stats.deaths;
}

// 把当帧游戏事件转换成有失效时间的本地显示记录，例如命中标记、敌方接触点和最近击杀。FFI 下一帧会重用内存，此处只保留所需数值。
static void TrackCombat(TacticalDisplay& d, const SimRenderView& v, const ViewerTeams& teams,
                        unsigned local, double now) {
    // 玩家换到另一名角色时清理旧角色的受击和命中提示。
    if (int(local)!=d.last_slot) {
        d.last_slot=int(local);
        d.hit_until=d.damage_until=0;
        d.hits={};
    }
    // 倒地后角色会离开渲染数组。名单保留整局，存活标记只来自这一帧。
    d.alive.fill(false);
    for (unsigned i=0; i<v.active_player_count; ++i) {
        unsigned slot=v.player_slot_ids[i];
        if (slot>=SIM_MAX_PLAYERS) continue;
        d.alive[slot]=v.player_health[i]>0;
        // FFI 不传大本营坐标。记下各槽首次出现的位置作为地图提示，按 Q 换人后也能找到对应标记。
        if (!d.roster[slot]) {
            const auto p=FromSoA(v.player_positions+3*i);
            d.first_positions[slot]={p.x,p.y,p.z};
            d.roster[slot]=true;
        }
        if (teams.Team(slot)==teams.Team(local)) continue;
        const auto p=FromSoA(v.player_positions+3*i);
        if (!v.player_health[i]) d.contacts[slot]={};
        else if (std::hypot(p.x-v.camera_pos[0],p.z-v.camera_pos[2])<=12.f)
            d.contacts[slot]={p.x,p.z,now+2.5};
    }
    for (unsigned i=0; i<v.fx_event_count; ++i) {
        const auto& e=v.fx_events[i];
        if (e.shooter_slot>=SIM_MAX_PLAYERS) continue;
        if (e.fx_type==SIM_FX_MUZZLE_FLASH) {
            d.contacts[e.shooter_slot]={e.pos[0],e.pos[2],now+2.5};
            continue;
        }
        if (e.target_slot>=SIM_MAX_PLAYERS ||
            (e.fx_type!=SIM_FX_IMPACT_PLAYER && e.fx_type!=SIM_FX_PLAYER_KILL)) continue;
        if (e.shooter_slot==local && teams.Team(e.target_slot)!=teams.Team(local)) {
            d.hit_until=now+.8;
            d.headshot=e.hit_zone==1;
            // 同一次致命命中会先报命中再报击杀，后一个事件应更新同一行。
            if (e.fx_type==SIM_FX_IMPACT_PLAYER || d.hits[0].until!=now+1.35)
                std::move_backward(d.hits.begin(),d.hits.end()-1,d.hits.end());
            d.hits[0]={v.fx_damage[i],d.headshot,e.fx_type==SIM_FX_PLAYER_KILL,now+1.35};
        }
        if (e.target_slot==local) {
            int attacker=ViewIndex(v,e.shooter_slot);
            if (attacker>=0) {
                auto p=FromSoA(v.player_positions+3*attacker);
                d.attack_source={p.x,p.z};
                d.damage_until=now+.85;
            }
        }
        if (e.fx_type==SIM_FX_PLAYER_KILL) {
            std::move_backward(d.kills.begin(),d.kills.end()-1,d.kills.end());
            d.kills.front()={e.shooter_slot,e.target_slot,e.hit_zone==1,now+5};
            d.contacts[e.target_slot]={};
        }
    }
}

// 根据当前时刻与提示到期时刻绘制标记、伤害来源和击杀记录。这里负责反馈的持续时间，生命与游戏结果仍从核心视图读取。
static void DrawCombatFeedback(const UiText& ui, const TacticalDisplay& d, const SimRenderView& v, const ViewerTeams& teams,
                               unsigned local, int hp, float yaw, double now) {
    const int w=GetScreenWidth(), h=GetScreenHeight();
    Vector2 center{w*.5f,h*.5f};
    // 爆头命中使用对方阵营的信号色。自己受伤时的红色边缘仍只代表危险。
    const auto enemy=ui.content.Faction(1-teams.Team(local)).signal_rgb;
    if (hp>0 && hp<=30) {
        Color blood=Fade(MAROON,.30f+.4f*(30-hp)/30.f), clear=Fade(MAROON,0);
        DrawRectangleGradientH(0,0,w/10,h,blood,clear);
        DrawRectangleGradientH(w-w/10,0,w/10,h,clear,blood);
        DrawRectangleGradientV(0,0,w,h/10,blood,clear);
        DrawRectangleGradientV(0,h-h/10,w,h/10,clear,blood);
    }
    if (d.damage_until>now) {
        const float angle=(yaw-std::atan2(d.attack_source.x-v.camera_pos[0],
                                          d.attack_source.y-v.camera_pos[2]))*RAD2DEG-90;
        DrawRing(center,58,67,angle-32,angle+32,24,Fade(RED,float(d.damage_until-now)/.85f));
    }
    if (d.hit_until>now) {
        float gap=4+9*std::max(0.f,float(d.hit_until-now)-.56f)/.24f;
        const Color tint=d.headshot ? enemy : RAYWHITE;
        for (int x : {-1,1}) for (int y : {-1,1}) {
            const Vector2 a{center.x+x*gap,center.y+y*gap};
            const Vector2 b{center.x+x*(gap+8),center.y+y*(gap+8)};
            DrawLineEx(a,b,4,frost::inset);
            DrawLineEx(a,b,2,tint);
        }
    }
    if (now<d.streak_until) {
        // 计分条下方留给据点进度，连杀提示稍靠近准星，最后半秒淡出。
        const float alpha=std::min(1.f,float(d.streak_until-now)*2);
        const Rectangle banner{center.x-103,center.y-123,206,34};
        const auto gold=Fade(frost::amber,alpha);
        frost::GlassCard(banner,Fade(frost::inset,.94f*alpha),gold);
        frost::AccentEdge(banner,gold);
        ui.fit(TextFormat(ui.label("%u KILL STREAK","%u 连杀"),d.streak),banner,20,gold);
    }
    float line=center.y+39;
    for (const auto& hit : d.hits) {
        if (hit.until<=now) continue;
        const char* message=hit.eliminated
            ? (hit.headshot ? ui.label("HEADSHOT","爆头击杀") : ui.label("ELIMINATION","击杀"))
            : TextFormat("%s %u",hit.headshot ? ui.label("HEAD HIT","命中头部") : ui.label("HIT","命中"),hit.damage);
        const float alpha=std::min(1.f,float(hit.until-now)*3);
        // 默认场景很亮，给白字加一层暗色衬底。显示实际命中伤害，击杀时只显示核心确认的结果。
        const float width=ui.width(message,16)+26;
        DrawRectangleRounded({center.x-width/2,line-11,width,22},1,6,Fade(frost::inset,.87f*alpha));
        ui.center(message,{center.x,line},16,Fade(hit.headshot ? enemy : frost::white,alpha));
        line+=25;
    }
    float y=14;
    for (const auto& k : d.kills) {
        if (k.until<=now) continue;
        const float opacity=std::min(1.f,float(k.until-now));
        const auto color=[&](unsigned slot) { return Fade(PlayerColor(ui.content,teams,local,slot),opacity); };
        const Rectangle row{w-208.f,y,194,28};
        frost::GlassCard(row,Fade(hud_panel,.9f*opacity),Fade(frost::edge,.22f*opacity));
        frost::AccentEdge(row,color(k.shooter));
        ui.draw(TextFormat("#%02u",k.shooter),row.x+15,y+6,16,color(k.shooter));
        ui.center(k.headshot ? ui.label("HEADSHOT","爆头击杀") : ui.label("eliminated","击杀"),
                  {row.x+97,y+14},15,Fade(k.headshot ? frost::amber : frost::white,opacity));
        ui.draw(TextFormat("#%02u",k.target),row.x+151,y+6,16,color(k.target));
        y+=32;
    }
}

// 票数始终按核心的阵营编号排列，卡片顶边标出本机阵营。标题最后画，避免被投影到屏幕上的标记盖住。
static void DrawTickets(const UiText& ui, const SimMatchHudState& h, int team, unsigned ticket_peak) {
    const int w=GetScreenWidth();
    const Rectangle panel{w*.5f-146,12,292,70};
    frost::GlassCard(panel);
    frost::AccentEdge(panel,FactionColor(ui.content,team),true);
    ui.fit(MatchName(ui),{panel.x+10,19,panel.width-20,22},17);
    for (int t=0; t<2; ++t) {
        const auto& faction=ui.content.Faction(t);
        float x=panel.x+12+t*140;
        ui.fit(TextFormat(ui.label("%s  %u","%s  %u 票"),faction.Name(ui.chinese),unsigned(h.tickets[t])),
               {x,41,128,22},19,faction.signal_rgb);
        frost::Progress({x,68,128,5},float(h.tickets[t])/ticket_peak,faction.accent_rgb);
    }
}

// 只在本帧暂存小队成员的数组下标。每次换人把自己排在首行，下面用实际生命值画条，灰字表示阵亡。
static void DrawSquad(const UiText& ui, const SimMatchHudState& h, const SimRenderView& v,
                      const ViewerTeams& teams, const SimLocalUiExtras& extras) {
    std::array<unsigned,8> members{};
    unsigned count=0;
    const auto local=h.local_slot_id;
    const int self=ViewIndex(v,local);
    if (self>=0) members[count++]=unsigned(self);
    for (unsigned i=0; i<v.active_player_count && count<members.size(); ++i) {
        const auto slot=v.player_slot_ids[i];
        if (slot!=local && teams.Team(slot)==teams.Team(local) && teams.Squad(slot)==teams.Squad(local))
            members[count++]=i;
    }
    // 以小地图的上边为锚点，给左上角的 F9 遥测留空间。八人小队在最小窗口里也能放下。
    const float bottom=GetScreenHeight()-RadarSize()-63.f;
    const float height=60+21.f*count;
    const Rectangle card{11,bottom-height,194,height};
    const auto& side=ui.content.Faction(teams.Team(local));
    frost::GlassCard(card,frost::inset);
    frost::AccentEdge(card,side.accent_rgb);
    ui.fit(TextFormat(ui.label("%s  /  SQUAD   %u ALIVE","%s小队    %u 人存活"),side.Name(ui.chinese),unsigned(h.squad_alive)),
           {card.x+9,card.y+7,card.width-18,20},16,side.signal_rgb);
    for (unsigned row=0; row<count; ++row) {
        const unsigned i=members[row], slot=v.player_slot_ids[i], hp=v.player_health[i];
        const float y=card.y+32+21*row;
        const Color color=!hp ? frost::dim : slot==local ? frost::white : side.signal_rgb;
        ui.draw(TextFormat("%s#%02u",slot==local ? "> " : "  ",slot),card.x+12,y,14,color);
        frost::Progress({card.x+62,y+5,78,5},hp/100.f,color);
        ui.center(hp ? TextFormat("%u",hp) : ui.label("OUT","阵亡"),{card.x+165,y+7},14,color);
    }
    // 核心给的下一位槽号按本地四人小队计算。独服的小队按房间名单分配，这时只提示按键，避免显示错误目标。
    const bool can_swap=teams.core_local && extras.squad_next_slot<SIM_MAX_PLAYERS && extras.squad_next_slot!=local;
    ui.draw(can_swap ? TextFormat(ui.label("[Q] Swap to #%02u","[Q] 切换至 #%02u"),unsigned(extras.squad_next_slot))
                     : ui.label("[Q] Squad swap","[Q] 切换队员"),card.x+13,bottom-22,14,frost::muted);
}

// 名称取自当前语言的目录。弹匣上限和换弹总步数跟随核心，剩余弹量和剩余步数则每帧从 HUD 读取。
static void DrawEquipment(const UiText& ui, const SimMatchHudState& h, const SimLocalUiExtras& extras, Color tint) {
    const char* poses[]={ui.label("STAND","站立"),ui.label("CROUCH","蹲伏"),ui.label("SPRINT","冲刺"),
                         ui.label("CROUCH RUN","蹲跑"),ui.label("SLIDE","滑铲"),ui.label("VAULT","翻越")};
    const auto& weapon=ui.content.Weapon(h.weapon);
    const float x=GetScreenWidth()-348.f, y=GetScreenHeight()-168.f;
    const Rectangle panel{x,y,334,154};
    frost::GlassCard(panel,frost::inset);
    frost::AccentEdge(panel,tint,true);
    // 只展示当前装备所在的这一页。条目少时均分整行，条目多时也能看清当前短名。
    constexpr unsigned per_page=Deployment::cards_per_page;
    const unsigned first=h.weapon/per_page*per_page;
    const unsigned end=std::min(first+per_page,unsigned(ui.content.weapons.size()));
    for (unsigned i=first; i<end; ++i) {
        const float step=320.f/(end-first);
        const Rectangle pill{x+9+step*(i-first),y+10,step-4,26};
        const auto* name=ui.content.weapons[i].Short(ui.chinese);
        const auto* label=i<9 ? TextFormat("%u %s",i+1,name) : name;
        frost::Pill(pill,i==h.weapon,false,true,tint);
        ui.fit(label,{pill.x+4,pill.y,pill.width-8,26},14,i==h.weapon ? frost::inset : frost::muted);
    }
    const unsigned magazine=weapon.info.ammo;
    const float ammo=float(h.ammo)/std::max(1u,magazine);
    const Color ammo_color=ammo<=.2f ? frost::amber : frost::white;
    ui.fit(TextFormat("%02u",unsigned(h.ammo)),{x+12,y+43,65,38},36,ammo_color);
    ui.fit(TextFormat("/ %02u",magazine),{x+78,y+52,58,26},20,frost::muted);
    frost::Progress({x+14,y+86,120,5},ammo,ammo_color);
    ui.fit(weapon.Name(ui.chinese),{x+150,y+40,170,22},17);
    if (h.reload_ticks) {
        ui.fit(TextFormat(ui.label("Reload  %.1f s","换弹中  %.1f 秒"),h.reload_ticks/60.f),
               {x+150,y+63,170,20},16,frost::amber);
        const float total=std::max(1.f,float(weapon.info.reload_ticks));
        frost::Progress({x+150,y+86,170,5},1-h.reload_ticks/total,frost::amber);
    } else {
        ui.fit(ui.label("[R] Reload","[R] 换弹"),{x+150,y+63,170,20},16,frost::muted);
    }
    const Rectangle pose{x+12,y+103,95,36};
    frost::Pill(pose,false);
    ui.fit(poses[std::min<int>(h.stance,5)],{pose.x+5,pose.y,85,pose.height},15,tint);
    const char* slide=extras.slide_cooldown ? TextFormat(ui.label("[C] Slide  %.1f s","[C] 滑铲冷却  %.1f 秒"),
                                                        extras.slide_cooldown/60.f)
                                            : ui.label("[C] Slide ready","[C] 可滑铲");
    ui.draw(slide,x+121,y+102,15);
    const char* vault=extras.vault_ticks ? ui.label("VAULTING","翻越中") :
                      extras.can_vault_hint ? ui.label("[SPACE] Vault","[Space] 翻越") : ui.label("[SPACE] Jump","[Space] 跳跃");
    ui.draw(vault,x+121,y+125,15,extras.can_vault_hint ? frost::amber : frost::muted);
}

// 轮盘先按本局旗点数放 A、B……，再放原有的五种普通短语。界面语言只影响文字，不影响扇区编号。
static constexpr int kCallCount=5;
static const char* CallText(const UiText& ui, int call) {
    const char* messages[kCallCount]={ui.label("Attack","进攻"),ui.label("Defend","防守"),
        ui.label("Need ammo","需要弹药"),ui.label("Thanks","谢谢"),ui.label("Follow me","跟我来")};
    return messages[call];
}

// 第一格在正上方，顺时针数。绘制和松键确认共用同一个角度算法，中央留出取消区。
static int CommoSector(Vector2 direction, int count) {
    if (Vector2LengthSqr(direction)<=16.f*16.f) return -1;
    const float width=360.f/count;
    const float degrees=std::atan2(direction.y,direction.x)*RAD2DEG;
    return int(std::fmod(degrees+450.f+width*.5f,360.f)/width)%count;
}

// 在画地图前处理松键，这样雷达标点、视野标点和提示音都能在同一帧出现。
// 这里只记录本机指令，既不改模拟输入位，也不向服务器发送额外数据。
static void UpdateCommo(TacticalDisplay& d, const SimMatchHudState& h, int team, bool interactive, double now) {
    if (!interactive || !IsWindowFocused()) {
        d.choosing_call=false;
        return;
    }
    if (IsKeyDown(KEY_V)) {
        if (!d.choosing_call) d.call_direction={};
        d.choosing_call=true;
        d.call_direction=Vector2ClampValue(Vector2Add(d.call_direction,GetMouseDelta()),0,122);
        return;
    }
    if (!d.choosing_call) return;
    d.choosing_call=false;
    const int pick=CommoSector(d.call_direction,h.flag_count+kCallCount);
    if (pick<0) return;
    if (pick<h.flag_count) {
        d.order=pick;
        d.defending=h.flags[pick].owner==team;
        d.order_until=now+8;
        d.call_until=0;
    } else {
        d.call=pick-h.flag_count;
        d.call_until=now+3;
    }
    d.radio_cue=true;
}

static void DrawCommo(const UiText& ui, const TacticalDisplay& d, const SimMatchHudState& h,
                      const bf_format::SmapData& map, int team) {
    if (!d.choosing_call) return;
    const int count=h.flag_count+kCallCount;
    const int pick=CommoSector(d.call_direction,count);
    const float width=360.f/count;
    const Vector2 center{GetScreenWidth()*.5f,GetScreenHeight()*.5f};
    const auto signal=ui.content.Faction(team).signal_rgb;
    const float text_width=std::min(76.f,176.f*std::sin(.5f*width*DEG2RAD));
    for (int i=0; i<count; ++i) {
        const bool point=i<h.flag_count;
        const float angle=-90.f+width*i;
        const float half=width*.5f-1;
        const Color tint=i==pick ? signal : point ? frost::glass : frost::inset;
        DrawRing(center,52,145,angle-half,angle+half,18,tint);
        // 每个据点扇区外沿是归属方颜色，灰色代表中立。中央文字预告松开 V 后的动作。
        if (point) DrawRing(center,141,145,angle-half,angle+half,18,FactionColor(ui.content,h.flags[i].owner));
        const float x=center.x+99*std::cos(angle*DEG2RAD), y=center.y+99*std::sin(angle*DEG2RAD);
        const auto* label=point ? FlagName(map,i) : CallText(ui,i-h.flag_count);
        ui.fit(label,{x-text_width/2,y-12,text_width,24},point ? 22 : 15,i==pick ? frost::inset : frost::white);
    }
    const auto* action=pick<0 ? ui.label("Cancel","取消") :
        pick>=h.flag_count ? CallText(ui,pick-h.flag_count) :
        h.flags[pick].owner==team ? ui.label("Defend","防守") : ui.label("Attack","进攻");
    DrawCircleV(center,49,frost::inset);
    ui.center("[V]",{center.x,center.y-12},16,frost::muted);
    ui.fit(action,{center.x-41,center.y,82,24},17,signal);
    // 鼠标只决定方向。把选中圆点放在外沿，避免挡住 A 至 E 或短语文字。
    if (pick>=0) {
        const auto tip=Vector2Add(center,Vector2Scale(Vector2Normalize(d.call_direction),133.f));
        DrawCircleV(tip,6,frost::inset);
        DrawCircleV(tip,4,GOLD);
    }
}

// 普通短语显示三秒，据点指令显示八秒。临时借用快捷键栏，避免与准星附近的命中反馈重叠。
static const char* SquadMessage(const UiText& ui, const TacticalDisplay& d, const bf_format::SmapData& map, double now) {
    if (d.call>=0 && now<d.call_until)
        return TextFormat(ui.label("SQUAD   /   %s","小队 · %s"),CallText(ui,d.call));
    if (d.order>=0 && now<d.order_until)
        return TextFormat(ui.label("SQUAD   /   %s %s","小队 · %s %s"),
                          d.defending ? ui.label("Defend","防守") : ui.label("Attack","进攻"),FlagName(map,d.order));
    return nullptr;
}

// 道具名称随语言切换，剩余时间来自本局的会话。读不到可用配装时用灰色提示，不能误报就绪。
static void DrawGadget(const UiText& ui, const TacticalDisplay& d, Rectangle box, Color tint) {
    const bool equipped=d.gadget_available && d.gadget_id<ui.content.gadgets.size();
    const bool cooling=d.gadget_seconds>0;
    const Color ink=!equipped ? frost::dim : cooling ? frost::amber : tint;
    frost::GlassCard(box,frost::inset,frost::edge);
    const Rectangle key{box.x+8,box.y+7,39,30};
    frost::GlassCard(key,ink,ink,5);
    ui.fit("[G]",key,17,frost::inset);
    if (!equipped) {
        ui.fit(ui.label("Gadget unavailable","道具不可用"),{box.x+52,box.y,box.width-60,box.height},16,ink);
        return;
    }
    const auto& item=ui.content.gadgets[d.gadget_id];
    ui.fit(item.Name(ui.chinese),{box.x+52,box.y+4,box.width-128,23},16);
    const char* state=cooling ? TextFormat(ui.label("%.1f s","%.1f 秒"),std::ceil(10*d.gadget_seconds)/10)
                              : ui.label("READY","就绪");
    ui.fit(state,{box.x+box.width-72,box.y+4,64,23},15,ink);
    // 破片手雷 720 步，其余道具 900 步。进度条从空到满，长短与画面帧率无关。
    const float seconds=d.gadget_id==2 ? 12.f : 15.f;
    frost::Progress({box.x+55,box.y+30,box.width-66,5},1-d.gadget_seconds/seconds,ink);
}

// 只使用左右两块面板之间的空隙。小窗口自动缩短提示，保证不盖住地图或弹量。
static void DrawShortcuts(const UiText& ui, const TacticalDisplay& d, const bf_format::SmapData& map,
                          Color tint, double now) {
    const float left=RadarSize()+28.f, right=GetScreenWidth()-362.f;
    const float width=std::min(420.f,right-left);
    if (width<190) return;
    const float x=std::clamp((GetScreenWidth()-width)/2,left,right-width);
    const float y=GetScreenHeight()-42.f;
    const float badge=std::min(280.f,width);
    DrawGadget(ui,d,{x+(width-badge)/2,y-51,badge,44},tint);
    frost::GlassCard({x,y,width,28});
    if (const char* call=SquadMessage(ui,d,map,now)) {
        ui.fit(call,{x+8,y,width-16,28},17,tint);
        return;
    }
    const char* keys=width<320 ? ui.label("Esc Menu   Tab Scores   F8 EN/ZH","Esc 菜单   Tab 战绩   F8 中英")
                              : ui.label("Esc Menu   Tab Scores   V Comms   M Map   F8 EN/ZH   F9 Stats",
                                         "Esc 菜单   Tab 计分板   V 指令   M 地图   F8 中英   F9 遥测");
    ui.fit(keys,{x+8,y,width-16,28},14,frost::muted);
}

// 准星只叠加在画面上。开镜和收镜时共用相机的过渡进度，避免视角还没变化遮罩就突然变黑。
static void DrawScope(float vertical_fov, float opacity) {
    const int w=GetScreenWidth(),h=GetScreenHeight();
    const Vector2 center{w*.5f,h*.5f};
    const float radius=.44f*std::min(w,h);
    const Color ink=Fade(BLACK,opacity);
    DrawRing(center,radius,float(w+h),0,360,160,ink);
    DrawRing(center,radius-4,radius,0,360,120,Fade(DARKGRAY,opacity));
    DrawLine(int(center.x-radius),int(center.y),int(center.x+radius),int(center.y),ink);
    DrawLine(int(center.x),int(center.y-radius),int(center.x),int(center.y+radius),ink);
    // 缩放时按相机视角重新计算刻度间隔，让同一角度在屏幕上占用正确的像素数。
    const float focal_pixels=h*.5f/std::tan(vertical_fov*DEG2RAD*.5f);
    const int marks=std::min(80,int(std::atan(radius/focal_pixels)/.005f));
    for (int i=-marks; i<=marks; ++i) {
        if (!i) continue;
        const float offset=std::tan(i*.005f)*focal_pixels;
        const int tick=i%2==0 ? 4 : 2;
        DrawLine(int(center.x+offset),int(center.y)-tick,int(center.x+offset),int(center.y)+tick,ink);
        DrawLine(int(center.x)-tick,int(center.y+offset),int(center.x)+tick,int(center.y+offset),ink);
    }
    DrawCircleV(center,1.5f,Fade(frost::red,opacity));
}

static void DrawAdsReticle(const UiText& ui, const ViewerWeapon& weapon, float fov, float ads, float range) {
    if (weapon.category=="sniper" || weapon.visual_archetype=="bolt_sniper") {
        DrawScope(fov,ads);
        return;
    }
    const Vector2 center{GetScreenWidth()*.5f,GetScreenHeight()*.5f};
    const float scale=std::clamp(GetScreenHeight()/720.f,.85f,1.8f);
    const auto point=[&](float x,float y) { return Vector2{center.x+x*scale,center.y+y*scale}; };
    const Color edge=Fade(frost::inset,ads);
    const Color light=Fade(frost::white,ads);
    // 先画深色描边，再画亮线，这样对着晴空和暗墙都清楚。
    const auto stroke=[&](float x1,float y1,float x2,float y2) {
        DrawLineEx(point(x1,y1),point(x2,y2),4*scale,edge);
        DrawLineEx(point(x1,y1),point(x2,y2),1.5f*scale,light);
    };
    if (weapon.category=="launcher" || weapon.visual_archetype=="rocket_launcher") {
        // 测距只取游戏镜头前方第一处场景表面。看向天空或超出查询范围时不显示假距离。
        for (float side : {-1.f,1.f}) {
            stroke(0,0,side*6,6);
            stroke(side*13,0,side*52,0);
            for (int i=0; i<4; ++i) {
                const float x=side*(16+12*i);
                stroke(x,-3,x,i%2 ? 6 : 3);
            }
            stroke(side*16,15,side*3,15);
            stroke(side*10,26,side*3,26);
        }
        const auto top=point(0,-26);
        DrawRectangleRounded({top.x-43*scale,top.y-11*scale,86*scale,22*scale},.45f,5,Fade(frost::inset,.9f*ads));
        ui.center(range>=0 ? TextFormat(ui.label("~%.0f m","约 %.0f 米"),range) : "--",top,16*scale,Fade(frost::amber,ads));
        return;
    }
    // 两侧护翼中间留空，让中心红点和短暂的命中叉能同时看清。
    for (float side : {-1.f,1.f}) {
        stroke(side*19,7,side*24,-9);
        stroke(side*19,7,side*32,20);
    }
    DrawRing(center,25*scale,29*scale,34,146,28,edge);
    DrawRing(center,26*scale,27*scale,34,146,28,light);
    DrawCircleV(center,3.5f*scale,edge);
    DrawCircleV(center,2.1f*scale,Fade(RED,ads));
}

// 核心只传五项原始战绩。计分板与赛果沿用同一个积分公式，先转成 64 位再相乘，方便累加全队。
using ScoreValues=std::array<unsigned long long,6>;

static constexpr ScoreValues ScoreRow(const SimSlotStats& s) {
    const auto score=100ull*s.kills+25ull*s.headshots+250ull*s.captures+75ull*s.buildings_broken;
    return {score,s.kills,s.deaths,s.headshots,s.captures,s.buildings_broken};
}

// 第一列给积分多留些空间，后面五列等宽。标题和数字都在同一格内居中，缩小窗口也不会串行。
static void DrawStats(const UiText& ui, Rectangle box, const ScoreValues* values=nullptr) {
    const char* labels[]={ui.label("Score","积分"),ui.label("K","击杀"),ui.label("D","死亡"),
                          ui.label("HS","爆头"),ui.label("CAP","占点"),ui.label("BLD","拆楼")};
    const float unit=box.width/6.6f;
    for (unsigned i=0;i<std::size(labels);++i) {
        const float width=i==0 ? 1.6f*unit : unit;
        const char* text=values ? TextFormat("%llu",(*values)[i]) : labels[i];
        const Color ink=!values ? frost::muted : i==0 ? frost::amber : frost::white;
        ui.fit(text,{box.x+1,box.y,width-2,box.height},std::min(18.f,box.height-5),ink);
        box.x+=width;
    }
}

// 两边分别排榜。已阵亡的队员也占一行，同分时按槽号固定顺序，避免名单来回跳动。
static void DrawScoreboard(const UiText& ui, TacticalDisplay& d, const SimMatchHudState& h, const ViewerTeams& teams) {
    const float width=std::min(1080.f,GetScreenWidth()-24.f), x=(GetScreenWidth()-width)*.5f, y=30;
    const float height=std::max(140.f,GetScreenHeight()-2*y), column=width/2;
    // 每个槽只会出现一次，固定容量可以避免按住 Tab 时每帧都申请内存。
    std::array<std::array<unsigned,SIM_MAX_PLAYERS>,2> slots{};
    std::array<int,2> count{};
    for (unsigned slot=0;slot<d.roster.size();++slot) {
        const auto& stat=h.stats[slot];
        if (!d.roster[slot] && slot!=h.local_slot_id && !ScoreRow(stat)[0] && !stat.deaths) continue;
        const int side=teams.Team(slot);
        slots[side][count[side]++]=slot;
    }
    const int rows=std::max(1,int((height-126)/21));
    const int max_scroll=std::max(0,std::max(count[0],count[1])-rows);
    d.board_offset=std::clamp(d.board_offset-int(GetMouseWheelMove()),0,max_scroll);
    frost::GlassCard({x,y,width,height},{12,21,28,248});
    ui.fit(TextFormat(ui.label("%s    /    SCOREBOARD","%s · 计分板"),MatchName(ui)),{x+12,y+6,width-24,31},22);
    for (int side=0;side<2;++side) {
        auto& order=slots[side];
        std::sort(order.begin(),order.begin()+count[side],[&](unsigned a,unsigned b) {
            const auto left=ScoreRow(h.stats[a])[0], right=ScoreRow(h.stats[b])[0];
            return left!=right ? left>right : a<b;
        });
        const float col=x+side*column+8, span=column-16;
        const auto& faction=ui.content.Faction(side);
        const Rectangle banner{col,y+42,span,31};
        frost::GlassCard(banner,Fade(faction.accent_rgb,.2f));
        frost::AccentEdge(banner,faction.accent_rgb);
        ui.fit(TextFormat(ui.label("%s    %u tickets","%s    剩余 %u 票"),faction.Name(ui.chinese),unsigned(h.tickets[side])),
               {col+8,y+42,span-16,31},19,faction.signal_rgb);
        ui.fit(ui.label("SLOT","队员"),{col,y+77,span*.21f,20},14,frost::muted);
        ui.fit(ui.label("STATE","状态"),{col+span*.21f,y+77,span*.13f,20},14,frost::muted);
        DrawStats(ui,{col+span*.34f,y+77,span*.66f,20});
        for (int row=0;row<rows && row+d.board_offset<count[side];++row) {
            const unsigned slot=order[d.board_offset+row];
            const float top=y+100+row*21;
            const bool self=slot==h.local_slot_id, alive=d.alive[slot];
            if (self) DrawRectangleRec({col,top,span,20},Fade(faction.accent_rgb,.28f));
            else if (row%2) DrawRectangleRec({col,top,span,20},Fade(frost::white,.04f));
            ui.fit(TextFormat(self ? "#%02u [YOU]" : "#%02u",slot),{col+1,top,span*.21f-2,20},15,faction.signal_rgb);
            ui.fit(alive ? ui.label("Alive","存活") : ui.label("Out","阵亡"),{col+span*.21f,top,span*.13f,20},14,
                   alive ? frost::white : frost::dim);
            const auto values=ScoreRow(h.stats[slot]);
            DrawStats(ui,{col+span*.34f,top,span*.66f,20},&values);
        }
    }
    if (max_scroll) ui.center(ui.label("Wheel to scroll","滚轮翻页"),{GetScreenWidth()*.5f,y+height-13},14,LIGHTGRAY);
}

// 结算层可在禁用交互时继续绘制。只有允许交互且本帧按下鼠标，按钮才触发返回动作。
static bool ResultButton(const UiText& ui, Rectangle box,const char* text,bool interactive) {
    bool hover=interactive && CheckCollisionPointRec(GetMousePosition(),box);
    frost::Pill(box,hover,false,interactive);
    ui.center(text,{box.x+box.width/2,box.y+box.height/2},16,hover ? BLACK : WHITE);
    return hover && IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
}

// 阵亡或中途离场的角色也可能有贡献，按全部槽的最终战绩汇总。胜负始终以核心公布的获胜阵营为准。
static TacticalAction DrawResult(const UiText& ui, const SimMatchHudState& h, const ViewerTeams& teams, bool interactive) {
    const float width=std::min(680.f,GetScreenWidth()-24.f);
    const float x=(GetScreenWidth()-width)*.5f, y=GetScreenHeight()*.5f-160;
    const Rectangle panel{x,y,width,320};
    const int local_team=teams.Team(h.local_slot_id);
    const auto& own=ui.content.Faction(local_team);
    const char* title=h.winner_team>1 ? ui.label("DRAW","平局") :
                      h.winner_team==local_team ? ui.label("VICTORY","胜利") : ui.label("DEFEAT","战败");
    frost::GlassCard(panel,{15,26,33,250});
    frost::AccentEdge(panel,FactionColor(ui.content,h.winner_team),true);
    ui.center(title,{GetScreenWidth()*.5f,y+27},30,h.winner_team==local_team ? own.signal_rgb : WHITE);
    ui.fit(MatchName(ui),{x+16,y+47,width-32,25},19);
    std::array<ScoreValues,2> totals{};
    unsigned best=h.local_slot_id;
    for (unsigned slot=0;slot<SIM_MAX_PLAYERS;++slot) {
        const auto values=ScoreRow(h.stats[slot]);
        auto& sum=totals[teams.Team(slot)];
        for (unsigned i=0;i<sum.size();++i) sum[i]+=values[i];
        if (h.stats[slot].kills>h.stats[best].kills) best=slot;
    }

    // 队名、最终票数单独占两列，右边六列与计分板顺序相同。最后一行只显示本机角色。
    const float col=x+14, span=width-28, stats_x=col+.34f*span;
    ui.fit(ui.label("Team totals","阵营总计"),{col,y+79,span*.2f,22},16,frost::muted);
    ui.fit(ui.label("Tickets","最终票数"),{col+span*.2f,y+79,span*.14f,22},16,frost::muted);
    DrawStats(ui,{stats_x,y+79,span*.66f,22});
    for (int side=0;side<2;++side) {
        const auto& faction=ui.content.Faction(side);
        const float top=y+106+side*34;
        const Rectangle row{col,top,span,31};
        frost::GlassCard(row,Fade(faction.accent_rgb,.19f));
        frost::AccentEdge(row,faction.accent_rgb);
        ui.fit(faction.Name(ui.chinese),{col+7,top,span*.2f-10,31},18,faction.signal_rgb);
        ui.fit(TextFormat("%u",unsigned(h.tickets[side])),{col+span*.2f,top,span*.14f,31},18,faction.signal_rgb);
        DrawStats(ui,{stats_x,top,span*.66f,31},&totals[side]);
    }
    const auto personal=ScoreRow(h.stats[h.local_slot_id]);
    ui.fit(TextFormat(ui.label("YOUR SLOT  #%02u","个人战绩  #%02u"),unsigned(h.local_slot_id)),
           {col,y+180,span*.34f,29},18,own.signal_rgb);
    DrawStats(ui,{stats_x,y+180,span*.66f,29},&personal);
    ui.fit(TextFormat(ui.label("TOP FRAGGER   #%02u   /   %u kills","击杀最多   #%02u   /   %u 次击杀"),best,h.stats[best].kills),
           {col,y+219,span,28},18,GOLD);
    const float half=(width-42)*.5f;
    if (ResultButton(ui,{x+14,y+265,half,39},ui.label("PLAY AGAIN","再来一局"),interactive)) return TacticalAction::Replay;
    if (ResultButton(ui,{x+28+half,y+265,half,39},ui.label("OPEN MENU","打开菜单"),interactive)) return TacticalAction::Menu;
    return TacticalAction::None;
}

// 靶场没有旗点和票数。这里展示最近一次命中和门楼剩余的块数，让人能对照画面检查。
// 右键在这个场景沿用爆炸弹操作，战术地图的开镜提示只在战术界面出现。
void DrawBallisticsHud(const UiText& ui, const SimBallisticFx& hit, unsigned collapse_count,
                       const SimRenderView& view, bool online) {
    const Rectangle panel{12,12,484,96};
    frost::GlassCard(panel);
    frost::AccentEdge(panel,frost::blue);
    ui.draw(online ? ui.label("LMB Rifle   RMB / G Explosive","左键 步枪   右键 / G 爆炸弹")
                   : ui.label("LMB Rifle   RMB / G Explosive   F7 Reset","左键 步枪   右键 / G 爆炸弹   F7 重置"),
            26,23,18);
    const char* zones[]={"",ui.label("Head","头部"),ui.label("Torso","躯干"),ui.label("Limb","四肢")};
    const unsigned zone=hit.event.hit_zone;
    const char* last=ui.label("Last hit  --","最近命中  --");
    if (zone>0 && zone<4)
        last=TextFormat(ui.label("Last hit  %s   Damage %u   Rewind %u ticks","最近命中  %s   伤害 %u   回溯 %u 步"),
                        zones[zone],unsigned(hit.damage),unsigned(hit.rewind_ticks));
    ui.draw(last,26,51,18,frost::amber);
    const unsigned alive=view.building_count ? unsigned(std::popcount(view.building_alive_masks[0])) : 0;
    ui.draw(TextFormat(ui.label("Gatehouse %u / 12   Last collapse %u","门楼剩余 %u / 12   上次倒塌 %u 块"),
                       alive,collapse_count),26,78,17,hud_ally);
}

// F9 在本地沙盘显示三条时间线。预测是自己先走到哪一步，权威是服务端算到哪一步，
// 插值是屏幕把远端角色画在哪两步之间。这里用模拟的单程步数估计往返时间，单位是毫秒。
void DrawSandboxTelemetry(const UiText& ui, const SimRenderView& view, std::uint64_t server_tick,
                          bool jitter, bool smooth, bool authority, bool interpolate, unsigned one_way_ticks) {
    const float y=GetScreenHeight()-190.f;
    const Rectangle panel{12,y,std::min(GetScreenWidth()-24.f,790.f),178};
    frost::GlassCard(panel);
    frost::AccentEdge(panel,frost::blue);
    ui.draw(ui.label("WASD move   Mouse orbit   Wheel zoom   Space jump   Ctrl crouch   K push",
                     "WASD 移动   鼠标旋转   滚轮缩放   Space 跳跃   Ctrl 蹲伏   K 横推"),26,y+13,18);
    ui.draw(TextFormat(ui.label("Predicted  %u","绿色预测  %u"),view.local_pred_tick),26,y+43,18,hud_squad);
    ui.draw(TextFormat(ui.label("Authority  %llu","红色权威  %llu"),
                       static_cast<unsigned long long>(server_tick)),232,y+43,18,hud_enemy);
    ui.draw(TextFormat(ui.label("Remote  %u + %.2f","远端插值  %u + %.2f"),
                       view.remote_interp_tick,view.remote_interp_alpha),452,y+43,18,hud_ally);
    ui.draw(TextFormat(ui.label("Ack tick %u   Error %.3f cm   RTT %.1f ms","确认步 %u   误差 %.3f 厘米   往返 %.1f 毫秒"),
                       view.last_ack_tick,100.f*std::sqrt(view.last_position_error_squared),
                       2.0*one_way_ticks*(1000.0/60.0)),26,y+73,18);
    ui.draw(TextFormat(ui.label("Rollbacks %llu   Last replay %u ticks   %s","累计回滚 %llu 次   上次重演 %u 步   %s"),
                       static_cast<unsigned long long>(view.rollback_count),view.last_replayed_ticks,
                       view.last_rollback_changed_buildings ? ui.label("Building mask","建筑状态变化") : ""),
            26,y+103,18);
    const auto state=[&](bool on){ return on ? ui.label("ON","开") : ui.label("OFF","关"); };
    ui.draw(TextFormat(ui.label("J Jitter %s   F1 Smoothing %s   F2 Authority %s   F3 Interpolation %s",
                                "J 抖动 %s   F1 平滑 %s   F2 权威 %s   F3 插值 %s"),
                       state(jitter),state(smooth),state(authority),state(interpolate)),26,y+137,17,frost::muted);
}

// 联机面板显示实测数据。尚未收到确认时往返耗时为负，用短横线表示暂时没有样本。
void DrawNetworkHud(const UiText& ui, const SimRenderView& view, const SimLocalUiExtras& extras,
                    SimClientNetState status, int slot, bool tactical, double reload_ms, bool reload_ok) {
    const Rectangle panel=tactical ? Rectangle{12,12,230,94}
                                   : Rectangle{12,GetScreenHeight()-111.f,GetScreenWidth()-24.f,99};
    frost::GlassCard(panel,frost::inset);
    frost::AccentEdge(panel,hud_ally);
    const char* connection=status==SIM_NET_CONNECTED ? ui.label("connected","已连接") : ui.label("connecting","连接中");
    ui.draw(TextFormat(ui.label("UDP %s   slot %d","UDP %s   槽位 %d"),connection,slot),26,panel.y+10,16,hud_ally);
    const char* rtt=extras.rtt_ms<0 ? "--" : TextFormat("%.1f ms",extras.rtt_ms);
    ui.fit(TextFormat(ui.label("ACK %u   RTT %s","确认 %u   往返 %s"),view.last_ack_tick,rtt),
           {23,panel.y+32,208,17},15);
    ui.fit(TextFormat(ui.label("RX %.1f / TX %.1f kbps","收 %.1f / 发 %.1f kbps"),extras.rx_kbps,extras.tx_kbps),
           {23,panel.y+53,208,17},15,hud_ally);
    if (tactical) {
        ui.draw(TextFormat(ui.label("Simulated drops %u","模拟丢包 %u"),extras.dropped_packets),26,panel.y+74,14,frost::muted);
    } else {
        const int index=slot<0 ? -1 : ViewIndex(view,unsigned(slot));
        const unsigned hp=index<0 ? 0 : view.player_health[index];
        ui.draw(TextFormat(ui.label("HP %u | Players %u | F5 reload %.2f ms","生命 %u   玩家 %u   F5 重载 %.2f 毫秒"),
                           hp,view.active_player_count,reload_ms),26,panel.y+74,16,reload_ok ? frost::white : hud_enemy);
    }
}

// 本地征服模式没有网络往返，改为显示预测步、确认步以及纠正预测时重演了几步。
void DrawPredictionHud(const UiText& ui, const SimRenderView& view) {
    const Rectangle panel{12,12,230,80};
    frost::GlassCard(panel,frost::inset);
    frost::AccentEdge(panel,hud_ally);
    ui.draw(ui.label("F9   LOCAL TELEMETRY","F9   本地遥测"),26,21,16,hud_ally);
    ui.fit(TextFormat(ui.label("Prediction %u   ACK %u","预测 %u   确认 %u"),view.local_pred_tick,view.last_ack_tick),
           {23,43,208,17},15);
    ui.fit(TextFormat(ui.label("Rollbacks %llu   Replay %u","回滚 %llu 次   重演 %u 步"),
                      static_cast<unsigned long long>(view.rollback_count),view.last_replayed_ticks),
           {23,65,208,17},15,frost::muted);
}

// 组合局内的旗点、装备、小地图和提示。先处理本帧的临时事件，画面才能展示刚出现的反馈；比赛结束时改为返回结算页的按钮动作。
TacticalAction DrawConquestHud(const UiText& ui, TacticalDisplay& d, const SimMatchHudState& h, const SimRenderView& v,
                               const ViewerTeams& teams, const bf_format::SmapData& map, Camera3D camera,
                               float yaw, bool rotate_map, float ads, bool interactive,
                               const SimLocalUiExtras& extras, float range) {
    if (h.local_slot_id>=SIM_MAX_PLAYERS) return TacticalAction::None;
    const double now=GetTime();
    int index=ViewIndex(v,h.local_slot_id);
    const int hp=index>=0 ? v.player_health[index] : 0;
    // TrackCombat 会更新上一帧的槽号，先用旧槽号检查本次是否换人。
    TrackStreak(d,h,hp,now);
    TrackCombat(d,v,teams,h.local_slot_id,now);
    // 独服可自定开局票数，接口只提供剩余数。进度条以本局见过的最高票数为满格，数字仍是当前真实票数。
    d.ticket_peak=std::max({d.ticket_peak,unsigned(h.tickets[0]),unsigned(h.tickets[1])});
    // 部署期间让出整张画面，避免地图、武器栏和 Tab 记分板同时响应。比赛一结束就交给结算页。
    if (h.match_over) {
        DrawRectangle(0,0,GetScreenWidth(),GetScreenHeight(),Fade(frost::inset,.55f));
        return DrawResult(ui,h,teams,interactive);
    }
    if (d.deploy.Active()) {
        DrawDeployment(ui,d,h,v,map,teams,extras.respawn_ticks,interactive,now);
        return TacticalAction::None;
    }
    if (interactive) {
        if (IsKeyPressed(KEY_N)) d.zoom_level=(d.zoom_level+1)%3;
        if (IsKeyPressed(KEY_M)) d.big_map=!d.big_map;
    }
    // 大地图和计分板独占视野，避免半张卡片露在边缘。临时提示仍按真实时间过期。
    const bool scores=interactive && IsKeyDown(KEY_TAB);
    const auto& own=ui.content.Faction(teams.Team(h.local_slot_id));
    UpdateCommo(d,h,teams.Team(h.local_slot_id),interactive && !scores,now);
    if (scores || d.big_map) {
        DrawRectangle(0,0,GetScreenWidth(),GetScreenHeight(),Fade(frost::inset,.55f));
        if (!scores) {
            DrawRadar(ui,d,h,v,map,teams,yaw,false,true,hp,now);
            if (const char* call=SquadMessage(ui,d,map,now))
                ui.center(call,{GetScreenWidth()*.5f,GetScreenHeight()-23.f},17,own.signal_rgb);
        }
    } else {
        DrawObjectives(ui,d,h,v,teams,map,camera,now);
        if (ads>0 && hp>0) DrawAdsReticle(ui,ui.content.Weapon(h.weapon),camera.fovy,ads,range);
        DrawTickets(ui,h,teams.Team(h.local_slot_id),d.ticket_peak);
        DrawCombatFeedback(ui,d,v,teams,h.local_slot_id,hp,yaw,now);
        DrawRadar(ui,d,h,v,map,teams,yaw,rotate_map,false,hp,now);
        DrawSquad(ui,h,v,teams,extras);
        DrawEquipment(ui,h,extras,own.signal_rgb);
        DrawShortcuts(ui,d,map,own.signal_rgb,now);
    }
    DrawCommo(ui,d,h,map,teams.Team(h.local_slot_id));
    if (scores) DrawScoreboard(ui,d,h,teams);
    return TacticalAction::None;
}

} // namespace viewer_ui
