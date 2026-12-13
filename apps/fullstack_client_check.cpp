#include "core_dll_hot_reloader.hpp"
#include "udp_client_link.hpp"
#include "room_control.hpp"
#include <array>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>

// 每帧约 16.7 毫秒，网络连接只保留最新快照。若一次休眠跨过两帧，就会漏掉只出现一步的特效。
// 和独服一样，请求毫秒级的唤醒精度。退出时自动归还，检查中途报错也会归还。
struct ClientTimer {
    bool active = timeBeginPeriod(1) == TIMERR_NOERROR;
    ~ClientTimer() { if (active) timeEndPeriod(1); }
};
#endif

using namespace bf::net;
using namespace std::chrono_literals;
// 端到端用例遇到第一个不符合预期的网络或游戏状态就抛出带原因的异常，供外层报告失败。
static void Require(bool condition, const char* why) {
    if (!condition) throw std::runtime_error(why);
}

// 由 scripts/run_fullstack.py 提供两个真实房间凭据和已启动的独服端口。这个客户端测试负责入房和局内行为，脚本随后检查战报入库。
int main(int argc, char** argv) try {
#ifdef _WIN32
    ClientTimer timer;
#endif
    const bool check_final = argc == 9 && std::string_view(argv[8]) == "--check-final";
    Require(argc == 8 || check_final,"expected DLL, map, anim, port, two tokens and CRC");
    const auto map=room::ReadBytes(argv[2]), anim=room::ReadBytes(argv[3]);
    // 换人可能接管使用第五件装备的队友，宿主在热重载后也要恢复同一份目录。
    const auto path = std::filesystem::path(argv[3]).parent_path() / "weapons.simwep";
    const auto weapons = std::filesystem::exists(path) ? room::ReadBytes(path.string()) : std::vector<std::byte>{};
    const auto port=room::Number<uint16_t>(argv[4]);
    const auto crc=room::Number<uint64_t>(argv[7],16);
    const auto token0=room::Number<uint64_t>(argv[5],16), token1=room::Number<uint64_t>(argv[6],16);
    // Actual CRC reject on the second roster token must not consume its admission.
    {
        // 先故意改掉 CRC 的最低一位。客户端确实被拒后，稍后再用正确地图和同一人的票入场，从而验证一次地图不符没有消耗有效名额。
        UdpClientLink wrong("127.0.0.1",port,token1,crc^1);
        auto hooks=wrong.Hooks();
        SimClientNetFrame f{};
        const auto timeout=std::chrono::steady_clock::now()+3s;
        while (wrong.Status()!=SIM_NET_REJECTED && std::chrono::steady_clock::now()<timeout) {
            hooks.poll(hooks.user,&f);
            std::this_thread::sleep_for(10ms);
        }
        Require(wrong.Status()==SIM_NET_REJECTED,"map mismatch was not rejected");
        // 用正确地图重连之前，继续轮询 20 次，确保把拒绝消息的确认包发出去。
        // 每次都从相同起点算截止时间。若系统某次晚唤醒几毫秒，后面的轮询就不会跟着全体推迟。
        const auto rejected_at = std::chrono::steady_clock::now();
        for (int i=1; i<=20; ++i) {
            hooks.poll(hooks.user,&f);
            std::this_thread::sleep_until(rejected_at + i * 10ms);
        }
    }
    // Connect in reverse order: the issued token, not arrival order, chooses slot.
    // 让两个账号倒序连接，再核对服务端分配的槽位。这样能验证平台发下来的身份与进场先后顺序相互独立。
    std::array<std::unique_ptr<UdpClientLink>,2> links;
    std::array<std::unique_ptr<CoreDllHotReloader>,2> clients;
    SimMapInfo map_info{};
    for(int i=1;i>=0;--i) {
        clients[i]=std::make_unique<CoreDllHotReloader>(argv[1],CoreClientConfig{.map=map,.anim=anim,.weapons=weapons});
        auto& c=*clients[i];
        Require(c.Open(),"real core DLL load");
        Require(c.Api().get_map_crc64(c.Context())==crc,"local cooked CRC differs");
        Require(c.Api().get_map_info && c.Api().get_map_info(c.Context(), &map_info), "map metadata unavailable");
        links[i]=std::make_unique<UdpClientLink>("127.0.0.1",port,i?token1:token0,crc);
        Require(c.AttachNetwork(links[i]->Hooks(),links[i]->TacticalFetch()),"network attach");
    }
    bool initial[2]{}, slide[2]{}, sprint[2]{}, hud_ready[2]{};
    bool finished[2]{};
    bool reloaded=false, collapse=false, rewind_kill=false, swapped=false, vault=false, captured=false;
    unsigned frames=0, ready_frame=0, movement_start=0;
    uint32_t ack[2]{};
    uint8_t last_slot[2]{0,1};
    float xyz[2][3]{};
    SimSlotStats observed[2]{};
    // 连接只保留最后一份快照。同一帧可能读到两次，所以两名玩家各记一个已检查的步号。
    uint32_t fx_tick[2]{};
    const auto observeFx = [&](unsigned i, const SimTacticalSnapshot& t) {
        if (fx_tick[i] == t.base.server_tick) return;
        fx_tick[i] = t.base.server_tick;
        for(unsigned j=0;j<t.base.fx_event_count;++j) {
            const auto& e=t.base.fx_events[j];
            if(i==0 && (e.event.shooter_slot==0||e.event.shooter_slot==1||e.event.target_slot==0||e.event.target_slot==1))
                std::printf("FX tick %u type %u source %u target %u zone %u rewind %u\n",t.base.server_tick,e.event.fx_type,e.event.shooter_slot,e.event.target_slot,e.event.hit_zone,e.rewind_ticks);
            rewind_kill|=e.event.fx_type==SIM_FX_PLAYER_KILL && e.event.shooter_slot==0 &&
                e.event.hit_zone==1 && e.rewind_ticks>0;
        }
    };
    auto start=std::chrono::steady_clock::now(), next=start;
    while(std::chrono::steady_clock::now()-start<20s) {
        for(unsigned i=0;i<2;++i) {
            auto& c=*clients[i];
            SimInputCmd cmd{};
            const unsigned age=ready_frame ? frames-ready_frame : 0;
            if (ready_frame && !check_final) {
                // All these commands act only on the original fictional greybox.
                // The objective preset puts two players in a reproducible authored
                // encounter with a destructible prop and nearby low cover.
                if (i==1 && age>=15 && age<50 && !collapse) cmd.button_mask=SIM_BTN_FIRE_PRIMARY;
                if (i==0 && age>=55 && age<110 && !rewind_kill) {
                    cmd.button_mask=SIM_BTN_FIRE_PRIMARY;
                    cmd.pitch_q16=110;
                }
                // 击杀已确认就开始移动，避免慢机器在更换动态库时错过翻越的时机。
                if (i==0 && (rewind_kill || age>=120)) {
                    if (!movement_start) movement_start=frames;
                    const auto m=frames-movement_start;
                    if(m<35) {
                        cmd.move_forward_q7=127; cmd.yaw_q16=32768; cmd.button_mask=SIM_BTN_SPRINT;
                        if(m>=15) cmd.button_mask|=SIM_BTN_SLIDE;
                    } else if(m<100 || xyz[0][2]<15.45f) {
                        cmd.move_forward_q7=127; cmd.yaw_q16=0;
                    } else if(!vault) {
                        cmd.move_forward_q7=127; cmd.yaw_q16=16384;
                        if(m%10==0) cmd.button_mask=SIM_BTN_JUMP;
                    }
                }
                if(i==1 && age>=120) {
                    cmd.move_forward_q7=127; cmd.yaw_q16=32768; cmd.button_mask=SIM_BTN_SPRINT;
                    if(age>=150&&age<158) cmd.button_mask|=SIM_BTN_SLIDE;
                }
            }
            const auto* v=c.Api().tick_and_interpolate(c.Context(),1.f/60.f,&cmd);
            Require(v!=nullptr,"null frame");
            if(links[i]->Status()==SIM_NET_REJECTED) throw std::runtime_error("valid token rejected");
            auto hooks=links[i]->Hooks();
            SimClientNetFrame f{};
            hooks.poll(hooks.user,&f);
            if(links[i]->Status()==SIM_NET_CONNECTED&&!initial[i]) {
                Require(f.assigned_slot==i && f.initial_masks,"assigned roster slot or masks");
                const auto buildings = check_final ? map_info.building_count : 4;
                Require(buildings <= SIM_MAX_BUILDINGS, "invalid building count");
                for(int b=0;b<buildings;++b) Require(f.initial_masks[b]==0xfffff,"initial 20-piece building mask");
                for(int b=buildings;b<SIM_MAX_BUILDINGS;++b) Require(!f.initial_masks[b],"unexpected building mask");
                initial[i]=true;
            }
            // 从服务器最新的战术快照读取武器、姿态和队伍状态。检查这些结果可验证输入已经进入权威模拟。
            if(const auto* tactical=links[i]->LatestTactical()) {
                const auto& t=*tactical;
                const auto& h=t.hud;
                if(!hud_ready[i]) {
                    std::printf("HUD slot %u weapon %u ammo %u squad %u\n",i,unsigned(h.weapon),unsigned(h.ammo),unsigned(h.squad_alive));
                    Require(h.weapon==(i?SIM_WEAPON_ROCKET:SIM_WEAPON_SNIPER),"platform loadout not honored");
                    Require(h.flag_count==(check_final ? map_info.flag_count : 3) && h.squad_alive>1,"flags or squad missing");
                    hud_ready[i]=true;
                }
                // 选图验收要在两个独立的客户端上都读到胜负和归零票数。
                finished[i] |= h.match_over && (h.tickets[0] == 0 || h.tickets[1] == 0);
                sprint[i]|=t.local.stance==SIM_STANCE_SPRINT;
                slide[i]|=t.local.stance==SIM_STANCE_SLIDE;
                if(i==0) vault|=t.local.stance==SIM_STANCE_VAULT;
                if(i==1) swapped|=h.local_slot_id!=1;
                last_slot[i]=h.local_slot_id;
                for(unsigned p=0;p<t.base.player_count;++p)
                    if(t.base.players[p].slot_id==h.local_slot_id)
                        std::copy_n(t.base.players[p].pos,3,xyz[i]);
                for(unsigned b=0;b<t.base.building_count;++b) collapse|=t.base.building_alive_masks[b]!=0xfffff;
                observeFx(i,t);
                if(h.local_slot_id==i) observed[i]=h.stats[i];
                captured|=h.flags[0].owner==0&&h.flags[1].owner==0&&h.flags[2].owner==0;
            }
            ack[i]=v->last_ack_tick;
        }
        if(!ready_frame&&hud_ready[0]&&hud_ready[1]) {
            ready_frame=frames?frames:1;
            // A second endpoint must not be admitted with an already redeemed token.
            // 现在首个连接已经入场，另开连接重复使用它的令牌应被拒绝。这个阶段与前面“地图错误后用正确地图重试”检验不同条件。
            UdpClientLink duplicate("127.0.0.1",port,token0,crc);
            auto hooks=duplicate.Hooks(); SimClientNetFrame f{};
            const auto until=std::chrono::steady_clock::now()+2s;
            while(duplicate.Status()!=SIM_NET_REJECTED&&std::chrono::steady_clock::now()<until) {
                hooks.poll(hooks.user,&f); std::this_thread::sleep_for(10ms);
            }
            Require(duplicate.Status()==SIM_NET_REJECTED,"one-use token was not rejected");
            next=std::chrono::steady_clock::now();
        }
        if(ready_frame && frames-ready_frame==170) {
            Require(clients[0]->ReloadNow(),"cooked-map live reload failed");
            reloaded=true;
        }
        if(frames%120==0) {
            std::printf("frame %u | positions %.2f %.2f / %.2f %.2f | mask-change %d kill %d swap %d vault %d flags %d | slot %u %u\n",
                        frames,xyz[0][0],xyz[0][2],xyz[1][0],xyz[1][2],collapse,rewind_kill,swapped,vault,captured,last_slot[0],last_slot[1]);
            std::fflush(stdout);
        }
        if (check_final && finished[0] && finished[1]) break;
        if(ready_frame && frames-ready_frame>250 && initial[0]&&initial[1]&&slide[0]&&slide[1]&&
            collapse&&rewind_kill&&swapped&&vault&&captured&&reloaded&&ack[0]>120&&ack[1]>120) break;
        ++frames;
        next+=16667us;
        // 两次游戏输入之间再收一次包，避免只出现一步的事件被下一份快照覆盖。
        // 这里只读事件，不推进模拟，也不额外发送输入，两个客户端仍各自按 60 Hz 操作。
        if (ready_frame) {
            std::this_thread::sleep_until(next - 8333us);
            for (unsigned i=0; i<2; ++i) {
                auto hooks = links[i]->Hooks();
                SimClientNetFrame frame{};
                hooks.poll(hooks.user, &frame);
                if (const auto* t = links[i]->LatestTactical()) observeFx(i,*t);
            }
        }
        std::this_thread::sleep_until(next);
    }
    std::printf("CRC/masks %d %d | HUD %d %d | sprint %d %d | slide %d %d | ACK %u %u | reload %d | collapse %d rewind-kill %d swap %d vault %d flags %d\n",
        initial[0],initial[1],hud_ready[0],hud_ready[1],sprint[0],sprint[1],slide[0],slide[1],ack[0],ack[1],reloaded,collapse,rewind_kill,swapped,vault,captured);
    for(unsigned i=0;i<2;++i) {
        const auto& st=observed[i];
        std::printf("OBSERVED slot %u %u %u %u %u %u\n",i,st.kills,st.deaths,st.headshots,st.captures,st.buildings_broken);
    }
    if (check_final) {
        Require(initial[0] && initial[1] && hud_ready[0] && hud_ready[1] && reloaded &&
                ack[0] > 120 && ack[1] > 120 && finished[0] && finished[1], "missing final match snapshot");
        return 0;
    }
    Require(initial[0]&&initial[1]&&hud_ready[0]&&hud_ready[1]&&sprint[0]&&sprint[1]&&slide[0]&&slide[1]&&
        ack[0]>120&&ack[1]>120&&reloaded&&collapse&&rewind_kill&&swapped&&vault&&captured,"fullstack client verification incomplete");
    return 0;
} catch(const std::exception& e) {
    std::fprintf(stderr,"fullstack client: %s\n",e.what());
    return 1;
}
