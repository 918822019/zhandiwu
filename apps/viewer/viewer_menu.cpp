// ESC 菜单分成六页。读写偏好、换算屏幕位置、分派按钮动作都在这里完成。
#include "viewer_menu.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <limits>
#include <locale>

namespace viewer_ui {

// 一行只管一个选项。缺少文件、未知键或写坏的值都不会影响其余设置。
bool Settings::Load(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file) return false;
    const auto trim=[](std::string_view text) {
        text.remove_prefix(std::min(text.size(),text.find_first_not_of(" \t\r")));
        return text.substr(0,text.find_last_not_of(" \t\r")+1);
    };
    std::string line;
    while (std::getline(file,line)) {
        std::string_view row=line;
        if (row.starts_with("\xef\xbb\xbf")) row.remove_prefix(3);
        row=row.substr(0,row.find_first_of("#;"));
        const auto split=row.find('=');
        if (split==row.npos) continue;
        const auto key=trim(row.substr(0,split)), value=trim(row.substr(split+1));
        const auto number=[&](auto& out) {
            const auto end=value.data()+value.size();
            const auto result=std::from_chars(value.data(),end,out);
            return result.ec==std::errc{} && result.ptr==end;
        };
        const auto slider=[&](float& target,float lo,float hi) {
            float n{};
            if (number(n) && std::isfinite(n)) target=std::clamp(n,lo,hi);
        };
        const auto toggle=[&](bool& target) {
            if (value=="1" || value=="true") target=true;
            if (value=="0" || value=="false") target=false;
        };
        if (key=="sensitivity") slider(sensitivity,sensitivity_min,sensitivity_max);
        else if (key=="ads_zoom") slider(ads_zoom,zoom_min,zoom_max);
        else if (key=="fov") slider(fov,fov_min,fov_max);
        else if (key=="rotate_map") toggle(rotate_map);
        else if (key=="debug") toggle(debug);
        else if (key=="chinese") toggle(chinese);
        else if (key=="invert_y") toggle(invert_y);
        else if (key=="master_volume") slider(master_volume,0,1);
        else if (key=="sfx_volume") slider(sfx_volume,0,1);
        else if (key=="fps_cap") {
            int fps{};
            if (number(fps) && std::find(fps_choices.begin(),fps_choices.end(),fps)!=fps_choices.end())
                fps_cap=fps;
        }
    }
    return !file.bad();
}

// 固定使用小数点并保留足够的有效数字，反复读写也不会改变灵敏度。账号、密码和票据不会写入文件。
bool Settings::Save(const std::filesystem::path& path) const {
    std::ofstream file(path);
    if (!file) return false;
    file.imbue(std::locale::classic());
    file.precision(std::numeric_limits<float>::max_digits10);
    file<<"sensitivity="<<sensitivity<<"\nads_zoom="<<ads_zoom<<"\nfov="<<fov
        <<"\nrotate_map="<<rotate_map<<"\ndebug="<<debug<<"\nchinese="<<chinese
        <<"\ninvert_y="<<invert_y<<"\nmaster_volume="<<master_volume
        <<"\nsfx_volume="<<sfx_volume<<"\nfps_cap="<<fps_cap<<'\n';
    file.close();
    return !file.fail();
}

// 菜单使用固定设计尺寸。bounds 把面板内的坐标统一缩放平移到屏幕，这样分辨率变化后鼠标点击区仍与按钮绘制区重合。
struct MenuPanel {
    UiText ui;
    static constexpr float width = 880, height = 570;
    static constexpr Color surface=frost::glass, raised=frost::raised,
                           focus=frost::blue, muted=frost::muted, dim=frost::dim;
    float scale = std::max(.01f, std::min({1.2f, (GetScreenWidth()-16)/width,
                                          (GetScreenHeight()-16)/height}));
    Vector2 origin{(GetScreenWidth()-scale*width)/2, (GetScreenHeight()-scale*height)/2};

    // 按当前菜单语言选择传入的英文字串或中文字串，绘制控件时共用一套布局。
    const char* label(const char* en, const char* zh) const { return ui.label(en,zh); }

    // 将面板坐标按当前缩放和平移换成屏幕像素，绘图与点击检测都用这个矩形。
    Rectangle bounds(float x,float y,float w,float h) const {
        return {origin.x+x*scale, origin.y+y*scale, w*scale, h*scale};
    }
    // 用统一变换后的屏幕矩形填色，使控件背景与面板缩放同步。
    void rect(float x,float y,float w,float h,Color c) const {
        DrawRectangleRec(bounds(x,y,w,h), c);
    }
    void card(float x,float y,float w,float h,Color fill=frost::inset,Color border=frost::edge) const {
        frost::GlassCard(bounds(x,y,w,h),fill,border,7*scale);
    }
    // 比较鼠标的屏幕位置和控件的屏幕矩形，只判断是否指向该控件，点击还要看按键事件。
    bool hover(float x,float y,float w,float h) const {
        return CheckCollisionPointRec(GetMousePosition(), bounds(x,y,w,h));
    }
    // 位置与字号一起换算到屏幕坐标，保持缩放后字与面板间距一致。这里绘制的是显示文字，不会修改菜单值。
    void text(float x,float y,const char* s,float size=16,Color c=RAYWHITE) const {
        const auto r = bounds(x,y,0,0);
        ui.draw(s,r.x,r.y,size*scale,c);
    }
    // 给长文字临时限定一个屏幕矩形，只绘制矩形内的像素，避免服务器错误消息或比赛记录盖住旁边的按钮。
    void fit(float x,float y,float w,const char* value,float size,Color color) const {
        const auto r=bounds(x,y,w,size+4);
        BeginScissorMode(int(r.x),int(r.y),int(std::ceil(r.width)),int(std::ceil(r.height)));
        text(x,y,value,size,color);
        EndScissorMode();
    }
    void fit(float x,float y,float w,const std::string& value,float size,Color color) const {
        fit(x,y,w,value.c_str(),size,color);
    }
    // 每帧按悬停、选中及禁用状态绘制同一个按钮。只有鼠标位于可用区域且本帧刚按下左键，才返回一次点击。
    bool button(float x,float y,float w,const char* caption,bool enabled=true,bool selected=false) const {
        constexpr float h=34;
        bool over=enabled && hover(x,y,w,h);
        frost::Pill(bounds(x,y,w,h),selected,over,enabled);
        const Color ink=!enabled ? dim : selected ? frost::inset : frost::white;
        ui.fit(caption,bounds(x+6,y,w-12,h),16*scale,ink);
        return over && IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
    }
};

// 登录完成后只同步一次。之后玩家的修改留在菜单里，点“保存配装”才提交给平台。
void Menu::SyncLoadout(const LobbyClient& lobby) {
    password.clear();
    weapon=lobby.weapon;
    weapon_page=-1;
    gadget=lobby.gadget>=0 && lobby.gadget<4 ? lobby.gadget : 0;
    perks=lobby.perks & 15;
}

// 绘制侧栏并把当前标签页交给对应函数。涉及切换世界或重载 DLL 的操作仅作为 MenuAction 返回，等当前画面用完数据再执行。
MenuAction Menu::Draw(const UiText& ui, LobbyClient& lobby, double reload_ms,
                bool reload_ok, bool can_resume, bool reload_restarts, bool can_redeploy) {
    // 先取回本次登录的配装，再处理切页可能发出的房间或生涯查询。
    if (awaiting_login && !lobby.busy) {
        if (lobby.authenticated) SyncLoadout(lobby);
        awaiting_login=false;
    }
    MenuPanel p{ui};
    DrawRectangle(0,0,GetScreenWidth(),GetScreenHeight(),Fade(BLACK,.60f));
    p.card(0,0,p.width,p.height,{14,28,40,243});
    p.card(5,5,160,p.height-10,p.surface);
    frost::AccentEdge(p.bounds(5,5,160,p.height-10),p.focus,true);
    p.ui.fit(ui.content.CurrentMap().Name(ui.chinese),p.bounds(13,20,144,40),21*p.scale,p.focus);
    constexpr const char* en[]={"Play / Pause","Lobby","Armory","Room list","Career","Settings"};
    constexpr const char* zh[]={"对局","大厅","军械库","房间列表","生涯战绩","设置"};
    // 先取消旧输入框的焦点，本次点击如果落在另一输入框上，稍后的 edit 再接管键盘。
    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) { field=Field::None; select_all=false; drag_slider=-1; }
    for (int i=0;i<PageCount;++i) {
        if (!p.button(13,73+44*i,144,p.label(en[i],zh[i]),true,i==tab) || tab==i) continue;
        tab=static_cast<Page>(i);
        if (tab==Career && !lobby.busy) {
            if (show_board && !base.empty()) refresh_board(lobby);
            else if (!show_board && lobby.MatchesLogin(base,user)) { history_start=0; lobby.History(); }
        }
        if (tab==Rooms && !base.empty() && !lobby.busy) { room_start=0; lobby.FetchRooms(base); }
    }
    p.text(20,509,"ESC",15,p.focus);
    p.text(20,532,p.label("Menu / Resume","菜单 / 继续"),15,p.muted);
    p.text(190,22,p.label(en[tab],zh[tab]),26);
    MenuAction action=MenuAction::None;
    // 平台保存的编号有可能来自更新的目录。退回第一项并保持“尚未保存”，让玩家自行确认新配装。
    if (weapon<0 || std::size_t(weapon)>=ui.content.weapons.size()) weapon=0;
    if (map_index>=ui.content.maps.size()) map_index=ui.content.default_index;
    switch (tab) {
    case Play: action=play(p,reload_ms,reload_ok,can_resume,reload_restarts,can_redeploy); break;
    case Lobby: matchmaking(p,lobby); break;
    case Armory: armory(p,lobby); break;
    case Rooms: action=rooms(p,lobby); break;
    case Career: career(p,lobby); break;
    case Options: options(p); break;
    case PageCount: break;
    }
    if (field==Field::None) while (GetCharPressed()!=0) {}
    const auto& problem=error.empty() ? lobby.error : error;
    if (!problem.empty()) {
        p.card(174,511,696,49,{78,32,42,250},frost::red);
        p.fit(185,520,632,problem,16,RAYWHITE);
        if (p.button(824,519,38,"X")) { error.clear(); lobby.error.clear(); }
    } else if (!lobby.status.empty() && (tab==Lobby || tab==Armory || tab==Career || tab==Rooms)) {
        p.fit(190,526,670,lobby.status,16,p.focus);
    }
    return action;
}

// 只有拥有焦点的文本框消费字符。UTF-8 中一个汉字占多个字节，所以删除时要退到完整字符开头，粘贴时也逐个字符检查长度限制。
void Menu::edit(const MenuPanel& p,float x,float y,float w,const char* caption,
          Field id,std::string& value,size_t limit,bool enabled) {
    p.text(x,y,caption,15,p.muted);
    y+=19;
    p.card(x,y,w,33);
    if (enabled && p.hover(x,y,w,33) && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) field=id;
    const bool active=enabled && field==id;
    if (active) {
        const bool ctrl=IsKeyDown(KEY_LEFT_CONTROL)||IsKeyDown(KEY_RIGHT_CONTROL);
        if (ctrl && IsKeyPressed(KEY_A)) select_all=true;
        if (IsKeyPressed(KEY_BACKSPACE)||IsKeyPressedRepeat(KEY_BACKSPACE)) {
            if (select_all) value.clear();
            else if (!value.empty()) {
                size_t pos=value.size()-1;
                while (pos && (static_cast<unsigned char>(value[pos])&0xc0)==0x80) --pos;
                value.erase(pos);
            }
            select_all=false;
        }
        for (int cp=GetCharPressed();cp;cp=GetCharPressed()) {
            if (ctrl || cp<32 || cp==127) continue;
            int count=0;
            const char* bytes=CodepointToUTF8(cp,&count);
            if (select_all) { value.clear(); select_all=false; }
            if (value.size()+count<=limit) value.append(bytes,count);
        }
        if (ctrl && IsKeyPressed(KEY_V)) {
            if (const char* clip=GetClipboardText()) {
                if (select_all) { value.clear(); select_all=false; }
                for (const char* cursor=clip; *cursor;) {
                    int count=0;
                    const int cp=GetCodepointNext(cursor,&count);
                    if (cp<32 || !count || value.size()+count>limit) break;
                    value.append(cursor,count); cursor+=count;
                }
            }
        }
        if (IsKeyPressed(KEY_ENTER)) field=Field::None;
    }
    // 密码框绘制时按字符数显示星号，原始输入仍用于登录。裁剪范围只控制显示区域，不截断实际提交的字符串。
    const std::string display=id==Field::Password ? std::string(GetCodepointCount(value.c_str()),'*') : value;
    const auto r=p.bounds(x+7,y+4,w-14,26);
    BeginScissorMode(int(r.x),int(r.y),int(std::ceil(r.width)),int(std::ceil(r.height)));
    const auto text_width=p.ui.width(display.c_str(),17);
    const float left=x+7-(active ? std::max(0.f,text_width-w+19) : 0.f);
    if (active && select_all) p.rect(left,y+5,text_width,22,frost::selection);
    p.text(left,y+7,display.c_str(),17,enabled ? WHITE : p.dim);
    if (active && std::fmod(GetTime(),1.0)<.55) p.rect(left+text_width+1,y+6,1.5f,20,p.focus);
    EndScissorMode();
    if (active) p.rect(x+5,y+31,w-10,2,p.focus);
}

// 两页共用选图按钮。每页最多并排放两张地图，翻页不会选图，也不会中断正在玩的对局。
bool Menu::map_buttons(const MenuPanel& p,float y,bool enabled,const LobbyCatalog* catalog) {
    const auto& maps=p.ui.content.maps;
    const int count=static_cast<int>(maps.size());
    if (map_page<0 || map_page*2>=count) map_page=static_cast<int>(map_index/2);
    const bool paginated=count>2;
    if (paginated) {
        if (p.button(348,y,32,"<",enabled && map_page>0)) --map_page;
        if (p.button(814,y,32,">",enabled && (map_page+1)*2<count)) ++map_page;
    }
    const float left=paginated ? 388.f : 348.f;
    const float width=paginated ? 205.f : 245.f;
    bool clicked=false;
    for (int i=0;i<2 && map_page*2+i<count;++i) {
        const auto index=std::size_t(map_page*2+i);
        const auto& map=maps[index];
        const bool allowed=enabled && (!catalog || catalog->HasMap(map.map_id));
        if (p.button(left+i*(width+8),y,width,map.Name(p.ui.chinese),allowed,index==map_index)) {
            if (map_index!=index) mode_id=map.default_mode;
            map_index=index;
            clicked=true;
        }
    }
    return clicked;
}

// 对局页只产生继续、重开、直连等动作。是否有可恢复的游戏由调用方给出，菜单不会在绘制过程中销毁当前运行时。
MenuAction Menu::play(const MenuPanel& p,double ms,bool ok,bool can_resume,bool reload_restarts,bool can_redeploy) {
    p.card(178,62,680,62);
    p.card(178,137,680,174);
    if (p.button(190,76,138,p.label("Resume game","继续游戏"),can_resume,can_resume)) return MenuAction::Resume;
    // 只有战术对局中还活着的角色能申请重新部署。菜单只报告这次点击，扣票和倒计时由核心处理。
    if (p.button(340,76,260,p.label("REDEPLOY  -1 ticket","重新部署 (REDEPLOY)  -1 票"),can_redeploy))
        return MenuAction::Redeploy;
    if (p.button(612,76,234,p.label("Restart offline","重开离线对局"))) return MenuAction::Restart;
    edit(p,190,151,462,p.label("Direct connection   IP:Port","直连地址   IP:Port"),Field::Endpoint,endpoint,255);
    if (p.button(666,170,180,p.label("Connect","连接"),!endpoint.empty())) {
        direct_mode_id.clear();
        direct_crc=0;
        return MenuAction::Connect;
    }
    if (p.button(190,210,320,direct_cooked ? TextFormat("%s   /   %s",p.label("Room map","地图"),
                                                       p.ui.content.maps[map_index].Name(p.ui.chinese))
                                           : p.label("Room map   /   Gatehouse", "地图   /   门楼靶场")))
        direct_cooked = !direct_cooked;
    const auto* reload_label = reload_restarts ? p.label("Reload & restart   [F5]", "重载并重开对局   [F5]")
                                               : p.label("Reload core   [F5]", "热重载核心   [F5]");
    if (p.button(190,260,265,reload_label,can_resume)) return MenuAction::Reload;
    p.text(472,269,TextFormat("%s   %.2f ms",ok ? p.label("Reload time","重载耗时") : p.label("Reload failed","重载失败"),ms),17,ok?p.muted:RED);
    p.card(178,324,680,60);
    p.text(190,345,p.label("Play offline","本地试玩"),18,p.focus);
    if (map_buttons(p,337)) return MenuAction::Restart;
    p.text(190,400,p.label("Gatehouse   /   Right click or G for explosives","门楼靶场   /   右键或 G 发射爆炸弹"),16,p.muted);
    p.text(190,425,p.label("Conquest   /   Right click to aim     G  Gadget     F9  Telemetry","征服模式   /   右键开镜     G  战术道具     F9  遥测"),16,p.muted);
    if (p.button(190,465,265,p.label("Quit game","退出游戏"))) return MenuAction::Quit;
    return MenuAction::None;
}

// 通过引用调整数值，达到上下限就禁用对应按钮。大厅用它设置人数，所有改动在本机菜单生效，直到点击寻找对局。
void Menu::stepper(const MenuPanel& p,float x,float y,const char* caption,int& value,int lo,int hi,bool idle) {
    p.text(x,y,caption,15,p.muted);
    if (p.button(x,y+20,32,"-",idle && value>lo)) --value;
    p.text(x+45,y+28,TextFormat("%d",value),17);
    if (p.button(x+85,y+20,32,"+",idle && value<hi)) ++value;
}

// 一行最多放五张卡，更多武器可以翻页查看。翻页只改变显示范围，不会改动已经选好的编号。
void Menu::weapon_cards(const MenuPanel& p,bool idle,const LobbyCatalog* catalog) {
    const auto& weapons=p.ui.content.weapons;
    constexpr int per_page=5;
    const int count=static_cast<int>(weapons.size());
    if (weapon_page<0 || weapon_page*per_page>=count) weapon_page=weapon/per_page;
    p.text(190,90,p.label("Primary weapon","主武器"),18,p.focus);
    p.fit(344,91,330,weapons[weapon].Name(p.ui.chinese),16,frost::white);
    if (count>per_page) {
        if (p.button(682,79,32,"<",idle && weapon_page>0)) --weapon_page;
        if (p.button(814,79,32,">",idle && (weapon_page+1)*per_page<count)) ++weapon_page;
        p.ui.fit(TextFormat("%d / %d",weapon_page+1,(count+per_page-1)/per_page),
                 p.bounds(714,79,100,34),16*p.scale,p.muted);
    }

    // 编号就是目录下标。文字随界面语言切换，数值跟随本机实际加载的武器包。
    const float stride=664.f/std::min(per_page,count);
    const float width=stride-8;
    for (int col=0;col<per_page;++col) {
        const int i=weapon_page*per_page+col;
        if (i>=count) break;
        const auto& item=weapons[i];
        const auto& info=item.info;
        const float x=190+stride*col;
        const bool selected=weapon==i;
        const bool supported=!catalog || catalog->HasWeapon(i,item.slug);
        const bool over=idle && supported && p.hover(x,116,width,104);
        const auto ink=!supported ? p.dim : selected ? p.focus : WHITE;
        p.card(x,116,width,104,selected || over ? p.raised : p.surface,selected ? p.focus : frost::edge);
        if (selected) frost::AccentEdge(p.bounds(x,116,width,104),p.focus,true);
        const char* title=item.Name(p.ui.chinese);
        if (p.ui.width(title,15)>width-12) title=item.Short(p.ui.chinese);
        p.ui.fit(title,p.bounds(x+6,124,width-12,23),18*p.scale,ink);
        p.ui.fit(TextFormat(p.label("%d rpm   %.0f m/s","%d 发/分  %.0f 米/秒"),info.rpm_display,info.muzzle_speed_mps),
                 p.bounds(x+6,153,width-12,20),14*p.scale,supported ? p.muted : p.dim);
        p.ui.fit(TextFormat(p.label("DMG %d   MAG %d","伤害 %d   弹容 %d"),info.damage,info.ammo),
                 p.bounds(x+6,180,width-12,20),15*p.scale,supported ? p.muted : p.dim);
        if (over && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) weapon=i;
    }
}

// 配装能否在本平台使用，和它有没有保存是两回事。旧平台缺少可选目录时允许采用内置数据。
bool Menu::supported_loadout(const ViewerContent& content,const LobbyCatalog* catalog) const {
    if (!catalog) return true;
    if (!catalog->HasWeapon(weapon,content.weapons[weapon].slug)) return false;
    const auto& tool=content.gadgets[gadget];
    if (!catalog->HasGadget(tool.id,tool.slug)) return false;
    for (const auto& item : content.perks)
        if ((perks & item.id) && !catalog->HasPerk(item.id,item.slug)) return false;
    return true;
}

bool Menu::saved_loadout(const LobbyClient& lobby) const {
    return weapon==lobby.weapon && gadget==lobby.gadget && perks==lobby.perks;
}

// 道具只能选一个，技能可以选多个。技能编号本身就是位掩码，异或一次便可单独切换该技能。
void Menu::armory(const MenuPanel& p,LobbyClient& lobby) {
    const bool idle=!lobby.busy && !lobby.queued;
    const bool signed_in=lobby.MatchesLogin(base,user);
    const auto* catalog=lobby.CatalogFor(base);
    const auto& content=p.ui.content;
    // 保存只影响以后匹配的对局，离线本机 0 号角色仍由核心配发破片手雷。
    p.ui.fit(p.label("Saved loadout applies to your next lobby match",
                     "保存的配装将在下一场大厅匹配中生效"),
             p.bounds(314,21,336,34),15*p.scale,p.muted);
    if (p.button(660,21,186,p.label("Back to lobby","返回大厅"))) tab=Lobby;
    weapon_cards(p,idle,catalog);
    p.text(190,244,p.label("[G] Gadget   /   Pick one","[G] 战术道具   /   单选"),18,p.focus);
    p.text(190,331,p.label("Passive perks   /   Pick any","被动技能   /   多选"),18,p.focus);
    for (int i=0;i<4;++i) {
        const float x=190+166.f*i;
        const auto& tool=content.gadgets[i];
        const auto& perk=content.perks[i];
        const bool has_tool=!catalog || catalog->HasGadget(tool.id,tool.slug);
        const bool has_perk=!catalog || catalog->HasPerk(perk.id,perk.slug);
        // 本地编号与平台标识核对后，优先展示平台提供的双语名称。
        const auto& tool_name=catalog && catalog->gadgets && has_tool ? (*catalog->gadgets)[i] : tool;
        const auto& perk_name=catalog && catalog->perks && has_perk ? (*catalog->perks)[i] : perk;
        // 即使平台已下架原有技能，也要允许玩家把它取消勾选。
        const bool enabled=(perks & perk.id)!=0;
        const bool can_toggle=idle && (enabled || has_perk);
        if (p.button(x,274,158,tool_name.Name(p.ui.chinese),idle && has_tool,gadget==int(tool.id)))
            gadget=int(tool.id);
        if (p.button(x,361,158,perk_name.Name(p.ui.chinese),can_toggle,enabled))
            perks^=int(perk.id);
    }
    // 用当前草稿预览道具效果和冷却。真正进入对局后 HUD 只显示本局配装。
    const char* effects[]={
        p.label("Restore 35 HP to yourself   /   15 s cooldown","自身恢复 35 生命   /   冷却 15 秒"),
        p.label("Refill ammo for you and allies within 5 m   /   15 s cooldown","补满自己和 5 米内友军的弹药   /   冷却 15 秒"),
        p.label("Blast radius 5 m   /   12 s cooldown","爆炸半径 5 米   /   冷却 12 秒"),
        p.label("Smoke lasts 8 s   /   15 s cooldown","烟雾持续 8 秒   /   冷却 15 秒")
    };
    p.ui.fit(effects[gadget],p.bounds(430,237,416,30),15*p.scale,p.muted);
    p.ui.fit(p.label("Offline player #0 starts with a frag grenade.",
                     "离线对局中，0 号玩家固定使用破片手雷。"),
             p.bounds(190,397,656,26),15*p.scale,p.muted);
    const bool available=supported_loadout(content,catalog);
    p.card(178,426,680,67);
    if (p.button(190,443,180,p.label("Save loadout","保存配装"),idle&&signed_in&&available)) {
        error.clear();
        lobby.Save(weapon,gadget,perks);
    }
    const auto* hint=!signed_in ? p.label("Log in from the lobby to save.","请在大厅登录后保存配装。") :
        !available ? p.label("Loadout unavailable on this platform.","平台不支持当前配装。") :
        saved_loadout(lobby) ? p.label("Loadout saved","配装已保存") :
                               p.label("Unsaved loadout","配装尚未保存");
    p.fit(390,452,450,hint,16,available ? p.muted : frost::amber);
}

// 优先采用当前平台的模式名称。退役模式仍能查本地目录，完全陌生的编号则原样显示。
const char* Menu::mode_name(const MenuPanel& p,const LobbyCatalog* catalog,const std::string& id) const {
    if (catalog) {
        for (const auto& mode : catalog->modes)
            if (mode.id==id) return mode.Name(p.ui.chinese);
    }
    return p.ui.content.ModeName(id,p.ui.chinese);
}

// 切图时优先选地图指定的模式。平台可能先于本地增加新模式，所以选择范围以成功下载的目录为准。
void Menu::mode_buttons(const MenuPanel& p,bool idle,const LobbyCatalog* catalog) {
    const auto& modes=catalog && !catalog->modes.empty() ? catalog->modes : p.ui.content.modes;
    if (modes.empty()) { mode_id.clear(); return; }
    if (mode_id.empty()) mode_id=p.ui.content.maps[map_index].default_mode;
    const auto current=std::find_if(modes.begin(),modes.end(),[&](const auto& m){return m.id==mode_id;});
    const int count=static_cast<int>(modes.size());
    int index=current==modes.end() ? 0 : int(current-modes.begin());
    if (p.button(348,261,40,"<",idle && count>1)) index=(index+count-1)%count;
    if (p.button(806,261,40,">",idle && count>1)) index=(index+1)%count;
    // 刷新目录的短暂空档只显示本地预览，不能覆盖刚刚选择的线上模式。
    if (idle) mode_id=modes[index].id;
    p.ui.fit(TextFormat("%s    %d / %d",modes[index].Name(p.ui.chinese),index+1,count),
             p.bounds(400,261,394,34),17*p.scale,idle ? frost::white : p.muted);
}

// 请求未结束时锁定账号和匹配条件。排队时仍可点取消，已拿到房票时则用“离开匹配”释放名额。
void Menu::matchmaking(const MenuPanel& p,LobbyClient& lobby) {
    const bool idle=!lobby.busy && !lobby.queued;
    const bool signed_in=lobby.MatchesLogin(base,user);
    if (p.button(407,21,158,p.label("Refresh catalog","刷新目录"),idle&&!base.empty())) {
        error.clear();
        lobby.FetchCatalog(base);
    }
    if (p.button(573,21,143,p.label("Leave match","离开匹配"),idle&&signed_in)) {
        error.clear();
        lobby.Leave();
    }
    if (p.button(724,21,122,p.label("Log out","退出登录"),idle&&lobby.authenticated)) {
        error.clear();
        password.clear();
        squad_id.clear();
        lobby.Logout();
    }
    const bool can_edit=idle && !lobby.authenticated;
    edit(p,190,62,656,p.label("Platform address","平台地址"),Field::Base,base,512,can_edit);
    edit(p,190,124,214,p.label("Username","账号"),Field::User,user,128,can_edit);
    edit(p,415,124,213,p.label("Password","密码"),Field::Password,password,1024,can_edit);
    const auto* login=signed_in ? p.label("Signed in","已登录") : p.label("Log in / Register","登录或注册");
    if (p.button(640,143,206,login,can_edit&&!base.empty()&&!user.empty()&&!password.empty())) {
        error.clear();
        lobby.Login(base,user,password);
        awaiting_login=true;
    }

    const auto& content=p.ui.content;
    const auto* catalog=lobby.CatalogFor(base);
    p.card(178,198,680,188);
    p.text(190,222,p.label("Map","地图"),18,p.focus);
    map_buttons(p,214,idle,catalog);
    p.text(190,269,p.label("Mode","模式"),18,p.focus);
    mode_buttons(p,idle,catalog);
    stepper(p,190,315,p.label("Min. humans","最少真人"),humans,1,64,idle);
    bots=std::clamp(bots,0,64-humans);
    stepper(p,336,315,p.label("Fill bots","填充机器人"),bots,0,64-humans,idle);
    edit(p,488,316,358,p.label("Squad code (optional)","小队码 (可选)"),Field::Squad,squad_id,64,idle);

    const auto& map=content.maps[map_index];
    const bool supported=supported_loadout(content,catalog);
    const bool valid=(!catalog || (catalog->HasMap(map.map_id) && catalog->HasMode(mode_id))) && !mode_id.empty();
    const bool saved=saved_loadout(lobby);
    if (p.button(190,405,172,p.label("Edit loadout","修改配装"))) tab=Armory;
    const auto* note=!valid ? p.label("Map or mode unavailable.","此地图或模式不可用。") :
        !supported ? p.label("Loadout unavailable.","当前配装不可用。") :
        signed_in && !saved ? p.label("Save your loadout in the armory.","请前往军械库保存配装。") :
        !signed_in ? p.label("Sign in to play.","请先登录。") : content.weapons[weapon].Name(p.ui.chinese);
    p.fit(380,414,460,note,16,valid && supported && saved ? p.muted : frost::amber);
    const bool can_find=idle && signed_in && supported && valid && saved;
    if (p.button(190,458,324,p.label("Find match","寻找对局"),can_find,can_find)) {
        error.clear();
        lobby.Find(humans,bots,map.map_id,mode_id,squad_id);
    }
    if (p.button(522,458,324,p.label("Cancel queue","取消排队"),lobby.queued)) lobby.Cancel();
}

// 三个列表都能滚轮滚动或按页跳转。重新查询后，先把起点收回到新列表的合法范围。
void Menu::pages(const MenuPanel& p,int& start,int count,int rows,float y,float height) {
    const int last=std::max(0,count-rows);
    if (p.hover(190,y,656,height)) start-=int(GetMouseWheelMove());
    start=std::clamp(start,0,last);
    if (count<=rows) return;
    if (p.button(190,462,100,p.label("Previous","上一页"),start>0)) start=std::max(0,start-rows);
    if (p.button(298,462,100,p.label("Next","下一页"),start<last)) start=std::min(last,start+rows);
    p.text(420,471,TextFormat("%d - %d / %d",start+1,std::min(count,start+rows),count),16,p.muted);
}

// 地址末尾的斜杠不影响平台身份。换服后不能把上一个平台的房间或排行榜当作新数据。
std::string_view Menu::address() const {
    std::string_view value=base;
    while (value.ends_with('/')) value.remove_suffix(1);
    return value;
}

// 房间信息只用于填地址、选地图和模式。返回 Connect 后由主循环发起握手，仍由服务器检查入场资格。
MenuAction Menu::rooms(const MenuPanel& p,LobbyClient& lobby) {
    if (p.button(682,21,164,p.label("Refresh rooms","刷新房间"),!base.empty() && !lobby.busy)) {
        error.clear();
        room_start=0;
        lobby.FetchRooms(base);
    }
    p.fit(190,72,655,base,16,p.muted);
    if (lobby.rooms_address!=address() || !lobby.rooms) {
        p.text(190,126,lobby.busy ? p.label("Loading rooms...","正在查询房间...") :
            p.label("Set the platform in Lobby, then refresh.","请在大厅填写平台地址，再刷新房间列表。"),17,p.muted);
        return MenuAction::None;
    }
    const auto& content=p.ui.content;
    const auto& data=*lobby.rooms;
    const auto* catalog=lobby.CatalogFor(base);
    const int count=static_cast<int>(data.active.size());
    p.card(190,106,656,52);
    p.text(205,122,TextFormat(p.label("%d active rooms     %u queued players","进行中 %d 间     排队 %u 人"),
                              count,data.queued),18,p.focus);
    constexpr int rows=6;
    pages(p,room_start,count,rows,204,240);
    const char* headers[]={p.label("Map","地图"),p.label("Mode","模式"),p.label("Port","端口"),
                          p.label("Humans","真人"),p.label("Bots","机器人")};
    constexpr float x[]={198,371,524,599,675,735};
    for (int i=0;i<5;++i) p.ui.fit(headers[i],p.bounds(x[i],170,x[i+1]-x[i]-6,26),15*p.scale,p.muted);
    if (!count) p.text(205,222,p.label("No rooms in progress.","暂无进行中的房间。"),16,p.muted);
    for (int i=0;i<rows && room_start+i<count;++i) {
        const auto& room=data.active[room_start+i];
        const float y=204+40.f*i;
        p.card(190,y,656,34,p.surface);
        const auto cell=[&](int col,const char* text,Color ink) {
            p.ui.fit(text,p.bounds(x[col],y,x[col+1]-x[col]-6,34),16*p.scale,ink);
        };
        cell(0,content.MapName(room.map,p.ui.chinese),frost::white);
        cell(1,mode_name(p,catalog,room.mode_id),p.muted);
        cell(2,TextFormat("%u",room.port),frost::white);
        cell(3,TextFormat("%u",room.humans),hud_squad);
        cell(4,TextFormat("%u",room.bots),p.muted);
        if (p.button(x[5],y,111,p.label("Connect","直连房间"),!lobby.busy && !room.endpoint.empty())) {
            // 已知校验值比名字更可靠。旧平台只给名字时按本地清单找对应地图。
            const auto& maps=content.maps;
            const auto* map=room.crc ? nullptr : content.FindMap(room.map);
            if (room.crc) {
                for (const auto& entry : maps)
                    if (entry.crc64_v2==room.crc || entry.crc64_v1==room.crc) { map=&entry; break; }
            }
            if (!map) {
                error=p.label("This room requires a different map version.","找不到此房间所需的地图版本。");
                break;
            }
            error.clear();
            endpoint=room.endpoint;
            direct_cooked=true;
            direct_mode_id=room.mode_id;
            direct_crc=room.crc;
            const auto index=std::size_t(map-maps.data());
            if (map_index!=index) mode_id=map->default_mode;
            map_index=index;
            map_page=-1;
            return MenuAction::Connect;
        }
    }
    return MenuAction::None;
}

// 排序由平台完成。页码只决定看到前二十名中的哪几行，不能改变真实名次。
void Menu::refresh_board(LobbyClient& lobby) {
    static constexpr const char* sorts[]={"kills","wins","captures","kd"};
    error.clear();
    board_start=0;
    lobby.Leaderboard(base,sorts[sort]);
}

void Menu::leaderboard(const MenuPanel& p,LobbyClient& lobby) {
    const char* names[]={p.label("Kills","击杀"),p.label("Wins","胜场"),p.label("Captures","占点"),"K/D"};
    p.text(190,89,p.label("Rank by","排名依据"),17,p.focus);
    for (int i=0;i<4;++i) {
        if (p.button(308+136.f*i,80,130,names[i],!base.empty()&&!lobby.busy,i==sort)) {
            sort=i;
            refresh_board(lobby);
        }
    }
    const auto& rows=lobby.leaderboard;
    const int count=lobby.leaderboard_address==address() ? int(rows.size()) : 0;
    if (!count) {
        p.text(190,153,lobby.busy ? p.label("Loading...","正在查询...") :
                p.label("No rankings available.","暂无排名。"),17,p.muted);
        return;
    }
    const char* headers[]={p.label("Rank","排名"),p.label("Player","玩家"),p.label("Matches","场次"),
                           names[0],names[1],names[2],names[3]};
    constexpr float x[]={197,252,474,554,625,696,772,843};
    for (int i=0;i<7;++i)
        p.ui.fit(headers[i],p.bounds(x[i],127,x[i+1]-x[i]-6,25),15*p.scale,i==3+sort ? p.focus : p.muted);
    constexpr int visible=9;
    pages(p,board_start,count,visible,156,297);
    for (int i=0;i<visible && board_start+i<count;++i) {
        const auto& row=rows[board_start+i];
        const float y=156+i*33.f;
        if (i%2==0) p.card(190,y,656,32,p.surface);
        const auto cell=[&](int col,const char* value,Color ink) {
            p.ui.fit(value,p.bounds(x[col],y,x[col+1]-x[col]-6,32),16*p.scale,ink);
        };
        cell(0,TextFormat("%u",row.rank),row.rank<=3 ? frost::amber : p.muted);
        p.fit(x[1],y+7,x[2]-x[1]-6,row.name,16,frost::white);
        cell(2,TextFormat("%u",row.matches),p.muted);
        cell(3,TextFormat("%u",row.kills),sort==0 ? p.focus : frost::white);
        cell(4,TextFormat("%u",row.wins),sort==1 ? p.focus : frost::white);
        cell(5,TextFormat("%u",row.captures),sort==2 ? p.focus : frost::white);
        cell(6,TextFormat("%.2f",row.kd),sort==3 ? p.focus : frost::white);
    }
}

// 个人战绩需要登录，全服榜可直接浏览。每行记录保留原始数据，切换语言时即时重新取名。
void Menu::career(const MenuPanel& p,LobbyClient& lobby) {
    const bool signed_in=lobby.MatchesLogin(base,user);
    if (p.button(396,21,130,p.label("My record","个人战绩"),!lobby.busy,!show_board)) {
        show_board=false;
        history_start=0;
        if (signed_in) { error.clear(); lobby.History(); }
    }
    if (p.button(534,21,172,p.label("Leaderboard","全服排行榜"),!base.empty()&&!lobby.busy,show_board)) {
        show_board=true;
        refresh_board(lobby);
    }
    if (p.button(714,21,132,p.label("Refresh","刷新"),!lobby.busy && (show_board ? !base.empty() : signed_in))) {
        if (show_board) refresh_board(lobby);
        else { error.clear(); history_start=0; lobby.History(); }
    }
    if (show_board) { leaderboard(p,lobby); return; }
    if (!signed_in) {
        p.text(190,94,p.label("Log in from the lobby to see your career.","请在大厅登录后查看生涯战绩。"),18,p.muted);
        return;
    }
    const auto& c=lobby.career;
    const auto* catalog=lobby.CatalogFor(base);
    const char* names[]={p.label("Matches","总场次"),p.label("Win rate","胜率"),"K/D",
        p.label("Headshots","爆头"),p.label("Captures","占点"),p.label("Destroyed","拆楼")};
    std::array<std::string,6> values={std::to_string(c.matches),
        TextFormat("%.1f%%",c.matches?100.0*c.wins/c.matches:0.0),
        TextFormat("%.2f",double(c.kills)/std::max<uint64_t>(1,c.deaths)),
        std::to_string(c.headshots),std::to_string(c.captures),std::to_string(c.buildings)};
    for (int i=0;i<6;++i) {
        float x=190+110.f*i;
        p.card(x,80,103,70,p.surface);
        p.ui.fit(names[i],p.bounds(x+4,85,95,24),15*p.scale,p.muted);
        p.ui.fit(values[i].c_str(),p.bounds(x+4,110,95,32),21*p.scale,p.focus);
    }
    p.text(190,169,p.label("Recent matches","最近对局"),20);
    const int count=static_cast<int>(c.recent.size());
    constexpr int rows=5;
    pages(p,history_start,count,rows,200,250);
    if (!count) p.text(190,220,p.label("No matches recorded.","尚无对局记录。"),16,p.muted);
    for (int j=0;j<rows && history_start+j<count;++j) {
        const float y=200+50.f*j;
        const auto& row=c.recent[history_start+j];
        p.card(190,y,656,46,p.surface);
        const auto* result=row.won ? p.label("WIN","胜利") : p.label("LOSS","战败");
        p.ui.fit(result,p.bounds(195,y,73,46),17*p.scale,row.won ? hud_squad : frost::red);
        p.ui.fit(p.ui.content.MapName(row.map,p.ui.chinese),p.bounds(278,y,236,23),16*p.scale,WHITE);
        p.ui.fit(mode_name(p,catalog,row.mode_id),p.bounds(522,y,209,23),16*p.scale,p.focus);
        p.ui.fit(TextFormat(p.label("Time %u:%02u","时长 %u:%02u"),row.duration_sec/60,row.duration_sec%60),
                 p.bounds(735,y,102,23),15*p.scale,p.muted);
        p.fit(278,y+24,555,TextFormat(p.label("K/D   %u / %u      HS   %u      CAP   %u      BLD   %u",
            "击杀 / 死亡   %u / %u      爆头   %u      占点   %u      拆楼   %u"),
            row.kills,row.deaths,row.headshots,row.captures,row.buildings),15,p.muted);
    }
}

// 记住当前正在拖动的滑块编号，把鼠标相对于滑轨的位置限制为 0 到 1，再线性映射到设置的合法取值区间。
void Menu::slider(const MenuPanel& p,int id,float y,const char* label,float& value,float lo,float hi,
            float display_scale,const char* format) {
    constexpr float x=409,w=344;
    p.text(190,y,label,18);
    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && p.hover(x-8,y-6,w+16,32)) drag_slider=id;
    if (!IsMouseButtonDown(MOUSE_BUTTON_LEFT)) drag_slider=-1;
    if (drag_slider==id) {
        auto track=p.bounds(x,y,w,3);
        const float fraction=std::clamp((GetMousePosition().x-track.x)/track.width,0.f,1.f);
        value=lo+fraction*(hi-lo);
    }
    const float filled=w*(value-lo)/(hi-lo);
    frost::Progress(p.bounds(x,y+8,w,5),filled/w,p.focus);
    const auto handle=p.bounds(x+filled,y+10,0,0);
    DrawCircleV({handle.x,handle.y},7*p.scale,drag_slider==id ? frost::white : p.focus);
    p.text(778,y,TextFormat(format,value*display_scale),18);
}

// 滑条和按钮都只改同一份设置。主循环在本帧绘制结束后统一调整音量、字体与帧率。
void Menu::options(const MenuPanel& p) {
    if (p.button(646,18,200,p.label("Restore defaults","恢复默认"))) settings={};
    p.card(178,62,680,191);
    slider(p,0,76,p.label("Mouse sensitivity","鼠标灵敏度"),settings.sensitivity,
           Settings::sensitivity_min,Settings::sensitivity_max,1.f/.003f,"%.2fx");
    slider(p,1,112,p.label("ADS zoom","开镜倍率"),settings.ads_zoom,
           Settings::zoom_min,Settings::zoom_max,1,"%.2fx");
    slider(p,2,148,p.label("Field of view","视野角度"),settings.fov,Settings::fov_min,Settings::fov_max,1,"%.0f");
    slider(p,3,184,p.label("Master volume","主音量"),settings.master_volume,0,1,100,"%.0f%%");
    slider(p,4,220,p.label("Sound effects","音效音量"),settings.sfx_volume,0,1,100,"%.0f%%");
    p.text(190,275,p.label("FPS limit","帧率上限"),18,p.focus);
    for (int i=0;i<int(Settings::fps_choices.size());++i) {
        const auto cap=Settings::fps_choices[i];
        const auto* label=cap ? TextFormat("%d",cap) : p.label("Unlimited","不限");
        if (p.button(326+i*105.f,267,100,label,true,cap==settings.fps_cap)) settings.fps_cap=cap;
    }
    const auto toggle=[&](float x,float y,const char* name,bool& value) {
        if (p.button(x,y,324,TextFormat("[%c]   %s",value ? 'x' : ' ',name),true,value)) value=!value;
    };
    toggle(190,313,p.label("Rotate minimap","小地图随玩家旋转"),settings.rotate_map);
    toggle(522,313,p.label("Invert mouse Y","反转鼠标 Y 轴"),settings.invert_y);
    toggle(190,356,p.label("F9  Telemetry","F9  遥测浮窗"),settings.debug);
    if (p.button(522,356,324,p.label("F8  Switch to Chinese","F8  切换到英文  /  English")))
        settings.chinese=!settings.chinese;

    // 快捷键说明按实际可用的数字键数量生成，最小窗口下也能完整放下。
    p.card(178,404,680,99);
    const int last_key=std::min(9,static_cast<int>(p.ui.content.weapons.size()));
    const auto keys=[&](float y,const char* line) {
        p.ui.fit(line,p.bounds(190,y,656,25),16*p.scale,p.muted);
    };
    keys(414,p.label("WASD  Move     Shift  Sprint     Ctrl  Crouch     C  Slide     Space  Jump / Vault",
                     "WASD 移动    Shift 冲刺    Ctrl 蹲伏    C 滑铲    Space 跳跃或翻越"));
    keys(441,TextFormat(p.label("LMB  Fire     RMB  Aim     Wheel / 1-%d  Weapon     R  Reload     G  Gadget",
                                "左键 开火    右键 开镜    滚轮 / 1-%d 切换武器    R 换弹    G 战术道具"),last_key));
    keys(468,p.label("Q  Squad swap     Tab  Scores     N  Zoom map     M  Map     V  Comms",
                     "Q 切换队员    Tab 计分板    N 地图缩放    M 全图    V 战术轮盘"));
}

} // namespace viewer_ui
