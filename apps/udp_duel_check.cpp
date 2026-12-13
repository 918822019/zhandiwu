#include "core_dll_hot_reloader.hpp"
#include "udp_client_link.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace {
using namespace bf::net;
using Clock = std::chrono::steady_clock;
constexpr float dt = 1.0f / 60.0f;
// 遇到第一项失败的握手、同步或重载检查便带着描述退出本次测试，由 main 统一报告。
void Require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

struct Character {
    float x{}, y{}, z{};
    int hp = -1;
    bool crouched{};
};

// 同一测试程序里有两个独立客户端。第二个客户端的 UDP 会话由此处的宿主持有，方便验证替换核心 DLL 后能否继续原连接。
struct Pair {
    // The session used by the second DLL belongs to the host throughout F5.
    std::unique_ptr<UdpClientLink> link;
    CoreDllHotReloader a, b;
    const SimRenderView* views[2]{};
    bool second = false;
    Clock::time_point next = Clock::now();
    // 用同一 DLL 路径构造两个独立客户端加载器。这里只准备对象，实际加载和建立网络连接由 Run 完成。
    explicit Pair(const char* dll) : a(dll), b(dll) {}

    // 每次给两端各提交一份输入并取得各自的视图；第二个客户端尚未入场时只更新第一个。这里还按真实时间等待，让独立进程中的服务器有机会推进。
    void Step(SimInputCmd input0 = {}, SimInputCmd input1 = {}) {
        views[0] = a.Api().tick_and_interpolate(a.Context(), dt, &input0);
        if (second) views[1] = b.Api().tick_and_interpolate(b.Context(), dt, &input1);
        Require(views[0] && (!second || views[1]), "DLL returned no render view");
        next = std::max(next + std::chrono::microseconds(16667), Clock::now());
        std::this_thread::sleep_until(next);
    }
    template<class Predicate>
    // 各端收到快照有先后。每次先推进一帧再检查条件，用最大步数限制等待，避免武断假定网络包在某帧必达。
    void Until(Predicate condition, const char* error, int limit = 240) {
        for (int i = 0; i < limit; ++i) {
            Step();
            if (condition()) return;
        }
        throw std::runtime_error(error);
    }
    // 画面数组压紧存储，只收录当前活跃的角色。先找玩家稳定的槽号，再用找到的数组下标读取坐标；不能直接把槽号当成下标。
    Character Get(int observer, int slot) const {
        const auto& v = *views[observer];
        for (unsigned i = 0; i < v.active_player_count; ++i) {
            if (v.player_slot_ids[i] == slot)
                return {v.player_positions[3*i], v.player_positions[3*i+1], v.player_positions[3*i+2],
                        v.player_health[i], v.player_stances[i] != 0};
        }
        return {};
    }
    // 分别核对两个客户端的可见建筑状态，两边都达到预期才放行，防止把先收到包的一侧误当成全局都已同步。
    bool Masks(uint64_t expected) const {
        for (auto* v : views) {
            if (!v || v->building_count != 1 || v->building_alive_masks[0] != expected) return false;
        }
        return true;
    }
};

// 前后建立两个客户端，各走一种接入方式。第一个让核心自己连接 UDP，第二个把宿主创建的链路交给核心，稍后能在连接仍存活时测试替换 DLL。
void Run(const char* dll, uint16_t port) {
    Pair p(dll);
    Require(p.a.Open() && p.b.Open(), "cannot open both production DLLs");
    const auto& api = p.a.Api();
    Require(api.connect_udp && api.local_slot && api.network_state &&
            api.connect_udp(p.a.Context(), "127.0.0.1", port, SIM_DEFAULT_CONNECT_TOKEN),
            "C99 UDP connection did not open");
    p.Until([&] { return api.network_state(p.a.Context()) == SIM_NET_CONNECTED; }, "first handshake timed out");
    Require(api.local_slot(p.a.Context()) == 0, "expected a fresh server and first slot 0");
    p.link = std::make_unique<UdpClientLink>("127.0.0.1", port, SIM_DEFAULT_CONNECT_TOKEN,
                                             p.b.Api().get_map_crc64(p.b.Context()));
    Require(p.link->IsOpen() && p.b.AttachNetwork(p.link->Hooks()), "cannot attach host-owned UDP session");
    p.second = true;
    p.Until([&] {
        return p.link->Slot() == 1 && p.b.Api().local_slot(p.b.Context()) == 1 &&
               p.views[0]->last_ack_tick > 6 && p.views[1]->last_ack_tick > 6 && p.Masks(0xFFF) &&
               p.Get(0,1).hp == 100 && p.Get(1,0).hp == 100;
    }, "missing assigned slot, map, input ACK or remote player");
    for (int i = 0; i < 20; ++i) p.Step();

    // Players spawn beside opposite gate supports. Face each other for one
    // primary input, then verify the authoritative health in both HUD views.
    // 两个角色用相反朝向各发一次普通开火指令。等待两个客户端都看到双方生命值低于满血、仍存活且数值一致，以验证各自收到了相同的伤害结果。
    SimInputCmd shot0{}, shot1{};
    shot0.yaw_q16 = 16384; shot1.yaw_q16 = 49152;
    shot0.button_mask = shot1.button_mask = SIM_BTN_FIRE_PRIMARY;
    p.Step(shot0, shot1);
    p.Until([&] {
        for (int slot = 0; slot < 2; ++slot) {
            const int hp = p.Get(0, slot).hp;
            if (hp <= 0 || hp >= 100 || p.Get(1, slot).hp != hp) return false;
        }
        return true;
    }, "reciprocal primary damage did not converge in the two views");
    std::printf("UDP duel: slots 0+1, authoritative HP %d/%d on both clients\n",
                p.Get(0,0).hp, p.Get(0,1).hp);
    SimInputCmd blast{};
    blast.button_mask = SIM_BTN_FIRE_EXPLOSIVE;
    p.Step(blast, {});
    p.Until([&] { return p.Masks(0xFFE); }, "first gate support did not break on both clients");

    // 热重载前记下预测和输入确认的帧号。恢复后不仅要保留墙体状态，下一条输入还应从旧帧继续编号。
    const auto prior = p.views[1]->local_pred_tick;
    const auto prior_ack = p.views[1]->last_ack_tick;
    const auto start = Clock::now();
    Require(p.b.ReloadNow(), "live DLL checkpoint restore failed");
    const auto ms = std::chrono::duration<double, std::milli>(Clock::now()-start).count();
    Require(p.b.Api().local_slot(p.b.Context()) == 1, "reload lost local slot");
    p.Step();
    Require(p.views[1]->local_pred_tick == prior + 1 && p.views[1]->last_ack_tick >= prior_ack &&
            p.Masks(0xFFE), "reload lost prediction tick, authoritative ACK or building mask");
    p.Step({}, blast);
    p.Until([&] { return p.Masks(0) && p.views[1]->last_ack_tick > prior_ack; },
            "final gate collapse failed or ACKs stopped after reload");

    // 让客户端 1 蹲着向前移动再跳跃，但从客户端 0 观察槽 1 的姿态与位置。这样验到的是另一端实际收到的运动结果，单看操作者的本地预测无法证明同步成功。
    const float start_z = p.Get(0,1).z;
    SimInputCmd motion{};
    motion.move_forward_q7 = 127; motion.button_mask = SIM_BTN_CROUCH;
    bool saw_crouch = false, saw_jump = false;
    for (int i = 0; i < 32; ++i) {
        p.Step({}, motion);
        saw_crouch |= p.Get(0,1).crouched;
    }
    Require(saw_crouch && p.Get(0,1).z > start_z + 0.1f, "remote crouch or movement not visible");
    motion = {};
    p.Step({}, motion);
    motion.button_mask = SIM_BTN_JUMP;
    p.Step({}, motion);
    for (int i = 0; i < 64; ++i) {
        p.Step();
        saw_jump |= p.Get(0,1).y > 0.20f;
    }
    Require(saw_jump, "remote jump not visible");

    // The reliable initial mask must reflect the live arena for a late join.
    // A different map must be rejected before any input can enter that arena.
    // 晚加入者应该拿到已经全部倒塌的建筑掩码 0。作为对照，另一条连接只改动地图校验值的一位，要求服务器拒绝并保持未分配槽号。
    const auto crc = api.get_map_crc64(p.a.Context());
    UdpClientLink late("127.0.0.1", port, SIM_DEFAULT_CONNECT_TOKEN, crc);
    UdpClientLink mismatch("127.0.0.1", port, SIM_DEFAULT_CONNECT_TOKEN, crc ^ 1);
    auto late_hooks = late.Hooks(), wrong_hooks = mismatch.Hooks();
    p.Until([&] {
        SimClientNetFrame lf{}, wf{};
        const auto accepted = late_hooks.poll(late_hooks.user, &lf);
        const auto refused = wrong_hooks.poll(wrong_hooks.user, &wf);
        return accepted == SIM_NET_CONNECTED && lf.initial_masks && lf.initial_masks[0] == 0 &&
               refused == SIM_NET_REJECTED && wf.assigned_slot == UINT8_MAX;
    }, "late-join masks or CRC mismatch rejection failed");
    std::printf("UDP duel PASS: masks FFF->FFE->000, slot 1 F5 %.3f ms at tick %u, "
                "ACK %u->%u, remote crouch/move/jump, late mask=000, mismatched CRC rejected\n",
                ms, prior, prior_ack, p.views[1]->last_ack_tick);
}
}

// 脚本把核心 DLL 路径和本机房间端口交给此入口。程序驱动两个真实 UDP 客户端，任一检查失败都通过退出码通知 CTest。
int main(int argc, char** argv) {
    try {
        Require(argc == 3, "usage: udp_duel_check <production DLL path> <port>");
        const std::string_view arg = argv[2];
        uint16_t port{};
        const auto [end, ec] = std::from_chars(arg.data(), arg.data()+arg.size(), port);
        Require(ec == std::errc{} && end == arg.data()+arg.size() && port, "invalid port");
        Run(argv[1], port);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "UDP duel FAIL: %s\n", e.what());
        return 1;
    }
}
