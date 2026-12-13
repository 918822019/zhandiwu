#include "allocation_window.hpp"
#include "game_authority.hpp"
#include "weaknet_loopback_backend.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <memory>

namespace {
using namespace bf::net;
constexpr std::size_t kClients = SIM_MAX_PLAYERS;
constexpr unsigned kMeasuredFrames = 600;
constexpr WeakNetConfig kWeak{.rtt_ms = 100, .jitter_ms = 15, .drop_percent = 3};

// 每个机器人持有独立客户端运行时和网络会话。传输后端用内存队列模拟收发，能在同一进程验证 64 人协议和服务端负载。
struct Bot {
    using Runtime = std::unique_ptr<SimClientRuntime, decltype(&sim_client_destroy)>;
    Runtime runtime;
    WeakNetLoopbackBackend backend;
    GameClientSession session;
    TransportStats before{}, server_before{};
    std::uint32_t decoded_tick = 0;
    unsigned samples = 0;
    unsigned remote_count = 0;

    // 一个模拟玩家也有独立的客户端世界、传输后端和会话。所有玩家共享虚拟网络，但槽号、地图握手和预测进度仍逐人维护。
    Bot(WeakNetLoopback& fabric, std::size_t slot)
        : runtime(sim_client_create(static_cast<std::uint8_t>(slot), SIM_COORD_RH_YUP_METERS), &sim_client_destroy),
          backend(fabric, ClientHandshake{kGameConnectToken, sim_client_get_map_crc64(runtime.get())}),
          session(sim_client_get_map_crc64(runtime.get())) {
        backend.SetWeakNetConfig(kWeak);
    }
    // 机器人先处理到达的快照，再执行一次本地客户端更新。把核心实际生成的指令发出去，才能用确认进度判断这个客户端是否真正跟上对局。
    bool Frame(std::size_t slot, std::uint64_t now, unsigned tick) {
        session.Poll(backend, now);
        if (!session.Connected()) return !session.Rejected();
        if (session.Slot() != slot) return false;
        if (const auto* snap = session.Latest(); snap && decoded_tick != snap->server_tick) {
            decoded_tick = snap->server_tick;
            sim_client_ingest_snapshot(runtime.get(), snap);
            ++samples;
        }
        auto input = PatrolInput(tick, slot);
        const auto* view = sim_client_tick_and_interpolate(runtime.get(), 1.0f / 60, &input);
        if (!view || view->submitted_input_count != 1) return false;
        remote_count = std::max(remote_count, view->active_player_count);
        return session.SendInput(backend, view->submitted_inputs[0], now);
    }
};

double WireKbps(const TransportStats& a, const TransportStats& b, bool tx) {
    // Include IPv4 (20) + UDP (8) on each Track B datagram. Count simulated
    // losses at the sender, as they have already consumed its uplink budget.
    const auto bytes = tx ? b.tx_bytes_total - a.tx_bytes_total : b.rx_bytes_total - a.rx_bytes_total;
    const auto packets = tx ? b.tx_packets_total - a.tx_packets_total : b.rx_packets_total - a.rx_packets_total;
    // 600 步的测量期相当于 10 秒模拟时间。字节数乘 8 转为比特，再除以秒数和 1000 得到 Kbps。
    return (bytes + packets * 28) * 8.0 / (kMeasuredFrames / 60.0 * 1000.0);
}
}

int VerifyNet64Players() {
    auto authority = std::make_unique<GameAuthority>(0);
    WeakNetLoopback fabric;
    WeakNetLoopbackBackend server(fabric, authority->Handshake());
    server.SetWeakNetConfig(kWeak);
    std::array<std::unique_ptr<Bot>, kClients> bots;
    for (std::size_t slot = 0; slot < bots.size(); ++slot) {
        bots[slot] = std::make_unique<Bot>(fabric, slot);
        if (!bots[slot]->runtime || !bots[slot]->backend.IsOpen()) return 1;
    }

    unsigned clock = 0;
    bool ok = true;
    const auto drive_clients = [&] {
        ++clock;
        // 这是模拟网络使用的微秒时钟。每轮都按 60 Hz 换算；即使测试几秒就跑完，包的延迟和丢包统计仍按这条模拟时间线推进。
        const auto now = std::uint64_t(clock) * 1000000u / 60u;
        for (std::size_t slot = 0; slot < bots.size(); ++slot)
            ok &= bots[slot]->Frame(slot, now, clock);
        return now;
    };
    // 先让连接建立并积累快照，再取计数器起点。下面 600 步只测稳定运行时段，避免把初始化成本混入每步预算。
    for (unsigned warmup = 0; warmup < 180; ++warmup)
        authority->Frame(server, drive_clients());
    unsigned joined = 0;
    for (const auto& bot : bots) {
        const auto* masks = bot->session.InitialMasks();
        joined += bot->session.Connected() && masks &&
            std::equal(masks, masks + kMaxBuildings, authority->Handshake().building_alive_masks.begin());
        bot->before = bot->backend.GetStats();
        bot->server_before = server.GetPeerStats(PeerId(bot->session.Slot() + 1));
        bot->samples = 0;
    }
    const auto server_before = server.GetStats();
    double elapsed_us = 0;
    {
        AllocationWindow measure;
        for (unsigned f = 0; f < kMeasuredFrames; ++f) {
            const auto now = drive_clients();
            // 计时范围只包含服务器这一步。drive_clients 已经在上一行执行，统计各客户端的工作时间会得到不同的指标。
            const auto start = std::chrono::steady_clock::now();
            authority->Frame(server, now);
            elapsed_us += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
        }
    }
    const auto allocations = TrackedAllocations();
    const auto server_after = server.GetStats();
    const auto mean_us = elapsed_us / kMeasuredFrames;
    const auto down_tx_mean = WireKbps(server_before, server_after, true) / bots.size();
    double up_mean = 0, max_up = 0, max_down = 0;
    unsigned min_samples = kMeasuredFrames;
    std::uint64_t lost = server_after.dropped_sim_packets - server_before.dropped_sim_packets;
    for (std::size_t s = 0; s < bots.size(); ++s) {
        auto& bot = *bots[s];
        const auto after = bot.backend.GetStats();
        const auto up = WireKbps(bot.before, after, true);
        const auto down = WireKbps(bot.server_before, server.GetPeerStats(PeerId(s + 1)), true);
        max_up = std::max(up, max_up);
        max_down = std::max(down, max_down);
        up_mean += up / bots.size();
        lost += after.dropped_sim_packets - bot.before.dropped_sim_packets;
        min_samples = std::min(min_samples, bot.samples);
        const auto* snap = bot.session.Latest();
        // Low traffic from a stalled peer cannot pass the bandwidth gate.
        // 带宽很低也可能是因为客户端已经收不到数据了。这里同时要求收到足够多的不同快照，并且输入确认号和最新快照都跟得上对局。
        ok &= bot.samples >= 100 && bot.decoded_tick + 45 >= authority->Tick() &&
            bot.remote_count >= 2 && authority->Ack(s) >= kMeasuredFrames && snap &&
            snap->ack_client_tick_for_receiver >= kMeasuredFrames &&
            snap->map_crc64 == authority->Handshake().map_crc64;
    }
    ok &= joined == kClients && authority->Connected() == kClients &&
          authority->LastSnapshot().player_count == kClients && down_tx_mean <= 250.0 &&
          max_down <= 250.0 && max_up <= 50.0 && mean_us < 4000.0 && allocations == 0 && lost > 0;
    std::printf("MapCRC64=%016llx handshakes+masks=%u/%zu | 60Hz frames=%u after 180 warmup | RTT=100ms jitter=+/-15ms loss=3%%\n"
                "IPv4/UDP included: downstream mean sent %.2f Kbps, highest peer sent %.2f Kbps | upstream mean %.2f max %.2f Kbps\n"
                "authority avg %.2f us (poll+input+physics+snapshot+broadcast), steady allocations %zu | min decoded frames %u | dropped %llu | %s\n",
        static_cast<unsigned long long>(authority->Handshake().map_crc64), joined, kClients, kMeasuredFrames,
        down_tx_mean, max_down, up_mean, max_up, mean_us, allocations, min_samples,
        static_cast<unsigned long long>(lost), ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

