// “冒烟测试”先跑通最常用的流程，尽早发现开不了局、按键没反应、画面数据没更新等问题。
// 这里通过公开的 C 接口在同一个进程里运行客户端和本地服务器，不用联网或打开窗口。
// 第一局检查队伍、场景和按键，第二局检查建筑破坏。返回 0 表示全部通过，其他数字便于定位失败点。
#include "sim_ffi.h"
#include <vector>
#include <fstream>
#include <iterator>
#include <cstdio>
#include <cmath>
#include <memory>

// “烘焙”指把地图和动画预先转成模拟能直接读取的格式。按二进制读取，保留文件的每一个字节。
static std::vector<char> bytes(const char* path) {
    std::ifstream f(path,std::ios::binary);
    return {std::istreambuf_iterator<char>(f),{}};
}

int main() {
    auto map=bytes("cooked_sim_data/rotterdam_greybox.simmap"), anim=bytes("cooked_sim_data/bf_tactical.simanim");
    // 创建客户端时选用 UE 的坐标约定，画面里的位置按厘米读。unique_ptr 负责在提前返回或换局时
    // 调用 sim_client_destroy 释放旧客户端，c.get() 只是把当前客户端的地址借给接口用。
    std::unique_ptr<SimClientRuntime,decltype(&sim_client_destroy)> c(
        sim_client_create_with_map(0,SIM_COORD_LH_ZUP_CENTIMETERS,map.data(),map.size()), sim_client_destroy);
    if(!c || !sim_client_start_local_match(c.get(),map.data(),map.size(),anim.data(),anim.size())) return 1;
    // HUD 是屏幕上给玩家看的对局信息。开局应有两队各 200 票、3 个据点，本小队 4 人存活。
    SimMatchHudState h{};
    if(!sim_client_get_match_hud(c.get(),&h)||h.tickets[0]!=200||h.tickets[1]!=200||h.flag_count!=3||h.squad_alive!=4) return 2;
    const auto initialAmmo=h.ammo;
    bool shot=false, moved=false, reloaded=false, swapped=false;
    float x=0;
    // 每次给模拟 1/60 秒。i 从 0 数起，前 50 次向前走，在 60、90、320 分别按一次开火、换弹、换人。
    // 每轮都把 cmd 清零再填，这样只按一次的键就不会在下一轮被当成一直按住。
    for(int i=0;i<440;++i) {
        SimInputCmd cmd{}; cmd.move_forward_q7=i<50?127:0;
        cmd.button_mask=i==60?SIM_BTN_FIRE_PRIMARY:i==90?SIM_BTN_RELOAD:i==320?SIM_BTN_SQUAD_SWAP:0;
        auto*v=sim_client_tick_and_interpolate(c.get(),1.f/60,&cmd);
        if(!v || !sim_client_get_match_hud(c.get(),&h)) return 3;
        // v 指向本轮的画面数据，下一轮会复用这块内存，所以只记下首轮的 X 值。前进超过 50 厘米才算移动成功。
        if(!i) x=v->camera_pos[0];
        if(i<51 && v->camera_pos[0]>x+50) moved=true;
        // 观察按键造成的结果。先见到弹量下降，再在换人前回到初始值，避免把队友的满弹量算成换弹成功。
        // 换人后还要看到本机控制的角色编号离开 0。几个结果可能出现在不同帧，分别记下即可。
        if(h.ammo<initialAmmo)shot=true;
        if(shot && h.ammo==initialAmmo && i<320)reloaded=true;
        if(i>320 && h.local_slot_id!=0)swapped=true;
        if(i==15 && (v->building_count!=4 || v->active_player_count!=16)) return 4;
    }
    std::printf("16 soldiers, 4 buildings, 3 objectives; input moved=%d shot=%d reload=%d squad swap=%d; final tickets %u/%u\n",moved,shot,reloaded,swapped,h.tickets[0],h.tickets[1]);
    if (!(moved&&shot&&reloaded&&swapped)) return 5;

    // 第二局重新创建客户端，保证起点和建筑状态不受上一局影响。用预设输入触发场景里的建筑破坏，
    // 再从画面里分别检查“一闪而过的事件”和“留在场景里的变化”。
    c.reset(sim_client_create_with_map(0,SIM_COORD_LH_ZUP_CENTIMETERS,map.data(),map.size()));
    if (!c || !sim_client_start_local_match(c.get(),map.data(),map.size(),anim.data(),anim.size())) return 6;
    uint64_t before=0, after=0;
    bool broke=false;
    for(int i=0;i<90;++i) {
        SimInputCmd cmd{};
        if(i==0) cmd.button_mask=SIM_BTN_SELECT_WEAPON|(SIM_WEAPON_ROCKET<<9);
        if(i==30) cmd.button_mask=SIM_BTN_FIRE_PRIMARY;
        const double yaw=std::atan2(-22.3 - (-16.), -23.35 - (-26.));
        cmd.yaw_q16=static_cast<uint16_t>(static_cast<int32_t>(yaw*65536./(2.*3.141592653589793)));
        const auto* v=sim_client_tick_and_interpolate(c.get(),1.f/60,&cmd);
        if (!v || v->building_count!=4) return 7;
        // 第 0 栋建筑用一个 64 位整数记录各块是否还在，每个 1 代表一块还在。保存首轮和最新一轮的数值。
        after=v->building_alive_masks[0];
        if (!i) before=after;
        // 特效事件可能只出现一帧，必须每轮查看。只记录槽位 0 触发的破坏，排除其他角色的事件。
        for (uint32_t j=0;j<v->fx_event_count;++j)
            if(v->fx_events[j].fx_type==SIM_FX_BUILDING_BREAK && v->fx_events[j].shooter_slot==0) broke=true;
    }
    std::printf("Building 0 mask %llx -> %llx; local break FX=%d\n",
        static_cast<unsigned long long>(before),static_cast<unsigned long long>(after),broke);
    // ~after 把现在缺失的块标成 1，再与 before 按位取交集，留下“原来有、现在没了”的块。
    // 既要看到本机触发的破坏事件，又要看到第 0 栋建筑确实少了块，两项都满足才通过。
    return (broke && (before & ~after)) ? 0 : 8;
}
