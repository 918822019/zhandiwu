#include "native_udp_backend.hpp"
#include "weaknet_loopback_backend.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <thread>

#ifdef _WIN32
#include <malloc.h>
#endif

namespace {

std::atomic<uint64_t> heap_allocations{0};

// 统计测试进程里通过重载 new 走到此处的普通分配。弱网验收先取计数基线，再看运行期间额外分配多少次。
void* Allocate(size_t size) {
    if (void* ptr = std::malloc(size != 0 ? size : 1)) {
        ++heap_allocations;
        return ptr;
    }
    throw std::bad_alloc();
}

// 为需要特殊对齐的对象选择对应的系统分配器并计数，释放时必须配套使用相应释放函数。测试将它和普通 new 的调用都纳入观察。
void* AllocateAligned(size_t size, std::align_val_t alignment) {
    const size_t align = static_cast<size_t>(alignment);
#ifdef _WIN32
    void* ptr = _aligned_malloc(size != 0 ? size : 1, align);
#else
    void* ptr = nullptr;
    if (posix_memalign(&ptr, align, size != 0 ? size : 1) != 0) {
        ptr = nullptr;
    }
#endif
    if (ptr == nullptr) {
        throw std::bad_alloc();
    }
    ++heap_allocations;
    return ptr;
}

// 与测试的对齐分配函数配套。Windows 使用独立的 _aligned_free，类 Unix 平台可将 posix_memalign 的结果交给 free。
void FreeAligned(void* ptr) {
#ifdef _WIN32
    _aligned_free(ptr);
#else
    std::free(ptr);
#endif
}

} // namespace

// 普通对象的 new 也进入测试分配器，使监测范围包含容器或库内部创建的对象。
void* operator new(size_t size) { return Allocate(size); }
// 数组申请按整块内存计数，以便测出每帧新建缓冲区，而不会按数组元素个数重复计数。
void* operator new[](size_t size) { return Allocate(size); }
// 普通对象来自 malloc 路径，析构完成后由这个入口释放其底层存储。
void operator delete(void* ptr) noexcept { std::free(ptr); }
// 普通数组在元素析构后整块交给 free，与本测试的数组分配方式配对。
void operator delete[](void* ptr) noexcept { std::free(ptr); }
// 编译器有时把对象大小一并传给 delete；malloc 记录了块大小，这里无需再次使用参数。
void operator delete(void* ptr, size_t) noexcept { std::free(ptr); }
// 兼容编译器提供数组大小的释放形式，底层仍一次归还整块内存。
void operator delete[](void* ptr, size_t) noexcept { std::free(ptr); }

// 超过普通内存对齐要求的对象走专门的分配器，测试同样要捕获这类申请。
void* operator new(size_t size, std::align_val_t align) { return AllocateAligned(size, align); }
// 整个数组的起始地址须满足传入的对齐要求，这条路径也纳入测试的分配计数。
void* operator new[](size_t size, std::align_val_t align) { return AllocateAligned(size, align); }
// 释放特殊对齐对象时调用与其分配方式匹配的回收函数。
void operator delete(void* ptr, std::align_val_t) noexcept { FreeAligned(ptr); }
// 处理有额外对齐要求的数组释放，把整块存储交还给配套的对齐分配器。
void operator delete[](void* ptr, std::align_val_t) noexcept { FreeAligned(ptr); }
// 兼容同时传入对象大小与对齐值的 delete，仍通过对齐释放入口找回原分配块。
void operator delete(void* ptr, size_t, std::align_val_t) noexcept { FreeAligned(ptr); }
// 编译器若在释放对齐数组时传来大小，也走与其申请路径配对的释放函数。
void operator delete[](void* ptr, size_t, std::align_val_t) noexcept { FreeAligned(ptr); }

// 测试也监测 nothrow 形式的申请。分配失败时把异常转为空指针，保持调用方期待的行为。
void* operator new(size_t size, const std::nothrow_t&) noexcept {
    try { return Allocate(size); } catch (...) { return nullptr; }
}
// 数组的 nothrow 申请委托给单块版本，因此同一次申请只计一次，失败也只返回空指针。
void* operator new[](size_t size, const std::nothrow_t&) noexcept {
    return ::operator new(size, std::nothrow);
}
// 与 nothrow 普通申请匹配的释放入口，可在对象构造失败后被编译器调用。
void operator delete(void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
// 数组元素构造失败时可走这一配套入口，将 nothrow 取得的普通数组存储归还。
void operator delete[](void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }

// 请求对齐且不抛异常的调用也走测试分配器，超出可用内存时把异常翻译成空指针。
void* operator new(size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    try { return AllocateAligned(size, align); } catch (...) { return nullptr; }
}
// 对齐数组的 nothrow 入口转给同一套对齐分配逻辑，保持单次计数及空指针失败约定。
void* operator new[](size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    return ::operator new(size, align, std::nothrow);
}
// 与 nothrow 对齐对象的申请入口配对，需用专门的对齐释放函数撤销分配。
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { FreeAligned(ptr); }
// 对齐数组的构造若未完成，使用对应的 nothrow 释放入口回收已申请的存储。
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { FreeAligned(ptr); }

namespace {
using namespace bf::net;
using namespace bf::net::track_b;

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
        std::abort(); \
    } \
} while (false)

constexpr auto kReliable = NetChannel::ReliableOrdered;
constexpr auto kFast = NetChannel::UnreliableFast;
constexpr uint64_t kToken = 0x61626364cafef00dULL;
constexpr uint64_t kMap = 0xfedcba9801234567ULL;
constexpr ClientHandshake kClient{kToken, kMap};
constexpr uint64_t kFramesPerSecond = 60;

using Payload = std::array<uint8_t, kMaxPacketBytes>;
using FastPayload = std::array<uint8_t, 9>;

struct ReliablePayload {
    std::array<uint8_t, 1 + kMaxBuildings * sizeof(uint64_t)> bytes;
    size_t size;
};

// 用测试定义的帧率把第几帧换算成整数微秒，可以在循环里构造收发时间而无需实际休眠。
uint64_t FrameTime(uint64_t frame) { return frame * 1'000'000 / kFramesPerSecond; }

// 测试用的读写器只处理指定字节数的小端整数，可手动构造握手与消息，不必借助被测会话本身生成期望字节。
uint64_t ReadLE(const uint8_t* bytes, size_t size) {
    uint64_t value = 0;
    for (size_t i = 0; i < size; ++i) {
        value |= uint64_t{bytes[i]} << (8 * i);
    }
    return value;
}

// 写入测试包头指定长度的低位字节，顺序与正式协议一致，例如手工构造 16 位序号时只写两字节。
void WriteLE(uint8_t* bytes, size_t size, uint64_t value) {
    for (size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<uint8_t>(value >> (8 * i));
    }
}

// 将协议消息类型转成包里的单字节值，供测试直接核对收到的首字节。
uint8_t Type(WireMsgType type) { return static_cast<uint8_t>(type); }

// 为每栋建筑准备不同的测试位图。客户端成功握手后逐栋核对，就能发现位图次序错位或高低字节倒置。
ServerHandshake ServerConfig() {
    ServerHandshake server{kToken, kMap};
    for (size_t i = 0; i < kMaxBuildings; ++i) {
        server.building_alive_masks[i] = 0xa9f71234bc408000ULL ^ (uint64_t{1} << (i * 4));
    }
    return server;
}

// 用 index 生成可复算的可靠消息。偶数号是短事件，奇数号是较长的建筑同步；收件方可用期望序号生成相同字节对照。
ReliablePayload ReliableEvent(uint32_t index) {
    ReliablePayload event{};
    auto& bytes = event.bytes;
    if ((index & 1u) == 0) {
        const NetKillEvent kill{index, 7, 15, 1, 0};
        event.size = 9;
        bytes[0] = Type(WireMsgType::KillFeedEvent);
        WriteLE(bytes.data() + 1, 4, kill.server_tick);
        bytes[5] = kill.killer_slot;
        bytes[6] = kill.victim_slot;
        bytes[7] = kill.hit_zone;
        bytes[8] = kill.weapon_type;
    } else {
        event.size = bytes.size();
        bytes[0] = Type(WireMsgType::FullBuildingSync);
        auto masks = ServerConfig().building_alive_masks;
        masks[index % masks.size()] ^= uint64_t{index} << 16;
        for (size_t i = 0; i < masks.size(); ++i) {
            WriteLE(bytes.data() + 1 + i * sizeof(uint64_t), sizeof(uint64_t), masks[i]);
        }
    }
    return event;
}

// 快速包只装类型和测试步号。收件方允许序号跳过，但不应再次看到先前已经越过的旧状态。
FastPayload FastEvent(WireMsgType type, uint32_t index) {
    FastPayload bytes{};
    bytes[0] = Type(type);
    WriteLE(bytes.data() + 1, 8, index);
    return bytes;
}

// 接纳通知应先返回客户端编号，再返回完整的 16 栋建筑掩码，两者均来自服务器的可靠通道，之后不应再有额外握手包。
void CheckAccept(ITransportBackend& client, PeerId assigned, const ServerHandshake& expected) {
    ReceivedPacket meta;
    Payload data;
    CHECK(client.PopPacket(meta, data.data(), data.size()));
    CHECK(meta.from_peer == kServerPeerId && meta.channel == kReliable && meta.byte_len == 3);
    CHECK(data[0] == Type(WireMsgType::HandshakeAccept));
    CHECK(ReadLE(data.data() + 1, 2) == assigned);
    CHECK(client.PopPacket(meta, data.data(), data.size()));
    CHECK(meta.from_peer == kServerPeerId && meta.channel == kReliable &&
          meta.byte_len == 1 + 8 * kMaxBuildings);
    CHECK(data[0] == Type(WireMsgType::FullBuildingSync));
    for (size_t i = 0; i < kMaxBuildings; ++i) {
        CHECK(ReadLE(data.data() + 1 + i * 8, 8) == expected.building_alive_masks[i]);
    }
    CHECK(!client.PopPacket(meta, data.data(), data.size()));
}

// 客户端应收到带原因的拒绝，并且不会误收接纳或建筑初始化。错误令牌与地图校验不一致在测试里分别核对。
void CheckReject(ITransportBackend& client, HandshakeRejectReason reason) {
    ReceivedPacket meta;
    Payload data;
    CHECK(client.PopPacket(meta, data.data(), data.size()));
    CHECK(meta.from_peer == kServerPeerId && meta.channel == kReliable && meta.byte_len == 2);
    CHECK(data[0] == Type(WireMsgType::HandshakeReject));
    CHECK(data[1] == static_cast<uint8_t>(reason));
    CHECK(!client.PopPacket(meta, data.data(), data.size()));
}

// 分别模拟令牌、地图都符合要求，以及两类条件各自不符合的连接，验证入场状态、拒绝原因和客户端实际拿到的通知。
void TestHandshake() {
    const auto config = ServerConfig();
    WeakNetLoopback fabric;
    WeakNetLoopbackBackend server(fabric, config);
    WeakNetLoopbackBackend good(fabric, kClient);
    WeakNetLoopbackBackend bad_map(fabric, ClientHandshake{kToken, kMap ^ 1});
    WeakNetLoopbackBackend bad_token(fabric, ClientHandshake{kToken ^ 1, kMap});

    CHECK(!good.Send(0, kReliable, nullptr, 0, 0));
    CHECK(!bad_map.Send(0, kFast, nullptr, 0, 0));
    good.Poll(0);
    bad_map.Poll(0);
    bad_token.Poll(0);
    server.Poll(0);
    CHECK(server.GetStats().tx_packets_total == 4);
    good.Poll(0);
    bad_map.Poll(0);
    bad_token.Poll(0);
    CHECK(good.State() == HandshakeState::Connected);
    CHECK(server.State(good.AssignedPeer()) == HandshakeState::Connected);
    CheckAccept(good, good.AssignedPeer(), config);
    CHECK(bad_map.State() == HandshakeState::Rejected);
    CHECK(bad_token.State() == HandshakeState::Rejected);
    CheckReject(bad_map, HandshakeRejectReason::MapMismatch);
    CheckReject(bad_token, HandshakeRejectReason::InvalidToken);
    CHECK(!bad_map.Send(0, kReliable, nullptr, 0, 0));
    CHECK(!bad_token.Send(0, kFast, nullptr, 0, 0));
    server.Poll(0);
    CHECK(server.State(2) == HandshakeState::Idle && server.State(3) == HandshakeState::Idle);
    CHECK(server.GetStats().tx_kbps_rolling > 0 && server.GetStats().rx_kbps_rolling > 0);
    server.Poll(999'000);
    CHECK(server.GetStats().tx_kbps_rolling > 0);
    server.Poll(1'000'000);
    CHECK(server.GetStats().tx_kbps_rolling == 0 && server.GetStats().rx_kbps_rolling == 0);
    CHECK(server.GetStats().tx_packets_total == 4);
    std::puts("Handshake: accepted with 16 masks; map/token each rejected on the first server poll.");
}

// 回环端点销毁时会立即通知对端断开。检查释放前拒绝第二次登录，释放后能凭同一张票回到原位。
void TestRosterReconnect() {
    auto config = ServerConfig();
    config.roster_only = true;
    config.slot_tokens[0] = kToken;
    WeakNetLoopback fabric;
    WeakNetLoopbackBackend server(fabric, config);
    const auto enter = [&](WeakNetLoopbackBackend& client, uint64_t now) {
        client.Poll(now);
        server.Poll(now);
        client.Poll(now);
        server.Poll(now);
    };
    {
        WeakNetLoopbackBackend player(fabric, kClient);
        enter(player, 0);
        CheckAccept(player, 1, config);
        WeakNetLoopbackBackend duplicate(fabric, kClient);
        enter(duplicate, 1);
        CHECK(duplicate.State() == HandshakeState::Rejected);
        CheckReject(duplicate, HandshakeRejectReason::InvalidToken);
        CHECK(server.State(1) == HandshakeState::Connected);
    }
    CHECK(server.State(1) == HandshakeState::Idle);
    WeakNetLoopbackBackend reconnected(fabric, kClient);
    enter(reconnected, 2);
    CheckAccept(reconnected, 1, config);
}

// 为同一台内存服务器建立多个独立端点直到 64 个槽位用满，验证每端仍能向服务器发送数据。
void TestCapacity() {
    const auto config = ServerConfig();
    WeakNetLoopback fabric;
    WeakNetLoopbackBackend server(fabric, config);
    WeakNetLoopbackBackend extra_server(fabric, config);
    CHECK(!extra_server.IsOpen());
    std::array<std::unique_ptr<WeakNetLoopbackBackend>, kMaxPlayers> clients;
    for (auto& client : clients) {
        client = std::make_unique<WeakNetLoopbackBackend>(fabric, kClient);
        CHECK(client->IsOpen());
        client->Poll(0);
    }
    WeakNetLoopbackBackend extra(fabric, kClient);
    CHECK(!extra.IsOpen());
    server.Poll(0);
    for (size_t i = 0; i < clients.size(); ++i) {
        auto& client = *clients[i];
        client.Poll(0);
        CHECK(client.State() == HandshakeState::Connected && client.AssignedPeer() == i + 1);
        CheckAccept(client, client.AssignedPeer(), config);
        const auto payload = FastEvent(WireMsgType::InputCmdBundle, static_cast<uint32_t>(i));
        CHECK(client.Send(0, kFast, payload.data(), payload.size(), 0));
    }
    server.Poll(0);
    for (size_t i = 0; i < clients.size(); ++i) {
        ReceivedPacket meta;
        Payload data;
        CHECK(server.PopPacket(meta, data.data(), data.size()));
        CHECK(meta.from_peer == i + 1 && meta.channel == kFast && meta.byte_len == FastPayload{}.size());
        CHECK(ReadLE(data.data() + 1, 8) == i);
    }
    std::puts("Capacity: all 64 clients connected and sent to one server.");
}

class Probe final : public SessionIo {
public:
    // 这个测试探针总是假定底层发包成功，便于单独检验会话如何处理人为送入的帧。
    bool Emit(PeerId, const uint8_t*, size_t, uint64_t) override { return true; }

    // 测试探针按实际交付顺序记录通道和单字节内容，让下面的断言能区分“已经到达但在等前序包”和“已交到应用”。
    bool Deliver(PeerId, NetChannel channel, const uint8_t* bytes, size_t size) override {
        CHECK(size == 1 && count < seen.size());
        seen[count++] = {channel, bytes[0]};
        return true;
    }

    // 把测试探针自己的计数器借给会话，断言可直接观察乱序、重传等分支的计数变化。
    ChannelStats& Counters() override { return counters; }

    struct Delivery { NetChannel channel; uint8_t value; };
    std::array<Delivery, 5> seen;
    size_t count = 0;
    ChannelStats counters;
};

// 检查一个通道的序号跳跃或回绕不会改变另一通道的接收顺序。此处直接驱动会话，因此可以精确构造收包顺序。
void TestIndependentSequences() {
    auto session = std::make_unique<DualChannelSession>();
    const auto config = ServerConfig();
    Probe io;
    std::array<uint8_t, 16> request{};
    WriteLE(request.data(), 8, kToken);
    WriteLE(request.data() + 8, 8, kMap);
    session->StartServer(1, 33, config);
    session->Receive({kReliable, FrameKind::Request, 33, 0, 0, 0, false, request.data(),
                      request.size()}, 0, io);
    CHECK(session->State() == HandshakeState::Connected);

    const auto receive = [&](NetChannel channel, uint16_t seq, uint8_t byte) {
        session->Receive({channel, FrameKind::Data, 33, seq, 0, 0, false, &byte, 1}, 0, io);
    };
    receive(kReliable, 2, 12);
    CHECK(io.count == 0);
    receive(kFast, 65534, 1);
    CHECK(io.count == 1);
    receive(kFast, 65535, 2);
    CHECK(io.count == 2);
    receive(kFast, 0, 3);
    CHECK(io.count == 3);
    receive(kFast, 0, 0);
    receive(kFast, 65535, 0);
    receive(kFast, 32768, 0);
    CHECK(io.count == 3 && io.counters.fast_stale_packets == 3);
    receive(kReliable, 1, 11);
    CHECK(io.count == 5);
    for (size_t i = 0; i < 3; ++i) {
        CHECK(io.seen[i].channel == kFast && io.seen[i].value == i + 1);
    }
    CHECK(io.seen[3].channel == kReliable && io.seen[3].value == 11);
    CHECK(io.seen[4].channel == kReliable && io.seen[4].value == 12);
    std::puts("Sequence wrap: 65534/65535/0 delivered immediately across an open reliable gap.");
}

// 只观察传输层是否放行分片，不要求它像游戏会话那样完整解码快照。
void TestReorderedSnapshotChunks() {
    struct ChunkProbe final : SessionIo {
        ChannelStats counters;
        ChannelStats& Counters() override { return counters; }
        bool Emit(PeerId, const uint8_t*, size_t, uint64_t) override { return true; }
        bool Deliver(PeerId, NetChannel, const uint8_t*, size_t) override { return true; }
    } io;
    auto session = std::make_unique<DualChannelSession>();
    session->StartClient(33, kClient);
    const uint8_t accept[]{Type(WireMsgType::HandshakeAccept), 1, 0};
    const std::array<uint8_t, 1 + 8 * kMaxBuildings> sync{Type(WireMsgType::FullBuildingSync)};
    session->Receive({kReliable, FrameKind::Accept, 33, 0, 0, 0, true, accept, sizeof(accept)}, 0, io);
    session->Receive({kReliable, FrameKind::BuildingSync, 33, 1, 0, 0, true, sync.data(), sync.size()}, 0, io);
    CHECK(session->State() == HandshakeState::Connected);

    const auto chunk = [&](uint16_t seq, uint32_t tick, uint16_t part) {
        std::array<uint8_t, 4 + 28 + 4> data{};
        WriteLE(data.data(), 2, 28 | (part ? 1u << kSnapshotChunkShift : kSnapshotMore));
        std::memcpy(data.data() + 4, "BF50", 4);
        WriteLE(data.data() + 8, 2, kProtocolVersion);
        data[10] = Type(WireMsgType::DeltaWorldSnapshot);
        WriteLE(data.data() + 11, 4, tick);
        session->Receive({kFast, FrameKind::Data, 33, seq, 0, 0, false, data.data(), data.size()}, 0, io);
    };
    // 序号跨过 65535 回绕到 0，后半片先到。错误步号、重复片和过期片都必须丢弃。
    chunk(0, 100, 1);
    chunk(65535, 99, 0);
    CHECK(io.counters.fast_fresh_packets == 1);
    chunk(65535, 100, 0);
    chunk(65535, 100, 0);
    chunk(0, 100, 1);
    CHECK(io.counters.fast_fresh_packets == 2);
    chunk(2, 101, 1);
    chunk(4, 102, 1);
    chunk(1, 101, 0);
    CHECK(io.counters.fast_fresh_packets == 4 && io.counters.fast_stale_packets == 4);
}

struct StressMetrics {
    uint32_t reliable = 0;
    uint32_t fast = 0;
    uint64_t overlap = 0;
    uint64_t delayed = 0;
    uint64_t signature = 0;
    TransportStats server, client;
    ChannelStats channels;
    uint64_t allocations = 0;
    float active_tx_kbps = 0;
    float active_rx_kbps = 0;
};

// 用同一虚拟时钟发送 200 条可靠事件和 3000 个快速状态。前者要按序全部到达，后者允许丢失，但应在可靠通道有缺口时继续交付。
StressMetrics RunWeakNet() {
    constexpr uint32_t kReliableFrames = 200;
    constexpr uint32_t kFastFrames = 3000;
    const auto config = ServerConfig();
    constexpr WeakNetConfig weak{120.0f, 25.0f, 10.0f, 8.0f, 0xC0FFEE01u};
    WeakNetLoopback fabric;
    WeakNetLoopbackBackend server(fabric, config);
    WeakNetLoopbackBackend client(fabric, kClient);
    client.SetWeakNetConfig(weak);
    server.SetWeakNetConfig(weak);
    StressMetrics metrics;
    const uint64_t baseline = heap_allocations.load();

    uint64_t now = 0;
    // 握手也经过同一组弱网条件，用一毫秒的模拟时间推进双方，给开场请求及其回复重传的机会。五秒后仍未连上属于测试失败。
    for (; client.State() != HandshakeState::Connected && now < 5'000'000; now += 1000) {
        client.Poll(now);
        server.Poll(now);
    }
    CHECK(client.State() == HandshakeState::Connected);
    const PeerId peer = client.AssignedPeer();
    CheckAccept(client, peer, config);

    ReceivedPacket meta;
    Payload data;
    uint32_t last_fast = 0;
    // 可靠事件只发前 200 帧，快速快照持续到 3000 帧，再空跑 120 帧。尾段让在途包完成投递，也能检查流量窗口是否回到零。
    for (uint32_t frame = 0; frame < kFastFrames + 120; ++frame) {
        const uint64_t tick = now + FrameTime(frame);
        if (frame < kReliableFrames) {
            const auto event = ReliableEvent(frame);
            CHECK(server.Send(peer, kReliable, event.bytes.data(), event.size, tick));
        }
        if (frame < kFastFrames) {
            const auto event = FastEvent(WireMsgType::DeltaWorldSnapshot, frame);
            CHECK(server.Send(peer, kFast, event.data(), event.size(), tick));
        }
        server.Poll(tick);
        const auto before = client.GetChannelStats().fast_fresh_packets;
        const bool has_reliable_gap = frame > metrics.reliable + 1 && metrics.reliable < kReliableFrames;
        client.Poll(tick);
        const auto arrived = client.GetChannelStats().fast_fresh_packets - before;
        uint64_t popped_fast = 0;
        while (client.PopPacket(meta, data.data(), data.size())) {
            CHECK(meta.from_peer == 0);
            if (meta.channel == kFast) {
                CHECK(meta.byte_len == FastPayload{}.size());
                CHECK(data[0] == Type(WireMsgType::DeltaWorldSnapshot));
                // 快照序号可以跳过，但不能回到更旧的一帧。下方可靠分支则按下一条预期事件逐字节比较，漏一条或重复一条都会失败。
                const auto index = static_cast<uint32_t>(ReadLE(data.data() + 1, 8));
                CHECK(index < kFastFrames && index <= frame &&
                      (metrics.fast == 0 || index > last_fast));
                last_fast = index;
                ++metrics.fast;
                ++popped_fast;
                metrics.signature = metrics.signature * 1315423911u + index + 1;
            } else {
                CHECK(meta.channel == kReliable && metrics.reliable < kReliableFrames);
                const auto expected = ReliableEvent(metrics.reliable++);
                CHECK(meta.byte_len == expected.size &&
                      std::memcmp(data.data(), expected.bytes.data(), expected.size) == 0);
            }
        }
        CHECK(popped_fast <= arrived);
        metrics.delayed += arrived - popped_fast;
        // 可靠事件尚有缺口时仍能取到快速包，才记作一次跨通道交付。若这段计数为零，测试没有观察到快照能在可靠通道补包期间前进。
        if (has_reliable_gap) {
            metrics.overlap += popped_fast;
        }
        if (frame == 120) {
            metrics.active_tx_kbps = server.GetStats().tx_kbps_rolling;
            metrics.active_rx_kbps = client.GetStats().rx_kbps_rolling;
        }
    }
    metrics.allocations = heap_allocations.load() - baseline;
    metrics.server = server.GetStats();
    metrics.client = client.GetStats();
    metrics.channels = client.GetChannelStats();
    metrics.channels.reliable_retransmissions = server.GetChannelStats().reliable_retransmissions;
    CHECK(metrics.reliable == kReliableFrames);
    CHECK(metrics.fast > 0 && metrics.fast < kFastFrames);
    CHECK(metrics.delayed == 0 && metrics.overlap > 0);
    CHECK(metrics.channels.fast_inbox_evictions == 0 && metrics.channels.fast_stale_packets > 0);
    CHECK(metrics.channels.reliable_retransmissions > 0);
    CHECK(metrics.server.dropped_sim_packets > 0 && metrics.active_tx_kbps > 0 &&
          metrics.active_rx_kbps > 0);
    CHECK(metrics.client.rx_kbps_rolling == 0);
    CHECK(metrics.allocations == 0);
    return metrics;
}

// 以同一配置和种子重复整段弱网试验，对照到包序列的指纹、丢包及重传次数，检查弱网模拟本身能否复现。
void TestWeakNet() {
    const auto a = RunWeakNet();
    const auto b = RunWeakNet();
    CHECK(a.signature == b.signature && a.server.tx_packets_total == b.server.tx_packets_total &&
          a.client.rx_packets_total == b.client.rx_packets_total &&
          a.server.dropped_sim_packets == b.server.dropped_sim_packets &&
          a.channels.reliable_retransmissions == b.channels.reliable_retransmissions &&
          a.channels.fast_stale_packets == b.channels.fast_stale_packets);
    std::printf("Weak net: reliable=%u/200; fast=%u/3000; stale=%llu; same-poll misses=%llu; "
                "fast while reliable pending=%llu; retransmits=%llu; server tx=%llu; "
                "server sim drops=%llu; client rx=%llu; rolling at frame 120: %.3f/%.3f kbps TX/RX; "
                "allocations=%llu. Deterministic replay matched.\n",
                a.reliable, a.fast, static_cast<unsigned long long>(a.channels.fast_stale_packets),
                static_cast<unsigned long long>(a.delayed), static_cast<unsigned long long>(a.overlap),
                static_cast<unsigned long long>(a.channels.reliable_retransmissions),
                static_cast<unsigned long long>(a.server.tx_packets_total),
                static_cast<unsigned long long>(a.server.dropped_sim_packets),
                static_cast<unsigned long long>(a.client.rx_packets_total),
                a.active_tx_kbps, a.active_rx_kbps,
                static_cast<unsigned long long>(a.allocations));
}

// 真实 UDP 无法直接得知对方是否退出。用虚拟时钟推进 15 秒，检查双方都能识别静默，再让新端点重连。
void TestNativeTimeoutAndReconnect() {
    auto config = ServerConfig();
    config.roster_only = true;
    // 给所有座位预留票据，确保拒绝重复登录时不依赖额外的空位。
    for (size_t i = 0; i < kMaxPlayers; ++i) config.slot_tokens[i] = kToken + i;
    const UdpEndpoint local{"127.0.0.1", 0};
    NativeUdpBackend server(local, config);
    CHECK(server.IsOpen());
    const UdpEndpoint remote{"127.0.0.1", server.LocalPort()};
    uint64_t now = 100'000'000;
    const auto enter = [&](NativeUdpBackend& client) {
        CHECK(client.IsOpen());
        for (int i = 0; i < 2000 && client.State() == HandshakeState::Connecting; ++i) {
            now += 1000;
            client.Poll(now);
            server.Poll(now);
            client.Poll(now);
            server.Poll(now);
            std::this_thread::yield();
        }
    };
    NativeUdpBackend owner(local, remote, kClient);
    enter(owner);
    CheckAccept(owner, 1, config);
    NativeUdpBackend duplicate(local, remote, kClient);
    enter(duplicate);
    CheckReject(duplicate, HandshakeRejectReason::InvalidToken);
    CHECK(server.State(1) == HandshakeState::Connected);

    // 开启模拟丢包，传到本机但被模拟网络丢掉的数据报也不能替对端续期。
    owner.SetInboundWeakNetConfig({.drop_percent = 100});
    const auto allocations = heap_allocations.load();
    now += 12'000'000;
    CHECK(server.Send(1, kFast, nullptr, 0, now));
    owner.Poll(now);
    CHECK(owner.State() == HandshakeState::Connected);
    now += 4'000'000;
    owner.Poll(now);
    CHECK(owner.State() == HandshakeState::TimedOut && owner.AssignedPeer() == kInvalidPeerId);
    CHECK(!owner.Send(0, kFast, nullptr, 0, now));
    server.Poll(now);
    CHECK(server.State(1) == HandshakeState::Idle);
    CHECK(heap_allocations.load() == allocations);

    NativeUdpBackend replacement(local, remote, kClient);
    enter(replacement);
    CheckAccept(replacement, 1, config);
    CHECK(server.State(1) == HandshakeState::Connected);
}

// 回环后端的行为还需用操作系统套接字确认。本组用本机 UDP 端点执行握手和消息交换。
void TestNativeUdp() {
    constexpr uint32_t frames = 600;
    const auto config = ServerConfig();
    // 双方都绑定本机地址的 0 号端口，请系统各分一个可用端口。客户端再拨向服务端返回的实际端口，这段收发会经过操作系统 UDP 套接字。
    NativeUdpBackend server({"127.0.0.1", 0}, config);
    CHECK(server.IsOpen() && server.LocalPort() != 0);
    NativeUdpBackend client({"127.0.0.1", 0}, {"127.0.0.1", server.LocalPort()}, kClient);
    CHECK(client.IsOpen() && client.LocalPort() != 0 && client.LocalPort() != server.LocalPort());

    uint64_t now = 0;
    for (uint32_t i = 0; i < 2000 && client.State() != HandshakeState::Connected; ++i) {
        client.Poll(now);
        server.Poll(now);
        client.Poll(now);
        if (client.State() != HandshakeState::Connected) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        now += 1000;
    }
    CHECK(client.State() == HandshakeState::Connected);
    const PeerId peer = client.AssignedPeer();
    CheckAccept(client, peer, config);

    ReceivedPacket meta;
    Payload data;
    const uint64_t baseline = heap_allocations.load();
    uint32_t client_reliable = 0, server_reliable = 0;
    for (uint32_t frame = 0; frame < frames; ++frame) {
        const auto reliable = ReliableEvent(frame);
        const auto input = FastEvent(WireMsgType::InputCmdBundle, frame);
        const auto snapshot = FastEvent(WireMsgType::DeltaWorldSnapshot, frame);
        CHECK(client.Send(0, kReliable, reliable.bytes.data(), reliable.size, now));
        CHECK(server.Send(peer, kReliable, reliable.bytes.data(), reliable.size, now));
        CHECK(client.Send(0, kFast, input.data(), input.size(), now));
        CHECK(server.Send(peer, kFast, snapshot.data(), snapshot.size(), now));

        // 两端共用同一套验包逻辑，但期待的发送者和快速负载不同。每帧输入交给服务端，快照交给客户端；可靠事件另按各自累计次序核对。
        const auto drain = [&](ITransportBackend& backend, PeerId sender, const FastPayload& fast,
                               bool& saw_fast, uint32_t& received_reliable) {
            while (backend.PopPacket(meta, data.data(), data.size())) {
                CHECK(meta.from_peer == sender);
                if (meta.channel == kFast) {
                    CHECK(!saw_fast && meta.byte_len == fast.size() &&
                          std::memcmp(data.data(), fast.data(), fast.size()) == 0);
                    saw_fast = true;
                } else {
                    CHECK(meta.channel == kReliable && received_reliable <= frame);
                    const auto expected = ReliableEvent(received_reliable++);
                    CHECK(meta.byte_len == expected.size &&
                          std::memcmp(data.data(), expected.bytes.data(), expected.size) == 0);
                }
            }
        };

        bool client_fast = false, server_fast = false;
        for (uint32_t poll = 0; poll < 100 &&
             (!client_fast || !server_fast || client_reliable <= frame || server_reliable <= frame);
             ++poll) {
            server.Poll(now);
            client.Poll(now);
            drain(server, peer, input, server_fast, server_reliable);
            drain(client, 0, snapshot, client_fast, client_reliable);
            if (!client_fast || !server_fast || client_reliable <= frame || server_reliable <= frame) {
                std::this_thread::yield();
            }
        }
        // 本用例先等两端都收齐这一帧再进入下一帧，因而能逐帧查出错投、重复或漏交付。这个断言适用于这里的本机条件，普通互联网快照允许丢失。
        CHECK(client_fast && server_fast && client_reliable == frame + 1 && server_reliable == frame + 1);
        now += FrameTime(frame + 1) - FrameTime(frame);
    }
    server.Poll(now);
    client.Poll(now);
    CHECK(!client.PopPacket(meta, data.data(), data.size()));
    CHECK(!server.PopPacket(meta, data.data(), data.size()));
    const auto allocations = heap_allocations.load() - baseline;
    CHECK(allocations == 0);
    CHECK(server.GetChannelStats().fast_fresh_packets == frames);
    CHECK(client.GetChannelStats().fast_fresh_packets == frames);

    // 用真实套接字检查模拟延迟，等待中的输入到期后必须确实发出。
    client.SetWeakNetConfig({120.0f, 0.0f, 0.0f, 0.0f});
    const auto held = FastEvent(WireMsgType::InputCmdBundle, frames);
    CHECK(client.Send(0, kFast, held.data(), held.size(), now));
    // 120 毫秒往返被模拟成单程 60 毫秒。在到期前一微秒仍应无包，到期后通过真实套接字读回同一条输入，分别检验没有提前发出、也没有永久滞留。
    client.Poll(now + 59'999);
    server.Poll(now + 59'999);
    CHECK(!server.PopPacket(meta, data.data(), data.size()));
    client.Poll(now + 60'000);
    for (size_t retries = 0; server.GetChannelStats().fast_fresh_packets == frames && retries < 100;
         ++retries) {
        server.Poll(now + 60'000);
        std::this_thread::yield();
    }
    CHECK(server.PopPacket(meta, data.data(), data.size()));
    CHECK(meta.channel == kFast && meta.byte_len == held.size() &&
          std::memcmp(data.data(), held.data(), held.size()) == 0);

    std::printf("Native UDP: loopback ports %u/%u; %u frames per direction on both channels; "
                "steady-state allocations=%llu; 60 ms one-way shaping verified.\n",
                static_cast<unsigned>(server.LocalPort()), static_cast<unsigned>(client.LocalPort()),
                frames, static_cast<unsigned long long>(allocations));
}

} // namespace

// 同一个测试程序先验证接入容量和两种序列，再比较可重放弱网与真实套接字收发；断言失败会在对应阶段停止。
int main() {
    TestHandshake();
    TestRosterReconnect();
    TestIndependentSequences();
    TestReorderedSnapshotChunks();
    TestCapacity();
    TestWeakNet();
    TestNativeUdp();
    TestNativeTimeoutAndReconnect();
}
