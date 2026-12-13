#include "input_bundle_codec.hpp"
#include "angle_math.hpp"
#include "packet_format.hpp"
#include "snapshot_delta_codec.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <numbers>

namespace {

thread_local bool track_heap = false;
thread_local std::size_t heap_allocations = 0;

// 只有当前线程打开测量开关时才记一次堆分配，准备测试所需的数据不会混入这段统计。
void CountHeap() {
    if (track_heap) {
        ++heap_allocations;
    }
}

// 对齐指针的前一个槽保存最初的 malloc 地址，释放时必须取回它；空指针无需处理。
void ReleaseAligned(void* pointer) {
    if (pointer != nullptr) {
        std::free(static_cast<void**>(pointer)[-1]);
    }
}

} // namespace

// 测试程序替换分配入口，打开计数开关后可发现编码和解码循环中的意外分配。数组形式委托给同一个计数入口，删除仍归还给对应分配器。
void* operator new(std::size_t size) {
    CountHeap();
    if (auto* result = std::malloc(std::max(size, std::size_t{1}))) {
        return result;
    }
    throw std::bad_alloc{};
}

// 数组申请按整块内存计数，以便测出每帧新建缓冲区，而不会按数组元素个数重复计数。
void* operator new[](std::size_t size) { return ::operator new(size); }
// 普通对象来自 malloc 路径，析构完成后由这个入口释放其底层存储。
void operator delete(void* p) noexcept { std::free(p); }
// 普通数组在元素析构后整块交给 free，与本测试的数组分配方式配对。
void operator delete[](void* p) noexcept { std::free(p); }
// 编译器有时把对象大小一并传给 delete；malloc 记录了块大小，这里无需再次使用参数。
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
// 兼容编译器提供数组大小的释放形式，底层仍一次归还整块内存。
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

// 对齐分配多留前缀空间并把原始 malloc 地址存到对齐指针之前，使匹配的 delete 能释放正确地址。溢出或无法对齐时按 new 的约定抛异常。
void* operator new(std::size_t size, std::align_val_t alignment) {
    CountHeap();
    size = std::max(size, std::size_t{1});
    const auto boundary = std::max(std::size_t(alignment), alignof(void*));
    const auto overhead = boundary - 1 + sizeof(void*);
    if (size > std::numeric_limits<std::size_t>::max() - overhead) {
        throw std::bad_alloc{};
    }
    if (void* raw = std::malloc(size + overhead)) {
        void* aligned = static_cast<std::byte*>(raw) + sizeof(void*);
        auto remaining = size + boundary - 1;
        if (std::align(boundary, size, aligned, remaining) != nullptr) {
            static_cast<void**>(aligned)[-1] = raw;
            return aligned;
        }
        std::free(raw);
    }
    throw std::bad_alloc{};
}

// 整个数组的起始地址须满足传入的对齐要求，这条路径也纳入测试的分配计数。
void* operator new[](std::size_t size, std::align_val_t alignment) { return ::operator new(size, alignment); }
// 释放特殊对齐对象时调用与其分配方式匹配的回收函数。
void operator delete(void* p, std::align_val_t) noexcept { ReleaseAligned(p); }
// 处理有额外对齐要求的数组释放，把整块存储交还给配套的对齐分配器。
void operator delete[](void* p, std::align_val_t) noexcept { ReleaseAligned(p); }
// 兼容同时传入对象大小与对齐值的 delete，仍通过对齐释放入口找回原分配块。
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { ReleaseAligned(p); }
// 编译器若在释放对齐数组时传来大小，也走与其申请路径配对的释放函数。
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { ReleaseAligned(p); }

namespace {

using namespace bf::net;

class AllocationCheck {
public:
    // 进入测量作用域时先把本线程次数清零，让两个编码测试不会互相污染统计。
    AllocationCheck() { heap_allocations = 0; track_heap = true; }
    // 离开作用域就关闭计数，随后打印结果或整理数据所做的分配不会计入该用例。
    ~AllocationCheck() { track_heap = false; }
};

// 在终端显示此项用例的通过或失败，并把相同布尔值返回给汇总测试结果的调用者。
bool Report(const char* message, bool pass) {
    std::printf("%s: %s\n", message, pass ? "PASS" : "FAIL");
    return pass;
}

// 测试用槽号构造期望掩码，例如槽 2 对应二进制 100，便于逐位检查快照只更新了哪些玩家。
constexpr std::uint64_t Slot(std::size_t n) { return UINT64_C(1) << n; }
using Datagram = std::array<std::uint8_t, kMaxPacketBytes>;

// 原地推进测试的伪随机状态。给定同一初值就能复现出现问题的字节串，无需操作系统随机源。
std::uint32_t Random(std::uint32_t& state) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

// 逐字段比对输入，包括用于重放的客户端步号、看到的插值帧和按键位。避开结构体填充字节，保证比较的是协议里的有效字段。
bool SameInput(const NetInputCmd& a, const NetInputCmd& b) {
    return a.client_tick == b.client_tick && a.view_interp_tick == b.view_interp_tick &&
           a.yaw_q16 == b.yaw_q16 && a.pitch_q16 == b.pitch_q16 &&
           a.move_forward_q7 == b.move_forward_q7 && a.move_right_q7 == b.move_right_q7 &&
           a.view_interp_alpha_q8 == b.view_interp_alpha_q8 && a.reserved_pad == b.reserved_pad &&
           a.button_mask == b.button_mask;
}

// 测试按 slot_id 查找玩家而非直接用数组下标。源快照可故意乱序，未出现该槽时返回空，便于检查删除和新增。
const NetPlayerSnap* Find(const NetWorldSnap& snapshot, std::size_t slot) {
    for (std::size_t i = 0; i < snapshot.player_count; ++i) {
        if (snapshot.players[i].slot_id == slot) {
            return &snapshot.players[i];
        }
    }
    return nullptr;
}

// 整数状态必须精确一致。exact 模式比较浮点位型，量化模式则允许约半个位置或速度量化刻度的误差，两种判定对应不同编码路线。
bool ComparePlayer(const NetPlayerSnap* a, const NetPlayerSnap* b, bool exact) {
    if (a == nullptr || b == nullptr) {
        return a == b;
    }
    if (a->slot_id != b->slot_id || a->active != b->active || a->stance != b->stance ||
        a->ground_status != b->ground_status || a->health != b->health || a->anim_id != b->anim_id ||
        a->anim_frame != b->anim_frame || a->yaw_q16 != b->yaw_q16 || a->pitch_q16 != b->pitch_q16) {
        return false;
    }
    for (std::size_t i = 0; i < 3; ++i) {
        if (exact) {
            if (std::bit_cast<std::uint32_t>(a->pos[i]) != std::bit_cast<std::uint32_t>(b->pos[i]) ||
                std::bit_cast<std::uint32_t>(a->vel[i]) != std::bit_cast<std::uint32_t>(b->vel[i])) {
                return false;
            }
        } else if (std::abs(double(a->pos[i]) - b->pos[i]) > 0.00052 ||
                   std::abs(double(a->vel[i]) - b->vel[i]) > 0.00502) {
            return false;
        }
    }
    return true;
}

// 先比较整帧标识、人数和建筑状态，再按槽位逐人检查。这样数组排列不同的两份逻辑世界也能正确对照。
bool SameSnapshot(const NetWorldSnap& a, const NetWorldSnap& b, bool exact) {
    if (a.server_tick != b.server_tick || a.ack_client_tick != b.ack_client_tick ||
        a.player_count != b.player_count || a.building_count != b.building_count ||
        !std::equal(a.building_alive_masks, a.building_alive_masks + a.building_count, b.building_alive_masks)) {
        return false;
    }
    for (std::size_t slot = 0; slot < kMaxPlayers; ++slot) {
        if (!ComparePlayer(Find(a, slot), Find(b, slot), exact)) {
            return false;
        }
    }
    return true;
}

// 考查单字段跨字节、负数、量化、对齐和边界条件。尤其要验证读写越界后，后续操作不会当成成功。
bool CheckBitstream() {
    std::array<std::uint8_t, 35> storage{};
    storage.fill(0xcc);
    const std::array<std::uint8_t, 4> payload{0x00, 0x80, 0xfe, 0xff};
    const std::array<float, 4> quantized{-50.0f, 9.75f, 10.0f, 1.337f};
    bool ok = true;
    BitWriter writer(storage.data() + 1, storage.size() - 2);
    ok &= writer.WriteBits(5, 3) && writer.WriteBits(0xe1, 8) &&
          writer.WriteBits(UINT64_C(0xfedcba9876543210), 64) &&
          writer.WriteSignedBits(INT64_MIN, 64) && writer.WriteSignedBits(-4095, 13) &&
          writer.WriteBool(true) && writer.WriteBool(false) &&
          writer.WriteQuantizedFloat(quantized[0], -10, 10, 8) &&
          writer.WriteQuantizedFloat(quantized[1], -10, 10, 12) &&
          writer.WriteQuantizedFloat(quantized[2], -10, 10, 64);
    // 前后两个 0xcc 是缓冲区边界的哨兵，首个实际字节 0x0d 还检验了位的排列顺序。只做同一套编码器与解码器的往返可能漏掉双方共同写错位序的情况。
    ok &= storage.front() == 0xcc && storage.back() == 0xcc && storage[1] == 0x0d;
    BitReader reader(storage.data() + 1, writer.BytesWritten());
    ok &= reader.ReadBits(3) == 5 && reader.ReadBits(8) == 0xe1 &&
          reader.ReadBits(64) == UINT64_C(0xfedcba9876543210) &&
          reader.ReadSignedBits(64) == INT64_MIN && reader.ReadSignedBits(13) == -4095 &&
          reader.ReadBool() && !reader.ReadBool() &&
          reader.ReadQuantizedFloat(-10, 10, 8) == -10.0f &&
          std::abs(reader.ReadQuantizedFloat(-10, 10, 12) - 9.75f) < 0.0025f &&
          reader.ReadQuantizedFloat(-10, 10, 64) == 10.0f &&
          reader.AlignToByte() && reader.BitsRemaining() == 0;
    // 到达末尾后再读一位，检查错误会持续到后续读取；此时取出的零值不能作为有效协议字段使用。
    ok &= reader.ReadBits(1) == 0 && reader.Overflow() && reader.ReadSignedBits(13) == 0 &&
          reader.ReadQuantizedFloat(-1, 1, 5) == 0.0f && !reader.AlignToByte();
    std::array<std::uint8_t, 16> bytes{};
    BitWriter byte_writer(bytes.data(), bytes.size());
    ok &= byte_writer.WriteBool(true) && byte_writer.AlignToByte() &&
          byte_writer.WriteBytes(payload.data(), payload.size());
    BitReader byte_reader(bytes.data(), byte_writer.BytesWritten());
    std::array<std::uint8_t, 4> output{};
    ok &= byte_reader.ReadBool() && byte_reader.AlignToByte() &&
          byte_reader.ReadBytes(output.data(), output.size()) && output == payload &&
          !byte_reader.ReadBytes(output.data(), 1) && output == payload;
    BitWriter quant_writer(bytes.data(), bytes.size());
    ok &= quant_writer.WriteQuantizedFloat(quantized[3], -3, 3, 64);
    BitReader quant_reader(bytes.data(), quant_writer.BytesWritten());
    ok &= quant_reader.ReadQuantizedFloat(-3, 3, 64) == quantized[3];
    BitReader empty(nullptr, 0);
    BitReader invalid(bytes.data(), bytes.size());
    // 可写容量只有一字节时故意要求写九位，期望写游标仍停在零，也不能靠接着写一个布尔值把失败掩盖。
    BitWriter small(bytes.data(), 1);
    ok &= empty.ReadBits(64) == 0 && empty.Overflow() &&
          invalid.ReadSignedBits(0) == 0 && invalid.Overflow() && invalid.ReadBits(1) == 0 &&
          !small.WriteBits(0xff, 9) && small.Overflow() && small.BitsWritten() == 0 && !small.WriteBool(true);
    return Report("Bitstream 64-bit, signed, quantized values and sticky bounds", ok);
}

// 对同一组输入执行编码、解码再逐字段比对，可结合 input_bundle_codec.cpp 查看哪些字段被压缩，以及何时应拒绝包。
bool CheckInput() {
    const InputBundle commands{
        .last_recv_server_tick = UINT32_MAX - 2, .count = 3,
        .commands = {{
            {.client_tick = 0, .view_interp_tick = 17, .yaw_q16 = 65535, .pitch_q16 = 16,
             .move_forward_q7 = -127, .move_right_q7 = 10, .view_interp_alpha_q8 = 12,
             .reserved_pad = 0, .button_mask = 31},
            {.client_tick = UINT32_MAX, .view_interp_tick = 17, .yaw_q16 = 65534, .pitch_q16 = 16,
             .move_forward_q7 = -127, .move_right_q7 = 10, .view_interp_alpha_q8 = 12,
             .reserved_pad = 0, .button_mask = 31},
            {.client_tick = UINT32_MAX - 1, .view_interp_tick = 16, .yaw_q16 = 65534, .pitch_q16 = 16,
             .move_forward_q7 = -127, .move_right_q7 = 10, .view_interp_alpha_q8 = 12,
             .reserved_pad = 0, .button_mask = 0}
        }}
    };
    Datagram bytes{};
    InputBundle decoded{};
    const auto size = EncodeInputBundle(commands, bytes);
    const auto packet = std::span(bytes).first(size);
    bool ok = size != 0 && DecodeInputBundle(packet, decoded) && decoded.count == 3 &&
              decoded.last_recv_server_tick == commands.last_recv_server_tick &&
              bytes[0] == 'B' && bytes[1] == 'F' && bytes[2] == '5' && bytes[3] == '0';
    for (std::size_t i = 0; i < commands.count; ++i) {
        ok &= SameInput(decoded.commands[i], commands.commands[i]);
    }
    ok &= size < 7 + 4 + 4 + 1 + 3 * 13 + 4;
    for (std::size_t length = 0; length < size; ++length) {
        ok &= !DecodeInputBundle(packet.first(length), decoded) &&
              decoded.last_recv_server_tick == commands.last_recv_server_tick;
    }
    auto invalid = commands;
    invalid.commands[1].client_tick -= 2;
    ok &= EncodeInputBundle(invalid, bytes) == 0 && EncodeInputBundle(commands, packet.first(16)) == 0;
    return Report("Input wraparound, redundancy, transactional rejection", ok);
}

// 构造一名有固定槽号及位置的有效玩家，其他字段按测试基准设置。各用例只改一个因素，便于判断何种变化导致包内容改变。
NetPlayerSnap Player(std::size_t slot, float x, float z) {
    NetPlayerSnap p{};
    p.slot_id = std::uint8_t(slot);
    p.active = 1;
    p.health = 100;
    p.pos[0] = x;
    p.pos[2] = z;
    return p;
}

// 对照有基准和无基准的快照，逐项触发玩家移除、离开兴趣范围、开火、建筑变化及大位移等条件，检查哪些槽被选进包、接收端怎样还原。
bool CheckSnapshotCases() {
    NetWorldSnap baseline{};
    baseline.server_tick = 123;
    baseline.player_count = 7;
    baseline.players[0] = Player(0, 0, 0);
    baseline.players[1] = Player(1, 20, 0);
    baseline.players[2] = Player(2, 0, 100);
    baseline.players[3] = Player(3, -110, 0);
    baseline.players[4] = Player(4, 110, -20);
    baseline.players[5] = Player(6, 0, -110);
    baseline.players[6] = Player(7, 0, -90);
    baseline.building_count = 2;
    baseline.building_alive_masks[0] = 123;
    baseline.building_alive_masks[1] = UINT64_MAX;
    auto current = baseline;
    current.server_tick = 124;
    --current.player_count; // 槽位 7 离场。
    current.players[1].pos[1] = 0.001416f;
    current.players[2].pos[2] += 4.125f; // 超出毫米差范围，保留 float。
    current.players[3].pos[0] += 1.0f;   // 远处且不是该槽的轮询帧。
    current.players[5].health = 0;      // 同为低优先圈，死亡立即同步。
    current.building_alive_masks[1] = 0;
    SnapshotDeltaInfo sent{}, got{};
    Datagram bytes{};
    const auto count = EncodeSnapshotDelta(&baseline, current, {.fired_slot_mask = Slot(4)}, bytes, sent);
    NetWorldSnap decoded{};
    const auto packet = std::span(bytes).first(count);
    SnapshotDeltaHeader inspected{};
    bool ok = count != 0 && InspectSnapshotDelta(packet, inspected) &&
              inspected.delta.baseline_server_tick == 123 && inspected.server_tick == 124 &&
              !DecodeSnapshotDelta(packet, nullptr, decoded, got) &&
              DecodeSnapshotDelta(packet, &baseline, decoded, got);
    // 同时检查预计算的历史。轮空、离场、开火以及位置量化都必须与独立解码结果逐位相同。
    SnapshotDeltaBatch batch;
    SnapshotDeltaInfo batched{};
    Datagram second{};
    ok &= batch.Prepare(&baseline, current, {.fired_slot_mask = Slot(4)}) &&
          batch.Next(second, batched) == count && std::equal(packet.begin(), packet.end(), second.begin()) &&
          SameSnapshot(decoded, batch.Reconstructed(), true);
    const auto expected = Slot(1) | Slot(2) | Slot(4) | Slot(6) | Slot(7);
    ok &= got.updated_slot_mask == expected && got.fired_slot_mask == Slot(4) &&
          sent.deferred_slot_mask == 0 && decoded.building_alive_masks[1] == 0 &&
          ComparePlayer(Find(decoded, 1), &current.players[1], false) &&
          ComparePlayer(Find(decoded, 2), &current.players[2], true) &&
          ComparePlayer(Find(decoded, 3), &baseline.players[3], true) &&
          ComparePlayer(Find(decoded, 6), &current.players[5], true) && Find(decoded, 7) == nullptr;

    auto next = current;
    next.server_tick = 125; // 槽位 6 不是远距轮询帧，重生后仍强制发送。
    next.players[4].health = 0;
    next.players[5].health = 100;
    const auto respawn_size = EncodeSnapshotDelta(&decoded, next, {}, bytes, sent);
    NetWorldSnap respawn{};
    ok &= respawn_size != 0 &&
          DecodeSnapshotDelta(std::span(bytes).first(respawn_size), &decoded, respawn, got) &&
          (got.updated_slot_mask & Slot(6)) != 0 && ComparePlayer(Find(respawn, 6), &next.players[5], true);

    NetWorldSnap base_buildings{};
    base_buildings.building_count = 1;
    base_buildings.building_alive_masks[0] = 0xffff;
    auto changed_buildings = base_buildings;
    const auto unchanged_size = EncodeSnapshotDelta(&base_buildings, changed_buildings, {}, bytes, sent);
    changed_buildings.building_alive_masks[0] = 0;
    const auto changed_size = EncodeSnapshotDelta(&base_buildings, changed_buildings, {}, bytes, sent);
    ok &= unchanged_size != 0 && changed_size == unchanged_size + 10;

    NetWorldSnap fast{};
    fast.player_count = 1;
    fast.players[0] = Player(0, 500.0f, 0.0f);
    fast.players[0].vel[0] = 600.0f;
    auto fast_next = fast;
    fast_next.server_tick = 1;
    fast_next.players[0].pos[0] = 510.0f;
    fast_next.players[0].vel[0] = 600.01f;
    const auto fast_size = EncodeSnapshotDelta(&fast, fast_next, {}, bytes, sent);
    ok &= fast_size != 0 && DecodeSnapshotDelta(std::span(bytes).first(fast_size), &fast, decoded, got) &&
          ComparePlayer(Find(decoded, 0), &fast_next.players[0], false);
    fast.players[0].pos[0] = std::numeric_limits<float>::max();
    ok &= !DecodeSnapshotDelta(std::span(bytes).first(fast_size), &fast, decoded, got);
    return Report("Snapshot AOI, death/respawn/fire, removal, float fallback and building bits", ok);
}

// 构造单包容纳不下的更新，对照每次返回的槽位掩码检查分包、合并是否遗漏玩家。
bool CheckSplit() {
    NetWorldSnap current{};
    current.server_tick = 42;
    current.player_count = kMaxPlayers;
    current.building_count = kMaxBuildings;
    for (std::size_t i = 0; i < kMaxPlayers; ++i) {
        current.players[i] = Player(kMaxPlayers - 1 - i, 1000.0f * float(i), float(i));
        current.players[i].vel[0] = 3000.0f + float(i);
        current.players[i].vel[1] = -4000.0f;
        current.players[i].vel[2] = 9000.0f;
    }
    current.building_alive_masks[kMaxBuildings - 1] = UINT64_MAX;
    Datagram bytes{};
    SnapshotEncodeOptions options{.fired_slot_mask = UINT64_MAX};
    NetWorldSnap assembled{};
    // 并行跑旧的逐片入口与新的整帧入口，核对发出的每个字节及最后组装出的整帧。
    SnapshotDeltaBatch batch;
    bool ok = batch.Prepare(nullptr, current, options);
    std::size_t parts = 0;
    while (options.already_sent_slot_mask != UINT64_MAX && parts < kMaxPlayers) {
        SnapshotDeltaInfo encoded{}, decoded{};
        const auto size = EncodeSnapshotDelta(nullptr, current, options, bytes, encoded);
        NetWorldSnap chunk{};
        if (size == 0 || size >= kMaxPacketBytes ||
            !DecodeSnapshotDelta(std::span(bytes).first(size), nullptr, chunk, decoded)) {
            ok = false;
            break;
        }
        Datagram second{};
        SnapshotDeltaInfo batched{};
        ok &= batch.Next(second, batched) == size && std::equal(bytes.begin(), bytes.begin() + size, second.begin()) &&
              batched.deferred_slot_mask == encoded.deferred_slot_mask;
        ok &= encoded.updated_slot_mask == decoded.updated_slot_mask &&
              decoded.fired_slot_mask == decoded.updated_slot_mask &&
              (options.already_sent_slot_mask & decoded.updated_slot_mask) == 0;
        if (parts == 0) {
            assembled = chunk;
        } else {
            ok &= MergeSnapshotChunk(assembled, chunk, decoded);
        }
        options.already_sent_slot_mask |= decoded.updated_slot_mask;
        ok &= encoded.deferred_slot_mask == ~options.already_sent_slot_mask;
        ++parts;
    }
    std::printf("Full-entropy 64-slot bootstrap: %zu independent datagrams\n", parts);
    // 即使两份数据的玩家都合法，步号、输入确认或建筑位图不一致时也不能合并，更不能污染已拼好的结果。
    auto bad = assembled;
    ++bad.server_tick;
    ok &= !MergeSnapshotChunk(assembled, bad, {});
    bad = assembled;
    ++bad.ack_client_tick;
    ok &= !MergeSnapshotChunk(assembled, bad, {});
    bad = assembled;
    bad.building_alive_masks[0] ^= 1;
    ok &= !MergeSnapshotChunk(assembled, bad, {});
    return Report("MTU cap and lossless multi-datagram assembly",
                  ok && parts > 1 && options.already_sent_slot_mask == UINT64_MAX &&
                  SameSnapshot(assembled, current, true) && SameSnapshot(assembled, batch.Reconstructed(), true));
}

// 用确定公式生成每个步号的 64 人样本，含不同距离、速度、姿态与存活状态。它给带宽测试提供可重复的负载，不调用物理引擎。
NetWorldSnap Battle(std::uint32_t tick, std::uint32_t ack, std::uint64_t& fired) {
    NetWorldSnap current{};
    current.server_tick = tick;
    current.ack_client_tick = ack;
    current.player_count = kMaxPlayers;
    current.building_count = kMaxBuildings;
    fired = 0;
    constexpr float turn = 2.0f * std::numbers::pi_v<float>;
    const float seconds = float(tick) / 60.0f;
    for (std::size_t i = 0; i < kMaxPlayers; ++i) {
        const auto slot = kMaxPlayers - 1 - i; // 测试输入排序独立于位图次序。
        const float angle = turn * float(slot) / 63.0f;
        // 让少数角色靠近接收者、其他人分散到更远的半径，并让每个槽沿不同相位移动；带宽测试因此会遇到不同距离和不同大小的位置改变量。
        const float radius = slot == 0 ? 0.0f :
            slot % 6 == 0 ? 25.0f + float(slot % 17) : 85.0f + float((slot * 17) % 107);
        const float phase = seconds * (0.75f + 0.035f * float(slot % 7)) + float(slot) * 0.37f;
        const float sine = float(detail::AngleSin(phase)), cosine = float(detail::AngleCos(phase));
        auto p = Player(slot, radius * float(detail::AngleSin(angle)) + 5.5f * sine,
                        radius * float(detail::AngleCos(angle)) + 6.3f * cosine);
        const float rate = 0.75f + 0.035f * float(slot % 7);
        p.vel[0] = 5.5f * rate * cosine;
        p.vel[2] = -6.3f * rate * sine;
        const auto cycle = (tick + slot * 7) % 180;
        const float air_time = float((tick + slot * 11) % 91) / 60.0f;
        const bool jumping = air_time < 0.89f;
        const bool dead = slot != 0 && cycle < 7;
        p.pos[1] = jumping && !dead ? std::max(0.0f, 4.45f * air_time - 4.905f * air_time * air_time) : 0.0f;
        p.vel[1] = jumping && !dead ? 4.45f - 9.81f * air_time : 0.0f;
        p.ground_status = p.pos[1] > 0 ? 3 : 0;
        p.stance = cycle >= 120 && cycle < 151 ? 1 : 0;
        p.health = std::uint8_t(dead ? 0 : cycle < 60 ? 66 : cycle < 115 ? 75 : 100);
        p.anim_id = std::uint8_t(p.pos[1] > 0 ? 4 : p.stance != 0 ? 3 : 1);
        p.anim_frame = std::uint16_t((tick + slot * 3) % 36);
        p.yaw_q16 = std::uint16_t(slot * 997 + tick * (12 + slot % 17));
        p.pitch_q16 = std::uint16_t(int(410.0f * sine));
        current.players[i] = p;
        // 开火标记独立于角色字段，用槽号写入 fired 位图。编码测试既要还原位置，也要检查短暂的开火事件有没有漏传。
        if (!dead && (tick + slot * 7) % (36 + slot % 5 * 6) == 0) {
            fired |= Slot(slot);
        }
    }
    for (std::size_t i = 0; i < kMaxBuildings; ++i) {
        const auto hits = (tick + i * 6) / 123;
        current.building_alive_masks[i] = UINT64_MAX >> hits;
    }
    return current;
}

// 按步号产生可重复的量化转向、移动和按键，让带宽统计同时涵盖上行输入。ack 用来选取该模拟玩家所看到的插值步号。
NetInputCmd SimulatedInput(std::uint32_t tick, std::uint32_t ack) {
    return {.client_tick = tick, .view_interp_tick = ack > 3 ? ack - 3 : 0,
            .yaw_q16 = std::uint16_t(tick * 301), .pitch_q16 = std::uint16_t(tick * 5u % 2048u),
            .move_forward_q7 = std::int8_t(tick % 86 < 72 ? 127 : -127),
            .move_right_q7 = std::int8_t(tick % 37 < 20 ? 91 : -91),
            .view_interp_alpha_q8 = std::uint8_t(tick * 31), .reserved_pad = 0,
            .button_mask = std::uint16_t((tick % 6 == 0 ? 4u : 0u) | (tick % 60 == 3 ? 1u : 0u))};
}

// 把镜像里确实更新的槽与当前物理值比较，允许量化误差。没有更新的槽应与旧基准逐位一致，否则接收端凭空改变了角色状态。
bool VerifyDelta(const NetWorldSnap& mirror, const NetWorldSnap& current, const NetWorldSnap& base,
                 const SnapshotDeltaInfo& info) {
    if (mirror.server_tick != current.server_tick || mirror.ack_client_tick != current.ack_client_tick ||
        mirror.building_count != current.building_count ||
        !std::equal(mirror.building_alive_masks, mirror.building_alive_masks + mirror.building_count,
                    current.building_alive_masks)) {
        return false;
    }
    for (std::size_t slot = 0; slot < kMaxPlayers; ++slot) {
        const bool sent = (info.updated_slot_mask & Slot(slot)) != 0;
        if (!ComparePlayer(Find(mirror, slot), sent ? Find(current, slot) : Find(base, slot), !sent)) {
            return false;
        }
    }
    return true;
}

struct WirePacket {
    Datagram bytes{};
    std::size_t size = 0;
    bool dropped = false;
};

// 用连续 600 帧和确定的丢包模式验证基准跟踪，同时分别计算有效载荷与含 IPv4/UDP 头的传输量，并统计热循环里的堆分配。
bool CheckTraffic() {
    constexpr std::uint32_t frames = 600;
    constexpr std::uint32_t half_rtt = 3;
    std::array<NetWorldSnap, 32> server_history{}, client_history{};
    std::array<WirePacket, half_rtt + 1> up{}, down{};
    std::array<NetInputCmd, 32> local_inputs{};
    std::array<bool, frames + 1> drop_down{}, received_input{};
    std::uint32_t random = 0xC0FFEE01;
    // 固定种子在每组 20 个下行包中挑一个丢掉。这样 600 步丢 30 包，重复运行时仍能逐步核对相同的快照。
    for (std::uint32_t group = 0; group < frames / 20; ++group) {
        drop_down[1 + 20 * group + Random(random) % 20] = true;
    }
    std::uint64_t fired = 0;
    server_history[0] = client_history[0] = Battle(0, 0, fired);
    std::uint32_t client_ack = 0;
    std::uint32_t server_baseline = 0;
    std::uint32_t server_input_tick = 0;
    std::size_t up_bytes = 0, down_bytes = 0, largest = 0, up_largest = 0;
    std::size_t down_losses = 0, delivered = 0, recovered = 0, older_baselines = 0, verified_updates = 0;
    bool ok = true;
    {
        const AllocationCheck tracking;
        for (std::uint32_t tick = 1; tick <= frames + half_rtt; ++tick) {
            if (tick > half_rtt) {
                const auto sent_tick = tick - half_rtt;
                const auto& arriving_down = down[sent_tick % down.size()];
                const auto& arriving_up = up[sent_tick % up.size()];
                if (!arriving_down.dropped) {
                    const auto packet = std::span(arriving_down.bytes).first(arriving_down.size);
                    SnapshotDeltaHeader header{};
                    SnapshotDeltaInfo decoded_info{};
                    if (!InspectSnapshotDelta(packet, header) || header.server_tick != sent_tick ||
                        !header.delta.has_baseline) {
                        ok = false;
                        break;
                    }
                    // 包头指明它相对哪一帧编码。环形历史的同一格会被复用，须先匹配完整步号，解码结果也要与服务器保存的那一帧一致，之后才更新确认号。
                    const auto base = header.delta.baseline_server_tick;
                    auto& decoded = client_history[sent_tick % client_history.size()];
                    const auto& reference = client_history[base % client_history.size()];
                    if (reference.server_tick != base ||
                        !DecodeSnapshotDelta(packet, &reference, decoded, decoded_info) ||
                        !SameSnapshot(decoded, server_history[sent_tick % server_history.size()], true)) {
                        ok = false;
                        break;
                    }
                    client_ack = sent_tick;
                    ++delivered;
                }
                if (!arriving_up.dropped) {
                    InputBundle decoded{};
                    if (!DecodeInputBundle(std::span(arriving_up.bytes).first(arriving_up.size), decoded)) {
                        ok = false;
                        break;
                    }
                    server_baseline = decoded.last_recv_server_tick;
                    server_input_tick = decoded.commands[0].client_tick;
                    for (std::size_t i = 0; i < decoded.count; ++i) {
                        const auto& cmd = decoded.commands[i];
                        ok &= cmd.client_tick <= frames &&
                              SameInput(cmd, local_inputs[cmd.client_tick % local_inputs.size()]);
                        if (cmd.client_tick <= frames) {
                            recovered += !received_input[cmd.client_tick] && i != 0;
                            received_input[cmd.client_tick] = true;
                        }
                    }
                }
            }
            if (tick > frames) {
                continue;
            }
            const auto& base = server_history[server_baseline % server_history.size()];
            const auto current = Battle(tick, server_input_tick, fired);
            auto& outgoing_down = down[tick % down.size()];
            SnapshotDeltaInfo encoded_info{}, mirrored_info{};
            SnapshotDeltaBatch batch;
            if (!batch.Prepare(&base, current, {.fired_slot_mask = fired})) return false;
            outgoing_down.size = batch.Next(outgoing_down.bytes, encoded_info);
            // 测试端保留原来的独立解码。检查生产路径直接算出的历史在连续丢包和舍入后仍逐位一致。
            auto& mirror = server_history[tick % server_history.size()];
            if (outgoing_down.size == 0 || outgoing_down.size >= kMaxPacketBytes ||
                encoded_info.deferred_slot_mask != 0 || encoded_info.fired_slot_mask != fired ||
                base.server_tick != server_baseline ||
                !DecodeSnapshotDelta(std::span(outgoing_down.bytes).first(outgoing_down.size), &base,
                                     mirror, mirrored_info) ||
                !SameSnapshot(mirror, batch.Reconstructed(), true) ||
                !VerifyDelta(mirror, current, base, mirrored_info)) {
                ok = false;
                break;
            }
            outgoing_down.dropped = drop_down[tick];
            down_losses += outgoing_down.dropped;
            older_baselines += tick > 7 && tick - server_baseline > 2 * half_rtt;
            verified_updates += std::size_t(std::popcount(encoded_info.updated_slot_mask));
            down_bytes += outgoing_down.size;
            largest = std::max(largest, outgoing_down.size);

            local_inputs[tick % local_inputs.size()] = SimulatedInput(tick, client_ack);
            // 输入包按“本步、前一步、前两步”携带操作。若第 5 步的上行包丢了，第 6 步仍能补出它，最终逐步核对 600 条输入。
            InputBundle bundle{.last_recv_server_tick = client_ack, .count = std::uint8_t(std::min(tick, 3u))};
            for (std::uint32_t i = 0; i < bundle.count; ++i) {
                bundle.commands[i] = local_inputs[(tick - i) % local_inputs.size()];
            }
            auto& outgoing_up = up[tick % up.size()];
            outgoing_up.size = EncodeInputBundle(bundle, outgoing_up.bytes);
            ok &= outgoing_up.size != 0;
            outgoing_up.dropped = tick % 20 == 5;
            up_bytes += outgoing_up.size;
            up_largest = std::max(up_largest, outgoing_up.size);
        }
    }
    constexpr double seconds = double(frames) / 60.0;
    const auto rate = [](std::size_t bytes) { return double(bytes) * 8.0 / (seconds * 1000.0); };
    constexpr auto ip_udp_overhead = frames * 28; // 20 字节 IPv4 + 8 字节 UDP。
    const double down_kbps = rate(down_bytes);
    const double up_kbps = rate(up_bytes);
    const double down_wire = rate(down_bytes + ip_udp_overhead);
    const double up_wire = rate(up_bytes + ip_udp_overhead);
    std::printf("Traffic %u frames, %zu downlink losses, %zu delivered, %zu older baselines, "
                "%zu verified slot updates, %zu recovered commands\n",
                frames, down_losses, delivered, older_baselines, verified_updates, recovered);
    std::printf("Downlink %.3f Kbps payload, %.3f Kbps with IPv4/UDP, %.2f mean bytes, %zu max bytes\n",
                down_kbps, down_wire, double(down_bytes) / frames, largest);
    std::printf("Uplink   %.3f Kbps payload, %.3f Kbps with IPv4/UDP, %.2f mean bytes, %zu max bytes\n",
                up_kbps, up_wire, double(up_bytes) / frames, up_largest);
    std::printf("Traffic dynamic allocations: %zu\n", heap_allocations);
    return Report("64 players/600 frames, bandwidth, acknowledged baselines and quantized state",
                  ok && down_losses == 30 && delivered == 570 && older_baselines > 0 &&
                  recovered == 30 && std::count(received_input.begin(), received_input.end(), true) == frames &&
                  verified_updates > 12000 && down_kbps >= 150.0 && down_wire < 250.0 &&
                  up_wire >= 30.0 && up_wire < 50.0 && largest < kMaxPacketBytes && heap_allocations == 0);
}

// 测试修改包内容后重新计算校验值，这样后续检查能进入字段级验证，不会在最外层 CRC 检查就提前结束。
void Restamp(std::span<std::uint8_t> packet) {
    const auto payload = packet.size() - detail::kChecksumBytes;
    const auto crc = detail::Crc32(packet.first(payload));
    for (std::size_t i = 0; i < detail::kChecksumBytes; ++i) {
        packet[payload + i] = std::uint8_t(crc >> (8 * i));
    }
}

// 给两个解码器喂入随机或变动过的字节，核实拒绝输入时输出对象仍保持原样，并检查缓冲边界与热路径分配。
bool CheckFuzz() {
    constexpr std::size_t trials = 50000;
    std::uint64_t fired = 0;
    const auto base = Battle(89, 85, fired);
    const auto next = Battle(90, 88, fired);
    const InputBundle bundle{.last_recv_server_tick = 88, .count = 3,
                             .commands = {SimulatedInput(93, 88), SimulatedInput(92, 87), SimulatedInput(91, 86)}};
    Datagram input_fixture{}, snapshot_fixture{}, scratch{};
    SnapshotDeltaInfo sent{};
    const auto input_size = EncodeInputBundle(bundle, input_fixture);
    const auto snapshot_size = EncodeSnapshotDelta(&base, next, {.fired_slot_mask = fired}, snapshot_fixture, sent);
    if (input_size == 0 || snapshot_size == 0) {
        return Report("Fuzz fixtures", false);
    }
    std::uint32_t seed = 0xcafe31abu;
    std::size_t signed_mutations = 0;
    std::size_t rejected = 0;
    bool ok = true;
    {
        const AllocationCheck tracking;
        for (std::size_t i = 0; i < trials; ++i) {
            const bool snapshot_case = (i & 4u) != 0;
            const auto& source = snapshot_case ? snapshot_fixture : input_fixture;
            const auto source_size = snapshot_case ? snapshot_size : input_size;
            const auto len = i == 0 ? 0 : i == 1 ? kMaxPacketBytes :
                i % 4 == 0 ? source_size : std::size_t(Random(seed) % (kMaxPacketBytes + 1));
            // 将数据报贴到实际缓冲末端，越过逻辑输入也会越过底层缓冲。
            auto packet = std::span(scratch).last(len);
            if (i % 4 == 1) {
                for (auto& byte : packet) {
                    byte = std::uint8_t(Random(seed));
                }
            } else {
                const auto common = std::min(len, source_size);
                std::copy_n(source.begin(), common, packet.begin());
                for (std::size_t tail = common; tail < len; ++tail) {
                    packet[tail] = std::uint8_t(Random(seed));
                }
                for (std::size_t flip = 0; len > 7 && flip < 1 + i % 4; ++flip) {
                    const auto where = 7 + Random(seed) % (len - 7);
                    packet[where] ^= std::uint8_t(1u << (Random(seed) % 8));
                }
                if ((i % 4 == 0 || i % 4 == 2) && len >= 11 && len < kMaxPacketBytes) {
                    Restamp(packet); // 绕过完整性层，覆盖带合法 CRC 的坏位流。
                    ++signed_mutations;
                }
            }
            InputBundle input{.last_recv_server_tick = 0x88776655u};
            NetWorldSnap snapshot{};
            snapshot.server_tick = 0xaabbccdd;
            SnapshotDeltaInfo info{.updated_slot_mask = 0x53535353u};
            const bool read_input = DecodeInputBundle(packet, input);
            const bool read_snapshot = DecodeSnapshotDelta(packet, &base, snapshot, info);
            rejected += !read_input && !read_snapshot;
            ok &= read_input ? input.count >= 1 && input.count <= 3 : input.last_recv_server_tick == 0x88776655u;
            ok &= read_snapshot ? snapshot.player_count <= kMaxPlayers && snapshot.building_count <= kMaxBuildings :
                                   snapshot.server_tick == 0xaabbccdd && info.updated_slot_mask == 0x53535353u;
        }
    }
    std::printf("Fuzz %zu datagrams, %zu rechecksummed mutations, %zu dual rejections, allocations %zu\n",
                trials, signed_mutations, rejected, heap_allocations);
    return Report("Fuzz bounds and transactional decoder output",
                  ok && signed_mutations > 20000 && rejected > 20000 && heap_allocations == 0);
}

} // namespace

// 依次运行位流、输入、快照、拆包、流量和错误输入用例。命令行的退出码反映整组验收结果，供 CTest 调用。
int main() {
    const bool bits = CheckBitstream();
    const bool input = CheckInput();
    const bool snapshot = CheckSnapshotCases();
    const bool split = CheckSplit();
    const bool traffic = CheckTraffic();
    const bool fuzz = CheckFuzz();
    return bits && input && snapshot && split && traffic && fuzz ? 0 : 1;
}
