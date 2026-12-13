#include "game_session.hpp"
#include "snapshot_delta_codec.hpp"
#include "game_authority.hpp"
#include "room_control.hpp"
#include "native_udp_backend.hpp"
#include "udp_client_link.hpp"
#include "weaknet_loopback_backend.hpp"

#include <algorithm>
#include <array>
#include <thread>
#include <cstdio>
#include <cstdlib>

namespace {
using namespace bf::net;
#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "session check failed at line %d: %s\n", __LINE__, #expr); \
    std::exit(1); } } while (0)

// 同一虚拟时刻先驱动客户端发起握手，再让服务器接纳，最后让客户端读取接纳号和初始状态。在没有人为延迟的回环网络里就能完成初始化。
void Connect(GameClientSession& session, WeakNetLoopbackBackend& client,
             WeakNetLoopbackBackend& server, uint64_t now) {
    session.Poll(client, now);
    server.Poll(now);
    session.Poll(client, now);
}

// 空槽不能命中步号 0。第 64 步复用第 0 格后，老步号也不能读到新内容。
void CheckSnapshotHistory() {
    SnapshotHistory history;
    NetWorldSnap world{};
    CHECK(!history.Find(0));
    history.Store(world);
    CHECK(history.Find(0));
    world.server_tick = 63;
    history.Store(world);
    world.server_tick = 64;
    history.Store(world);
    CHECK(!history.Find(0) && history.Find(63) && history.Find(64));
    history.Clear();
    CHECK(!history.Find(63) && !history.Find(64));
}

// 在一个进程内创建客户端和服务器，分别模拟快照丢失和输入丢失。断言核对下一包是否从正确的旧世界还原，以及旧操作能否被后续包补带。
void CheckGameSession() {
    WeakNetLoopback fabric;
    ServerHandshake config{kGameConnectToken, UINT64_C(0x1200999988887777), {0xfff}};
    WeakNetLoopbackBackend server(fabric, config);
    WeakNetLoopbackBackend client(fabric, ClientHandshake{kGameConnectToken, config.map_crc64});
    GameClientSession game(config.map_crc64);
    GameServerPeer peer;
    Connect(game, client, server, 0);
    CHECK(game.Connected() && game.Slot() == 0 && game.InitialMasks()[0] == 0xfff);

    SimWorldSnapshot world{};
    world.player_count = kMaxPlayers;
    world.building_count = 1;
    world.building_alive_masks[0] = 0xfff;
    world.projectile_count = world.fx_event_count = 1;
    world.projectiles[0].pos[0] = 4.25f;
    world.fx_events[0].event.fx_type = SIM_FX_IMPACT_PLAYER;
    world.fx_events[0].event.target_slot = 1;
    world.fx_events[0].rewind_ticks = 7;
    for (uint8_t i = 0; i < kMaxPlayers; ++i) {
        world.players[i].slot_id = i;
        world.players[i].active = 1;
        world.players[i].health = 100;
        world.players[i].pos[0] = float(i);
    }

    // Drop snapshots and inputs independently. Verify the next datagram
    // reconstructs from the client's ACK and redundant commands span the gap.
    const WeakNetConfig drop_all{.drop_percent = 100};
    std::array<uint8_t, kMaxPacketBytes> bytes;
    uint32_t ack = 0;
    for (uint32_t t = 1; t <= 12; ++t) {
        const auto now = uint64_t(t)*16667;
        // 第 7 步恰好既破坏了建筑部件又丢了下行包。客户端当时应仍显示第 6 步，随后收到的差量要能恢复新位图。
        if (t == 7) world.building_alive_masks[0] = 0xf10;
        world.server_tick = t;
        world.ack_client_tick_for_receiver = ack;
        world.players[1].pos[0] = 1.0f + float(t)*0.03125f;
        server.SetWeakNetConfig(t == 7 ? drop_all : WeakNetConfig{});
        CHECK(peer.SendSnapshot(server, 1, world, now));
        game.Poll(client, now);
        CHECK(game.Latest() && game.Latest()->server_tick == (t == 7 ? 6 : t));
        client.SetWeakNetConfig(t == 5 ? drop_all : WeakNetConfig{});
        SimInputCmd cmd{};
        cmd.client_tick = t;
        cmd.button_mask = uint16_t(t);
        CHECK(game.SendInput(client, cmd, now));
        server.Poll(now);
        ReceivedPacket meta{};
        CHECK(server.PopPacket(meta, bytes.data(), bytes.size()) == (t != 5));
        // 第 5 步刻意丢的是反方向的输入，服务端这一轮不应有可取的包。第 6 步的输入包会同时携带第 5 和第 4 步的命令。
        if (t == 5) continue;
        InputBundle bundle;
        CHECK(peer.ReceiveInput(bytes.data(), meta.byte_len, bundle));
        CHECK(bundle.last_recv_server_tick == game.Latest()->server_tick);
        CHECK(bundle.commands[0].client_tick == t);
        if (t >= 3) CHECK(bundle.count == 3 && bundle.commands[1].button_mask == t-1 &&
                          bundle.commands[2].client_tick == t-2);
        ack = t;
    }
    // 快照中两个步号的含义不同。世界已经推进到第 12 步，生成它时服务端最近确认的客户端输入仍是第 11 步，因此二者不应硬凑成相等。
    const auto* latest = game.Latest();
    CHECK(latest->player_count == kMaxPlayers && latest->players[63].slot_id == 63 &&
          latest->players[63].pos[0] == 63 && latest->building_alive_masks[0] == 0xf10);
    CHECK(latest->ack_client_tick_for_receiver == 11 && latest->map_crc64 == config.map_crc64);
    CHECK(latest->projectile_count == 1 && latest->projectiles[0].pos[0] == 4.25f);
    CHECK(latest->fx_event_count == 1 && latest->fx_events[0].event.target_slot == 1 &&
          latest->fx_events[0].rewind_ticks == 7);

    // 只有三条曳光时不用给第四条留空，十个特效仍然装得下。
    // 检查三段数据交界处的值，确保裁剪不会挤掉后面的战术信息。
    SimTacticalSnapshot tactical{};
    tactical.base = world;
    tactical.base.server_tick = 13;
    tactical.base.fx_event_count = 10;
    for (size_t i = 1; i < tactical.base.fx_event_count; ++i)
        tactical.base.fx_events[i] = world.fx_events[0];
    tactical.base.fx_events[9].event.normal[2] = 1.0f;
    tactical.base.projectile_count = 3;
    tactical.base.projectiles[2].prev_pos[1] = 2.5f;
    tactical.local.slide_dir[0] = -1.0f;
    tactical.hud.local_slot_id = game.Slot();
    const auto now = uint64_t(tactical.base.server_tick) * 16667;
    CHECK(peer.SendSnapshot(server, 1, tactical.base, now, &tactical));
    game.Poll(client, now);
    const auto* received = game.Tactical();
    CHECK(received && received->base.server_tick == 13);
    CHECK(received->base.fx_event_count == 10 && received->base.fx_events[9].event.normal[2] == 1.0f);
    CHECK(received->base.projectile_count == 3 && received->base.projectiles[2].prev_pos[1] == 2.5f);
    CHECK(received->local.slide_dir[0] == -1.0f);

    // 第五件装备复用旧按钮的高位。让指令走一次上行，再检查下行的战术状态和界面值。
    SimInputCmd select{};
    select.client_tick = 13;
    select.button_mask = SIM_BTN_SELECT_WEAPON | (1u << SIM_BTN_WEAPON_HIGH_SHIFT);
    CHECK(game.SendInput(client, select, now));
    server.Poll(now);
    ReceivedPacket packet{};
    InputBundle selected{};
    CHECK(server.PopPacket(packet, bytes.data(), bytes.size()));
    CHECK(peer.ReceiveInput(bytes.data(), packet.byte_len, selected));
    CHECK(selected.commands[0].button_mask == select.button_mask);
    tactical.base.server_tick = 14;
    tactical.local.weapon = 4;
    tactical.local.ammo = 60;
    CHECK(peer.SendSnapshot(server, 1, tactical.base, now + 16667, &tactical));
    game.Poll(client, now + 16667);
    received = game.Tactical();
    CHECK(received && received->base.server_tick == 14 && received->local.weapon == 4 &&
          received->local.ammo == 60 && received->hud.weapon == 4 && received->hud.ammo == 60);

    // 晚加入的玩家没有经历第 7 步的破坏，须通过握手获得当前建筑位图。再换一个地图校验值发起连接，验证不同地图的客户端会被拒绝。
    server.SetBuildingMasks(world.building_alive_masks, world.building_count);
    WeakNetLoopbackBackend late(fabric, ClientHandshake{kGameConnectToken, config.map_crc64});
    GameClientSession late_game(config.map_crc64);
    Connect(late_game, late, server, 250000);
    CHECK(late_game.Connected() && late_game.Slot() == 1 && late_game.InitialMasks()[0] == 0xf10);
    WeakNetLoopbackBackend wrong(fabric, ClientHandshake{kGameConnectToken, config.map_crc64+1});
    GameClientSession wrong_game(config.map_crc64+1);
    Connect(wrong_game, wrong, server, 250000);
    CHECK(wrong_game.Rejected() && !wrong_game.Connected());
}

// 把分片先放在固定数组里，可按相反顺序投递，也可故意漏掉首片。
struct ReversedPackets final : ITransportBackend {
    struct Item {
        ReceivedPacket meta{};
        std::array<uint8_t, kMaxPacketBytes> data{};
    };
    std::array<Item, 16> items{};
    size_t count = 0;
    void Poll(uint64_t) override {}
    void SetWeakNetConfig(const WeakNetConfig&) override {}
    TransportStats GetStats() const override { return {}; }
    bool Send(PeerId, NetChannel ch, const uint8_t* bytes, size_t size, uint64_t) override {
        CHECK(count < items.size() && size <= kTrackBMaxPayload);
        auto& item = items[count++];
        item.meta = {kServerPeerId, ch, uint16_t(size)};
        std::copy_n(bytes, size, item.data.data());
        return true;
    }
    bool PopPacket(ReceivedPacket& meta, uint8_t* bytes, size_t capacity) override {
        if (!count) return false;
        const auto& item = items[--count];
        meta = item.meta;
        CHECK(meta.byte_len <= capacity);
        std::copy_n(item.data.data(), meta.byte_len, bytes);
        return true;
    }
};

// 模拟输入乱序。晚到的旧包仍交给上层补帧，但它捎带的旧确认不能导致下一包重发历史变化。
void CheckOutOfOrderAck() {
    ReversedPackets io;
    GameServerPeer peer;
    SimWorldSnapshot world{};
    world.player_count = 1;
    world.players[0].active = 1;
    world.players[0].health = 100;
    const auto send = [&](uint32_t tick, uint32_t expected_base) {
        world.server_tick = tick;
        CHECK(peer.SendSnapshot(io, 1, world, tick) && io.count == 1);
        // 本例没有特效、曳光或战术段。去掉首尾各 4 字节后，剩下的就是差量包。
        const auto& packet = io.items[0];
        const size_t size = packet.meta.byte_len;
        SnapshotDeltaHeader header{};
        CHECK(size > 8 && InspectSnapshotDelta({packet.data.data() + 4, size - 8}, header));
        CHECK(header.delta.has_baseline == (expected_base != 0));
        CHECK(header.delta.baseline_server_tick == expected_base);
        io.count = 0;
        return size;
    };
    const auto input = [&](uint32_t tick, uint32_t ack) {
        InputBundle bundle{};
        bundle.count = 1;
        bundle.commands[0].client_tick = tick;
        bundle.last_recv_server_tick = ack;
        std::array<uint8_t, 128> bytes;
        const auto size = EncodeInputBundle(bundle, bytes);
        InputBundle received{};
        CHECK(size && peer.ReceiveInput(bytes.data(), size, received));
        CHECK(received.commands[0].client_tick == tick && received.last_recv_server_tick == ack);
    };
    send(1, 0);
    world.players[0].pos[2] = 18.0f;
    send(2, 0);
    input(12, 2);
    input(11, 1);
    const auto delta_size = send(3, 2);
    // 收到新输入请求重新同步时必须发全量。换人后，较小的输入序号也会被接纳。
    input(13, 0);
    CHECK(send(4, 0) > delta_size);
    peer.Reset();
    send(5, 0);
    input(1, 5);
    send(6, 5);
}

void CheckFragmentsAndPriority() {
    ReversedPackets io;
    GameServerPeer peer;
    GameClientSession game(123);
    SimTacticalSnapshot t{};
    auto& s = t.base;
    s.player_count = kMaxPlayers;
    s.building_count = kMaxBuildings;
    for (uint8_t i = 0; i < kMaxPlayers; ++i) {
        auto& p = s.players[i];
        p.slot_id = i;
        p.active = 1;
        p.health = 100;
        p.pos[0] = float(i);
        for (auto& v : p.vel) v = 2000.0f + i;
    }
    s.server_tick = 5;
    CHECK(peer.SendSnapshot(io, 1, s, 0, &t) && io.count > 1);
    // 只收到末片不能发布，更不能让服务器拿这份残缺的快照作基准。
    io.items[0] = io.items[io.count - 1];
    io.count = 1;
    game.Poll(io, 0);
    CHECK(!game.Latest());
    ++s.server_tick;
    s.projectile_count = SIM_MAX_PROJECTILES;
    s.projectiles[3].pos[0] = 7.0f;
    s.fx_event_count = 25;
    for (uint8_t i = 0; i < 20; ++i) {
        s.fx_events[i].event.fx_type = SIM_FX_MUZZLE_FLASH;
        s.fx_events[i].event.shooter_slot = i;
    }
    s.fx_events[20].event.fx_type = SIM_FX_IMPACT_WORLD;
    s.fx_events[21].event.fx_type = SIM_FX_PLAYER_KILL;
    s.fx_events[21].event.target_slot = 9;
    s.fx_events[22].event.fx_type = SIM_FX_BUILDING_BREAK;
    s.fx_events[23].event.fx_type = SIM_FX_PLAYER_KILL;
    s.fx_events[23].event.target_slot = 3;
    s.fx_events[24].event.fx_type = SIM_FX_IMPACT_PLAYER;
    t.hud.stats[61].captures = 3;
    t.hud.stats[35].kills = 2;
    CHECK(peer.SendSnapshot(io, 1, s, 1, &t));
    CHECK(io.count >= 3 && io.items[0].meta.channel == NetChannel::ReliableOrdered &&
          io.items[0].data[0] == uint8_t(WireMsgType::KillFeedEvent));
    game.Poll(io, 1);
    CHECK(game.Tactical() && game.Latest()->server_tick == 6);
    const auto& got = game.Tactical()->base;
    CHECK(got.player_count == 64 && got.projectile_count >= 4 && got.projectiles[3].pos[0] == 7.0f);
    for (size_t i = 0; i < kMaxPlayers; ++i)
        CHECK(got.players[i].pos[0] == float(i) && got.players[i].vel[1] == 2000.0f + i);
    CHECK(got.fx_event_count == 9 && game.Latest()->fx_event_count == 9);
    const auto* fx = got.fx_events;
    CHECK(fx[0].event.fx_type == SIM_FX_PLAYER_KILL && fx[0].event.target_slot == 9);
    CHECK(fx[1].event.fx_type == SIM_FX_PLAYER_KILL && fx[1].event.target_slot == 3);
    CHECK(fx[2].event.fx_type == SIM_FX_BUILDING_BREAK && fx[3].event.fx_type == SIM_FX_IMPACT_PLAYER &&
          fx[4].event.fx_type == SIM_FX_IMPACT_WORLD && fx[5].event.fx_type == SIM_FX_MUZZLE_FLASH);
    CHECK(game.Tactical()->hud.stats[61].captures == 3 && game.Tactical()->hud.stats[35].kills == 2);
}

// 每步安排不同的目标。即便整份快照丢掉，可靠通知也必须补到后面的新帧里，且每条只出现一次。
void CheckReliableKills(float drop) {
    WeakNetLoopback fabric;
    ServerHandshake config{kGameConnectToken, 123, {}};
    WeakNetLoopbackBackend server(fabric, config);
    WeakNetLoopbackBackend client(fabric, ClientHandshake{kGameConnectToken, 123});
    GameClientSession game(123);
    GameServerPeer peer;
    Connect(game, client, server, 0);
    CHECK(game.Connected());
    const WeakNetConfig weak{80, 25, drop, 20, 12345};
    server.SetWeakNetConfig(weak);
    client.SetWeakNetConfig(weak);
    SimTacticalSnapshot t{};
    std::array<unsigned, 60> seen{};
    uint32_t last = 0;
    for (uint32_t tick = 1; tick <= 1200; ++tick) {
        const auto now = uint64_t(tick) * 16667;
        server.Poll(now);
        t.base.server_tick = tick;
        t.base.fx_event_count = tick <= seen.size() ? 1 : 0;
        auto& e = t.base.fx_events[0].event;
        e.fx_type = SIM_FX_PLAYER_KILL;
        e.shooter_slot = 63;
        e.target_slot = uint8_t(tick - 1);
        e.hit_zone = 1;
        CHECK(peer.SendSnapshot(server, 1, t.base, now, &t));
        game.Poll(client, now);
        const auto* s = game.Latest();
        if (!s || last == s->server_tick) continue;
        last = s->server_tick;
        CHECK(game.Tactical() && game.Tactical()->base.fx_event_count == s->fx_event_count);
        for (size_t i = 0; i < s->fx_event_count; ++i) {
            const auto& k = s->fx_events[i].event;
            CHECK(k.fx_type == SIM_FX_PLAYER_KILL && k.shooter_slot == 63 && k.hit_zone == 1);
            CHECK(k.target_slot < seen.size() && ++seen[k.target_slot] == 1);
        }
    }
    CHECK(server.GetStats().dropped_sim_packets > 0);
    CHECK(std::all_of(seen.begin(), seen.end(), [](unsigned n) { return n == 1; }));
    std::printf("Kill feed: %zu/%zu once at %.0f%% loss\n", seen.size(), seen.size(), drop);
}

// 每份快照只捎带两名玩家的统计。本测试分别每一步和每两步发一次，检查客户端最终能拼全所有槽位，而不会一直漏掉某几行。
void CheckScoreboardSweep() {
    WeakNetLoopback fabric;
    ServerHandshake config{kGameConnectToken, 123, {}};
    WeakNetLoopbackBackend server(fabric, config);
    WeakNetLoopbackBackend client(fabric, ClientHandshake{kGameConnectToken, config.map_crc64});
    GameClientSession game(config.map_crc64);
    GameServerPeer peer;
    Connect(game, client, server, 0);
    CHECK(game.Connected());

    SimTacticalSnapshot tactical{};
    tactical.hud.local_slot_id = game.Slot();
    uint32_t tick = 0;
    for (const uint32_t stride : {1u, 2u}) {
        // Change all five counters between passes. The second pass sends the
        // even-tick snapshots used by a quiet dedicated server.
        for (uint32_t i = 0; i < kMaxPlayers; ++i) {
            const uint32_t n = 100 * stride + i;
            tactical.hud.stats[i] = {n, n + 1, n + 2, n + 3, 70000 + n};
        }
        for (size_t frame = 0; frame < kMaxPlayers / 2; ++frame, tick += stride) {
            tactical.base.server_tick = tick;
            const auto now = uint64_t(tick) * 16667;
            CHECK(peer.SendSnapshot(server, 1, tactical.base, now, &tactical));
            game.Poll(client, now);
            CHECK(game.Tactical() && game.Tactical()->base.server_tick == tick);
        }
        for (size_t i = 0; i < kMaxPlayers; ++i) {
            const auto& row = game.Tactical()->hud.stats[i];
            // 故意把建筑计数设到 65535 以上。本机专用数据保留完整精度，其他槽从压缩行恢复，超过 16 位的数应停在上限。
            const auto& expected = tactical.hud.stats[i];
            CHECK(row.kills == expected.kills && row.deaths == expected.deaths &&
                  row.headshots == expected.headshots && row.captures == expected.captures &&
                  row.buildings_broken == (i == game.Slot() ? expected.buildings_broken : UINT16_MAX));
        }
    }
}

// 两名玩家明确指定同一阵营和小队。第一人接管据点内的队员后，该队员占点应计入真人名下。
void CheckSquadStats() {
    const auto map = room::ReadBytes(SESSION_TEST_MAP);
    GameAuthority::Roster roster{};
    roster[0] = {11, 101, 0, 0, 7, 2, 3};
    roster[1] = {12, 102, 1, 0, 7, 1, 4};
    const sim::MatchRuleset rules{.starting_tickets = 2000, .squad_size = 4};
    auto authority = std::make_unique<GameAuthority>(3, map, std::span<const std::byte>{}, roster, rules, true);
    const auto handshake = authority->Handshake();
    WeakNetLoopback fabric;
    WeakNetLoopbackBackend server(fabric, handshake);
    WeakNetLoopbackBackend a(fabric, ClientHandshake{101, handshake.map_crc64});
    WeakNetLoopbackBackend b(fabric, ClientHandshake{102, handshake.map_crc64});
    GameClientSession first(handshake.map_crc64), second(handshake.map_crc64);
    Connect(first, a, server, 0);
    Connect(second, b, server, 0);
    CHECK(first.Connected() && second.Connected());
    for (unsigned tick = 1; tick <= 64; ++tick) {
        const auto now = uint64_t(tick) * 16667;
        SimInputCmd input{};
        input.client_tick = tick;
        input.button_mask = tick == 3 ? SIM_BTN_SQUAD_SWAP : 0;
        CHECK(first.SendInput(a, input, now));
        input.button_mask = 0;
        CHECK(second.SendInput(b, input, now));
        authority->Frame(server, now);
        first.Poll(a, now);
        second.Poll(b, now);
        if (tick == 2) {
            CHECK(first.Tactical() && second.Tactical());
            CHECK(first.Tactical()->hud.squad_alive == 4 && second.Tactical()->hud.squad_alive == 4);
            CHECK(first.Tactical()->hud.tickets[0] == 2000);
        }
    }
    const auto slot = first.Tactical()->hud.local_slot_id;
    CHECK(slot >= 61 && slot < kMaxPlayers && second.Tactical()->hud.local_slot_id == 1);
    CHECK(authority->Hud().stats[0].captures == 0 && authority->Hud().stats[slot].captures == 1);
    CHECK(authority->HumanStats(0).captures == 1 && authority->HumanStats(1).captures == 0);
}

// 大小写混合的主机名不能靠硬编码匹配。系统未启用 IPv6 时只验证 IPv4。
void CheckHost(const char* address, const char* name) {
    NativeUdpBackend server({address, 0}, ServerHandshake{kGameConnectToken, 123, {}});
    if (!server.IsOpen() && std::string_view(address) == "::1") return;
    CHECK(server.IsOpen());
    UdpClientLink link(name, server.LocalPort(), kGameConnectToken, 123);
    CHECK(link.IsOpen());
    auto hooks = link.Hooks();
    SimClientNetFrame frame{};
    for (unsigned i = 0; i < 5000 && link.Status() != SIM_NET_CONNECTED; ++i) {
        hooks.poll(hooks.user, &frame);
        server.Poll(i * 1000);
        std::this_thread::yield();
    }
    CHECK(link.Status() == SIM_NET_CONNECTED && link.Slot() == 0);
}

// 改用绑定本机地址的真实 UDP 套接字，推进虚拟时钟触发空闲超时，检查新连接能否重新获得已回收的槽位。
void CheckNativeSlotReuse() {
    ServerHandshake config{kGameConnectToken, 123, {0xfff}};
    NativeUdpBackend server({"127.0.0.1", 0}, config);
    CHECK(server.IsOpen());
    const UdpEndpoint host{"127.0.0.1", server.LocalPort()};
    const ClientHandshake request{kGameConnectToken, config.map_crc64};
    server.SetWeakNetConfig({80});
    server.SetInboundWeakNetConfig({80});
    uint64_t now = 1000;
    {
        NativeUdpBackend first({"127.0.0.1", 0}, host, request);
        NativeUdpBackend second({"127.0.0.1", 0}, host, request);
        GameClientSession a(config.map_crc64), b(config.map_crc64);
        const auto start = now;
        for (unsigned i = 0; i < 2000 && !(a.Connected() && b.Connected()); ++i, now += 1000) {
            a.Poll(first, now);
            b.Poll(second, now);
            server.Poll(now);
            if (now - start < 40000)
                CHECK(server.State(1) != HandshakeState::Connected);
            if (now - start < 80000)
                CHECK(!a.Connected() && !b.Connected());
            std::this_thread::yield();
        }
        CHECK(a.Connected() && b.Connected() && a.Slot() != b.Slot());
        CHECK(a.Slot() + b.Slot() == 1);
    }

    // Drain any already-sent packets before advancing the virtual clock.
    server.Poll(now);
    now += 16000000;
    server.Poll(now);
    CHECK(server.State(1) == HandshakeState::Idle && server.State(2) == HandshakeState::Idle);
    NativeUdpBackend replacement({"127.0.0.1", 0}, host, request);
    GameClientSession c(config.map_crc64);
    for (unsigned i = 0; i < 2000 && !c.Connected(); ++i, now += 1000) {
        c.Poll(replacement, now);
        server.Poll(now);
        std::this_thread::yield();
    }
    CHECK(c.Connected() && c.Slot() == 0);
}
}
// 前一组用进程内弱网验证数据内容，后一组用真实 UDP 验证空闲连接回收；两者覆盖不同层面的会话行为。
int main() {
    CheckSnapshotHistory();
    CheckGameSession();
    CheckOutOfOrderAck();
    CheckFragmentsAndPriority();
    CheckReliableKills(5);
    CheckReliableKills(35);
    CheckScoreboardSweep();
    CheckSquadStats();
    CheckHost("127.0.0.1", "LoCaLhOsT");
    CheckHost("::1", "::1");
    CheckNativeSlotReuse();
    std::puts("CRC rejection, late-join masks, slot assignment, input redundancy, ACK recovery, FX and tracers: PASS");
}
