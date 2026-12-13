#include "gns_transport_backend.hpp"

#if !BF_HAS_SYSTEM_GNS
#include "gns_api_shim.hpp"
#ifdef _WIN32
#include <malloc.h>
#endif
#endif

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <thread>

#if !BF_HAS_SYSTEM_GNS
namespace {
thread_local bool count_allocations = false;
thread_local size_t allocation_count = 0;

// 只有使用 shim 的测试才安装这组分配探针。正常构造阶段计数开关关闭，专门测收发阶段时才记录本线程的额外分配。
void* Allocate(size_t size) {
    allocation_count += count_allocations;
    if (void* memory = std::malloc(size ? size : 1)) {
        return memory;
    }
    throw std::bad_alloc{};
}

// 测试同时截取普通和对齐版 new。按平台的对齐约束申请内存，并与下面的 FreeAligned 配套，使统计也覆盖需要特定地址边界的对象。
void* AllocateAligned(size_t size, std::align_val_t alignment) {
    allocation_count += count_allocations;
    const auto align = static_cast<size_t>(alignment);
    void* memory;
#ifdef _WIN32
    memory = _aligned_malloc(size ? size : 1, align);
#else
    if (posix_memalign(&memory, align, size ? size : 1) != 0) {
        memory = nullptr;
    }
#endif
    if (!memory) {
        throw std::bad_alloc{};
    }
    return memory;
}

// 与对应平台的对齐分配配对，所有带对齐参数的 delete 最终走这里，避免在分配验证中因错误释放而干扰结果。
void FreeAligned(void* memory) noexcept {
#ifdef _WIN32
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}
} // namespace

// 普通对象的 new 也进入测试分配器，使监测范围包含容器或库内部创建的对象。
void* operator new(size_t size) { return Allocate(size); }
// 数组申请按整块内存计数，以便测出每帧新建缓冲区，而不会按数组元素个数重复计数。
void* operator new[](size_t size) { return Allocate(size); }
// 超过普通内存对齐要求的对象走专门的分配器，测试同样要捕获这类申请。
void* operator new(size_t size, std::align_val_t alignment) { return AllocateAligned(size, alignment); }
// 整个数组的起始地址须满足传入的对齐要求，这条路径也纳入测试的分配计数。
void* operator new[](size_t size, std::align_val_t alignment) { return AllocateAligned(size, alignment); }
// 普通对象来自 malloc 路径，析构完成后由这个入口释放其底层存储。
void operator delete(void* memory) noexcept { std::free(memory); }
// 普通数组在元素析构后整块交给 free，与本测试的数组分配方式配对。
void operator delete[](void* memory) noexcept { std::free(memory); }
// 编译器有时把对象大小一并传给 delete；malloc 记录了块大小，这里无需再次使用参数。
void operator delete(void* memory, size_t) noexcept { std::free(memory); }
// 兼容编译器提供数组大小的释放形式，底层仍一次归还整块内存。
void operator delete[](void* memory, size_t) noexcept { std::free(memory); }
// 释放特殊对齐对象时调用与其分配方式匹配的回收函数。
void operator delete(void* memory, std::align_val_t) noexcept { FreeAligned(memory); }
// 处理有额外对齐要求的数组释放，把整块存储交还给配套的对齐分配器。
void operator delete[](void* memory, std::align_val_t) noexcept { FreeAligned(memory); }
// 兼容同时传入对象大小与对齐值的 delete，仍通过对齐释放入口找回原分配块。
void operator delete(void* memory, size_t, std::align_val_t) noexcept { FreeAligned(memory); }
// 编译器若在释放对齐数组时传来大小，也走与其申请路径配对的释放函数。
void operator delete[](void* memory, size_t, std::align_val_t) noexcept { FreeAligned(memory); }
#endif

namespace {
using namespace bf::net;
using Clock = std::chrono::steady_clock;

constexpr char kLoopback[] = "127.0.0.1";
constexpr uint8_t kToken[] = {0x98, 0x01, 0xff, 0x00, 0x42};
constexpr uint64_t kFrameUs = 16'667;

// CHECK 宏把断言表达式文本与行号传进来，第一次失败就打印位置并以失败状态退出，便于定位哪个协议条件不满足。
void Check(bool condition, const char* expr, int line) {
    if (!condition) {
        std::fprintf(stderr, "test_track_c.cpp:%d: %s\n", line, expr);
        std::exit(EXIT_FAILURE);
    }
}
#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

// 测试用的验票器只接受固定长度、固定内容的字节串。它由服务端轮询同步调用，便于将失败归因于握手阶段。
bool VerifyToken(void*, const uint8_t* bytes, size_t size) noexcept {
    return size == sizeof(kToken) && std::memcmp(bytes, kToken, size) == 0;
}

struct TestClock {
    uint64_t now = 0;
#if BF_HAS_SYSTEM_GNS
    Clock::time_point start = Clock::now();
#endif

    // 真实 GNS 自己看实际时间，需要短暂睡眠；内存 shim 则将模拟时钟直接增加相同微秒数。两条路径上层都读取 now 判定超时。
    void Step(uint64_t us = 2'000) {
#if BF_HAS_SYSTEM_GNS
        std::this_thread::sleep_for(std::chrono::microseconds(us));
        now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
#else
        now += us;
        gns_shim::SetTime(now);
#endif
    }
};

template<class Pump, class Predicate>
// 在条件未满足前交替推进时钟和轮询，并设最大等待时间。这样异步连接即使失败也会结束用例，不会一直挂起。
void WaitFor(TestClock& clock, Pump pump, Predicate predicate, uint64_t timeout = 8'000'000) {
    const uint64_t start = clock.now;
    while (!predicate() && clock.now - start < timeout) {
        clock.Step();
        pump();
    }
    CHECK(predicate());
}

// 测试客户端用同一组令牌连接本机监听端口。返回值只表示发起连接，后续要轮询双方才能验证入场结果。
bool Dial(GnsClientBackend& client, uint16_t port) {
    return client.Connect(kLoopback, port, kToken, sizeof(kToken));
}

struct Pair {
    GnsServerBackend server;
    GnsClientBackend client;
    TestClock clock;

    // 先监听一个系统分配的端口，客户端读取该实际端口发起握手，再驱动两端直到验票通过；之后的收发用例可以从同一就绪状态开始。
    Pair() {
        CHECK(server.Listen(kLoopback, 0, &VerifyToken));
        CHECK(server.LocalPort() != 0);
        CHECK(Dial(client, server.LocalPort()));
        Wait([&] { return client.IsConnected() && server.PeerCount() == 1; });
        CHECK(server.IsPeerConnected(0));
    }

    // 用同一时刻依次轮询服务端和客户端，使两个端点都有机会推进连接、验票和消息收取。
    void Pump() { server.Poll(clock.now); client.Poll(clock.now); }

    template<class Predicate>
    // 把测试条件与这对端点的轮询交给带超时的等待函数，避免连接故障时整个测试永久挂起。
    void Wait(Predicate predicate) {
        WaitFor(clock, [&] { Pump(); }, predicate);
    }
};

#if !BF_HAS_SYSTEM_GNS
// 直接使用 shim 的底层连接试验适配器入口。未验票的快速消息不计入业务收包，验票超时关闭；验票成功后也不得把超长消息交给应用。
void CheckRawAdmission(GnsServerBackend& server, TestClock& clock) {
    auto* sockets = SteamNetworkingSockets();
    SteamNetworkingIPAddr address{};
    CHECK(address.ParseString(kLoopback));
    address.m_port = server.LocalPort();
    auto raw = sockets->ConnectByIPAddress(address, 0, nullptr);
    CHECK(raw != k_HSteamNetConnection_Invalid);
    server.Poll(clock.now);
    CHECK(sockets->SendMessageToConnection(raw, kToken, sizeof(kToken),
                                          k_nSteamNetworkingSend_UnreliableNoDelay, nullptr) == k_EResultOK);
    server.Poll(clock.now);
    CHECK(server.PeerCount() == 0);
    CHECK(server.GetStats().rx_packets_total == 0);
    clock.Step(kGnsAdmissionTimeoutUs);
    server.Poll(clock.now);
    CHECK(sockets->SendMessageToConnection(raw, kToken, sizeof(kToken),
                                          k_nSteamNetworkingSend_Reliable, nullptr) == k_EResultNoConnection);
    CHECK(sockets->CloseConnection(raw, 1000, nullptr, false));

    raw = sockets->ConnectByIPAddress(address, 0, nullptr);
    CHECK(raw != k_HSteamNetConnection_Invalid);
    server.Poll(clock.now);
    CHECK(sockets->SendMessageToConnection(raw, kToken, sizeof(kToken),
                                          k_nSteamNetworkingSend_Reliable, nullptr) == k_EResultOK);
    server.Poll(clock.now);
    CHECK(server.IsPeerConnected(0));

    std::array<uint8_t, kMaxPacketBytes + 1> oversize{};
    CHECK(sockets->SendMessageToConnection(raw, oversize.data(), static_cast<uint32_t>(oversize.size()),
                                          k_nSteamNetworkingSend_Reliable, nullptr) == k_EResultOK);
    server.Poll(clock.now);
    CHECK(server.GetStats().rx_packets_total == 0);
    CHECK(gns_shim::SimulateTimeout(raw));
    server.Poll(clock.now);
    CHECK(!server.IsPeerConnected(0));
    CHECK(sockets->CloseConnection(raw, 1000, nullptr, false));
}
#endif

// 沿启动监听、客户端接入、资格确认、连接关闭来读这一组测试，可看清套接字建立与业务层 Ready 的区别。
void Lifecycle() {
    GnsServerBackend server;
    std::array<GnsClientBackend, kMaxPlayers> clients;
    GnsClientBackend spare;
    TestClock clock;
    CHECK(!server.Listen(kLoopback, 0, nullptr));
    CHECK(!server.Listen("bad address", 0, &VerifyToken));
    CHECK(server.Listen(kLoopback, 0, &VerifyToken));
    const auto pump = [&] {
        server.Poll(clock.now);
        for (auto& client : clients) {
            client.Poll(clock.now);
        }
        spare.Poll(clock.now);
    };

    // 空令牌在本地直接拒绝；格式可发送但内容错误的令牌会先发起连接，等服务端验票后才断开。两种失败的观察时机不同。
    const uint8_t wrong_token = 0xff;
    CHECK(!spare.Connect(kLoopback, server.LocalPort(), nullptr, 0));
    CHECK(spare.Connect(kLoopback, server.LocalPort(), &wrong_token, 1));
    CHECK(!spare.Send(kGnsServerPeerId, NetChannel::ReliableOrdered, &wrong_token, 1, clock.now));
    WaitFor(clock, pump, [&] { return !spare.IsConnecting(); });
    CHECK(!spare.IsConnected() && server.PeerCount() == 0);
#if !BF_HAS_SYSTEM_GNS
    CheckRawAdmission(server, clock);
#endif

    for (auto& client : clients) {
        CHECK(Dial(client, server.LocalPort()));
    }
    WaitFor(clock, pump, [&] {
        for (const auto& client : clients) {
            if (!client.IsConnected()) {
                return false;
            }
        }
        return server.PeerCount() == kMaxPlayers;
    });
    // 所有合法客户端都到达 Ready 后，再让备用客户端试连；连接请求可以提交，但最终人数必须保持上限，不能挤掉其中一位玩家。
    CHECK(Dial(spare, server.LocalPort()));
    WaitFor(clock, pump, [&] { return !spare.IsConnecting(); });
    CHECK(!spare.IsConnected() && server.PeerCount() == kMaxPlayers);

    for (size_t index = 0; index < clients.size(); ++index) {
        const auto tag = static_cast<uint8_t>(index);
        CHECK(clients[index].Send(kGnsServerPeerId, NetChannel::ReliableOrdered, &tag, 1, clock.now));
    }
    WaitFor(clock, pump, [&] { return server.GetStats().rx_packets_total == kMaxPlayers; });
    std::array<bool, kMaxPlayers> peer_seen{};
    std::array<bool, kMaxPlayers> tag_seen{};
    ReceivedPacket meta;
    uint8_t byte = 0;
    PeerId reusable = kInvalidPeerId;
    for (size_t index = 0; index < clients.size(); ++index) {
        CHECK(server.PopPacket(meta, &byte, sizeof(byte)));
        CHECK(meta.byte_len == 1 && byte < clients.size() && !tag_seen[byte]);
        CHECK(meta.from_peer < clients.size() && !peer_seen[meta.from_peer]);
        tag_seen[byte] = peer_seen[meta.from_peer] = true;
        if (byte == 0) {
            reusable = meta.from_peer;
        }
    }
    CHECK(reusable != kInvalidPeerId);

    // 先让旧玩家发一条已进服务端收件箱、尚未被读取的消息，再断开并让新人复用其编号。服务端接下来只能取到新人的 0xee，不能把旧消息错认成新人所发。
    const uint8_t stale = 0x11;
    CHECK(clients[0].Send(kGnsServerPeerId, NetChannel::ReliableOrdered, &stale, 1, clock.now));
    WaitFor(clock, pump, [&] { return server.GetStats().rx_packets_total == kMaxPlayers + 1; });
    clients[0].Close();
    WaitFor(clock, pump, [&] { return server.PeerCount() == kMaxPlayers - 1; });
    CHECK(!server.IsPeerConnected(reusable));
    CHECK(Dial(spare, server.LocalPort()));
    WaitFor(clock, pump, [&] { return spare.IsConnected() && server.PeerCount() == kMaxPlayers; });
    const uint8_t fresh = 0xee;
    CHECK(spare.Send(kGnsServerPeerId, NetChannel::ReliableOrdered, &fresh, 1, clock.now));
    WaitFor(clock, pump, [&] { return server.GetStats().rx_packets_total == kMaxPlayers + 2; });
    CHECK(server.PopPacket(meta, &byte, sizeof(byte)) && byte == fresh && meta.from_peer == reusable);
    CHECK(!server.PopPacket(meta, &byte, sizeof(byte)));
    CHECK(server.Disconnect(reusable));
    WaitFor(clock, pump, [&] { return !spare.IsConnected(); });
    server.Close();
    WaitFor(clock, pump, [&] {
        for (const auto& client : clients) {
            if (client.IsConnected()) {
                return false;
            }
        }
        return true;
    });
    // 关闭监听后检查端口和在线人数已清空，再用同一服务端对象重新监听，确认先前的连接资源不会妨碍下一局。
    CHECK(server.LocalPort() == 0 && server.PeerCount() == 0);
    CHECK(server.Listen(kLoopback, 0, &VerifyToken));
    CHECK(Dial(spare, server.LocalPort()));
    WaitFor(clock, pump, [&] { return spare.IsConnected() && server.IsPeerConnected(0); });
}

// 分别发送可靠与快速消息，验证通道、字节和长度。再用 300 条可靠消息压满收件箱，检查分批取出仍保持次序和完整性。
void Channels() {
    Pair pair;
#if !BF_HAS_SYSTEM_GNS
    gns_shim::ResetTrace(1);
#endif
    std::array<uint8_t, kMaxPacketBytes + 1> bytes{};
    bytes.fill(0x43);
    CHECK(!pair.client.Send(0, NetChannel::ReliableOrdered, bytes.data(), bytes.size(), pair.clock.now));
    CHECK(!pair.client.Send(0, NetChannel::UnreliableFast, bytes.data(), bytes.size(), pair.clock.now));
    CHECK(!pair.client.Send(0, NetChannel::UnreliableFast, bytes.data(), 0, pair.clock.now));
    CHECK(!pair.client.Send(0, NetChannel::UnreliableFast, nullptr, 1, pair.clock.now));
    CHECK(!pair.client.Send(0, static_cast<NetChannel>(255), bytes.data(), 1, pair.clock.now));
    CHECK(!pair.client.Send(kInvalidPeerId, NetChannel::ReliableOrdered, bytes.data(), 1, pair.clock.now));
    CHECK(pair.client.Send(0, NetChannel::ReliableOrdered, bytes.data(), kMaxPacketBytes, pair.clock.now));
    CHECK(pair.server.Send(0, NetChannel::UnreliableFast, bytes.data(), 12, pair.clock.now));
    pair.Wait([&] { return pair.server.GetStats().rx_packets_total == 1 && pair.client.GetStats().rx_packets_total == 1; });
    ReceivedPacket meta;
    std::array<uint8_t, kMaxPacketBytes> out{};
    // 缓冲区刻意少给一个字节，读取应失败且保留整条消息；第二次给足空间后才能完整取出，并核对通道、长度和数据。
    CHECK(!pair.server.PopPacket(meta, out.data(), out.size() - 1));
    CHECK(pair.server.PopPacket(meta, out.data(), out.size()));
    CHECK(meta.from_peer == 0 && meta.channel == NetChannel::ReliableOrdered && meta.byte_len == out.size());
    CHECK(std::memcmp(bytes.data(), out.data(), out.size()) == 0);
    CHECK(pair.client.PopPacket(meta, out.data(), out.size()));
    CHECK(meta.from_peer == kGnsServerPeerId && meta.channel == NetChannel::UnreliableFast && meta.byte_len == 12);
    CHECK(std::memcmp(bytes.data(), out.data(), 12) == 0);
    CHECK(pair.client.GetStats().tx_bytes_total == kMaxPacketBytes);
    CHECK(pair.server.GetStats().rx_bytes_total == kMaxPacketBytes);

    // 突发发送 300 条递增序号的可靠消息，数量超过服务端收件箱能一次容纳的 256 条。测试会分批读取，检查序号从零一路连续到最后。
    constexpr uint16_t burst = 300;
    for (uint16_t seq = 0; seq < burst; ++seq) {
        CHECK(pair.client.Send(0, NetChannel::ReliableOrdered, reinterpret_cast<const uint8_t*>(&seq),
                               sizeof(seq), pair.clock.now));
    }
#if !BF_HAS_SYSTEM_GNS
    pair.Pump();
    const auto trace = gns_shim::GetCounters();
    CHECK(trace.reliable_sends == burst + 1u && trace.no_delay_sends == 1);
    CHECK(trace.received == 258 && trace.released == trace.received);
#endif
    uint16_t expected = 0;
    pair.Wait([&] {
        while (pair.server.PopPacket(meta, out.data(), out.size())) {
            uint16_t seq;
            CHECK(meta.channel == NetChannel::ReliableOrdered && meta.byte_len == sizeof(seq));
            std::memcpy(&seq, out.data(), sizeof(seq));
            CHECK(seq == expected++);
        }
        return expected == burst;
    });
}

// 启用模拟丢包，比较可靠消息能否补齐、快速消息能否先到，同时检验把后端设置映射到底层弱网参数的路径。
void WeakNet() {
    Pair pair;
    WeakNetConfig cfg{};
#if !BF_HAS_SYSTEM_GNS
    gns_shim::ResetTrace(cfg.prng_seed);
#endif
    cfg.drop_percent = 10.0f;
    pair.server.SetWeakNetConfig(cfg);
#if !BF_HAS_SYSTEM_GNS
    CHECK(gns_shim::GetFloat(k_ESteamNetworkingConfig_FakePacketLoss_Send) == 10.0f);
    CHECK(gns_shim::GetFloat(k_ESteamNetworkingConfig_FakePacketLoss_Recv) == 10.0f);
#endif
    constexpr uint16_t frames = 240;
    uint16_t reliable = 0;
    size_t fast = 0;
    size_t bypass_frames = 0;
    uint16_t frame = 0;
    std::array<bool, frames> seen_fast{};
    const auto drain = [&] {
        ReceivedPacket meta;
        uint16_t seq;
        bool passed_reliable = false;
        // 同一序号分别走两条通道。可靠消息必须按顺序逐条补齐；快速消息允许缺号，但同一序号不应出现两次。
        while (pair.server.PopPacket(meta, reinterpret_cast<uint8_t*>(&seq), sizeof(seq))) {
            CHECK(meta.byte_len == sizeof(seq) && seq < frames);
            if (meta.channel == NetChannel::ReliableOrdered) {
                CHECK(seq == reliable++);
            } else {
                CHECK(!seen_fast[seq]);
                seen_fast[seq] = true;
                ++fast;
                passed_reliable |= seq >= reliable;
#if !BF_HAS_SYSTEM_GNS
                CHECK(seq + 1 == frame);
#endif
            }
        }
        bypass_frames += passed_reliable;
    };
    for (; frame < frames;) {
        const uint16_t seq = frame++;
        const auto* payload = reinterpret_cast<const uint8_t*>(&seq);
        CHECK(pair.client.Send(0, NetChannel::ReliableOrdered, payload, sizeof(seq), pair.clock.now));
        CHECK(pair.client.Send(0, NetChannel::UnreliableFast, payload, sizeof(seq), pair.clock.now));
        pair.clock.Step(kFrameUs);
        pair.Pump();
        drain();
    }
    // 发送结束后继续轮询，直到可靠通道补齐全部序号。替身还能统计重传和丢弃次数，确认测试确实经历了丢包。
    pair.Wait([&] { drain(); return reliable == frames; });
    CHECK(fast > frames / 2);
#if !BF_HAS_SYSTEM_GNS
    const auto trace = gns_shim::GetCounters();
    CHECK(trace.reliable_sends == frames && trace.no_delay_sends == frames);
    CHECK(trace.reliable_retries > 0 && trace.dropped_attempts > 0 && fast < frames);
    CHECK(trace.released == trace.received && bypass_frames > 0);

    // 再把丢包关闭，改测确定的延迟与乱序。下面分别推进到 69 和 70 毫秒，验证替身在到期边界才交付该消息。
    cfg.drop_percent = 0;
    cfg.rtt_ms = 40;
    cfg.reorder_percent = 100;
    pair.server.SetWeakNetConfig(cfg);
    CHECK(gns_shim::GetFloat(k_ESteamNetworkingConfig_FakePacketLag_Send) == 20.0f);
    CHECK(gns_shim::GetFloat(k_ESteamNetworkingConfig_FakePacketLag_Recv) == 20.0f);
    CHECK(gns_shim::GetFloat(k_ESteamNetworkingConfig_FakePacketReorder_Send) == 100.0f);
    CHECK(gns_shim::GetFloat(k_ESteamNetworkingConfig_FakePacketReorder_Recv) == 100.0f);
    const uint8_t in = 0x77;
    CHECK(pair.client.Send(0, NetChannel::UnreliableFast, &in, 1, pair.clock.now));
    pair.clock.Step(69'000);
    pair.Pump();
    ReceivedPacket meta;
    uint8_t out;
    CHECK(!pair.server.PopPacket(meta, &out, sizeof(out)));
    pair.clock.Step(1'000);
    pair.Pump();
    CHECK(pair.server.PopPacket(meta, &out, sizeof(out)) && out == in);
#endif
    pair.server.SetWeakNetConfig({});
}

// 观察指定测试阶段内的堆分配次数。频繁向系统申请内存会带来延迟波动，因此发送和轮询路径尤其关注这项指标。
void Allocations() {
    Pair pair;
    constexpr size_t iterations = 256;
    const uint8_t in = 0x02;
    uint8_t out;
    ReceivedPacket meta;
    size_t delivered = 0;
#if !BF_HAS_SYSTEM_GNS
    allocation_count = 0;
    count_allocations = true;
    void* probe = ::operator new(1);
    ::operator delete(probe);
    CHECK(allocation_count == 1);
    allocation_count = 0;
#endif
    for (size_t index = 0; index < iterations; ++index) {
        CHECK(pair.client.Send(0, NetChannel::UnreliableFast, &in, 1, pair.clock.now));
        CHECK(pair.server.Send(0, NetChannel::ReliableOrdered, &in, 1, pair.clock.now));
        pair.clock.Step(2'000);
        pair.Pump();
        while (pair.server.PopPacket(meta, &out, sizeof(out))) {
            CHECK(meta.channel == NetChannel::UnreliableFast && out == in);
        }
        while (pair.client.PopPacket(meta, &out, sizeof(out))) {
            CHECK(meta.channel == NetChannel::ReliableOrdered && out == in);
            ++delivered;
        }
    }
    pair.Wait([&] {
        while (pair.client.PopPacket(meta, &out, sizeof(out))) {
            CHECK(meta.channel == NetChannel::ReliableOrdered && out == in);
            ++delivered;
        }
        return delivered == iterations;
    });
#if !BF_HAS_SYSTEM_GNS
    count_allocations = false;
    CHECK(allocation_count == 0);
    CHECK(pair.server.GetStats().rx_packets_total == iterations);
    CHECK(gns_shim::GetCounters().received == gns_shim::GetCounters().released);
#endif
}

} // namespace

// 命令行参数选择生命周期、通道、弱网或分配场景，方便 CTest 将各场景独立运行和定位失败。
int main(int argc, char** argv) {
    struct Scenario { const char* name; void (*run)(); };
    const Scenario scenarios[] = {{"lifecycle", &Lifecycle}, {"channels", &Channels},
                                  {"weaknet", &WeakNet}, {"allocations", &Allocations}};
    if (argc > 2) {
        return EXIT_FAILURE;
    }
    bool ran = false;
    for (const auto& scenario : scenarios) {
        if (argc == 1 || std::strcmp(argv[1], scenario.name) == 0) {
            scenario.run();
            std::printf("PASS %s\n", scenario.name);
            ran = true;
        }
    }
    return ran ? EXIT_SUCCESS : EXIT_FAILURE;
}
