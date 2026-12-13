#pragma once

#include "dual_channel_session.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>

namespace bf::net::track_b {

inline constexpr size_t kPeerSlots = kMaxPlayers + 1;
inline constexpr size_t kDelayCapacity = 4096;
inline constexpr size_t kDelayLaneCapacity = kDelayCapacity / 2;

struct DelayPlan {
    uint64_t due_us;
    bool drop;
};

class WeakNetModel {
public:
    // 保存区分随机序列的 salt，再按默认弱网配置初始化；同一种子可在独立链路上产生不同的取样序列。
    explicit WeakNetModel(uint32_t salt) : salt_(salt) { Configure({}); }
    void Configure(const WeakNetConfig& config);
    // 延迟、抖动、丢包和乱序都为零时无需模拟。原生 UDP 可据此略过接收侧的延迟队列。
    bool Enabled() const { return delay_us_ != 0 || jitter_us_ != 0 || drop_ != 0 || reorder_ != 0; }
    DelayPlan Plan(NetChannel channel, uint64_t now_us);

private:
    uint32_t salt_;
    std::array<uint32_t, 2> random_{};
    int32_t delay_us_ = 0;
    int32_t jitter_us_ = 0;
    uint32_t drop_ = 0;
    uint32_t reorder_ = 0;
};

// 模拟延迟时先保存一份数据报副本，包括投递时间和两端当时的代号。这样调用者可立即复用发送缓冲，同时能识别因断线重连而过期的包。
struct DelayedDatagram {
    uint64_t due_us;
    uint64_t order;
    uint64_t source_epoch;
    uint64_t dest_epoch;
    PeerId source;
    PeerId dest;
    uint16_t size;
    std::array<uint8_t, kMaxPacketBytes> bytes;
};

// Each lane owns a free-slot ring. A min-heap for each destination orders its
// occupied slots by deadline and insertion order, including under jitter.
template <size_t Destinations>
class DelayLane {
public:
    // 初始化时把每个预分配槽位的下标放入空闲环。每次 Push 取一个下标，每次 Pop 还一个；调用者须先检查 Full 再入队。
    DelayLane() {
        for (size_t i = 0; i < free_.size(); ++i) {
            free_[i] = static_cast<uint16_t>(i);
        }
    }

    // 各目的地共享预分配的数据报槽，用完时不能再压入新包，即使某一个目的地自己的堆仍为空。
    bool Full() const { return free_count_ == 0; }

    void Push(size_t bucket, PeerId source, PeerId dest, uint64_t source_epoch, uint64_t dest_epoch,
              const uint8_t* bytes, size_t size, uint64_t due_us) {
        const uint16_t index = free_[free_head_];
        free_head_ = (free_head_ + 1) % free_.size();
        --free_count_;

        auto& item = datagrams_[index];
        item.due_us = due_us;
        item.order = order_++;
        item.source_epoch = source_epoch;
        item.dest_epoch = dest_epoch;
        item.source = source;
        item.dest = dest;
        item.size = static_cast<uint16_t>(size);
        std::memcpy(item.bytes.data(), bytes, size);

        auto& heap = heaps_[bucket];
        // 每个目的地各有一个按到期时间排列的堆，只把槽位下标放进去。数据报字节留在固定数组里，调整投递顺序时无需来回复制整个包。
        heap.indices[heap.size++] = index;
        std::push_heap(heap.indices.begin(), heap.indices.begin() + heap.size, Compare());
    }

    // 同一目的地中，堆顶是应最先送达的一项；没到时间就返回空。返回值指向队列内部，消费前先读取，Pop 后对应槽可立即复用。
    const DelayedDatagram* Peek(size_t bucket, uint64_t now_us) const {
        const auto& heap = heaps_[bucket];
        if (heap.size == 0) {
            return nullptr;
        }
        const auto& item = datagrams_[heap.indices.front()];
        return item.due_us <= now_us ? &item : nullptr;
    }

    // 将堆顶移出目的地队列，把该槽的下标归还空闲环。Clear 会反复调用它，清理断开的端点但不释放整个缓冲数组。
    void Pop(size_t bucket) {
        auto& heap = heaps_[bucket];
        std::pop_heap(heap.indices.begin(), heap.indices.begin() + heap.size, Compare());
        free_[(free_head_ + free_count_) % free_.size()] = heap.indices[--heap.size];
        ++free_count_;
    }

    // 清空指定目的地的全部待投递包，每移出一项就把其槽还回共用池，其他目的地仍然可继续投递。
    void Clear(size_t bucket) {
        while (heaps_[bucket].size != 0) {
            Pop(bucket);
        }
    }

private:
    struct Heap {
        std::array<uint16_t, kDelayLaneCapacity> indices;
        size_t size = 0;
    };

    // 先看投递期限，相同期限再看入队次序，用较早项作堆顶。即使多包模拟为同一时刻到达，也有可重复的处理顺序。
    auto Compare() const {
        return [this](uint16_t left, uint16_t right) {
            const auto& a = datagrams_[left];
            const auto& b = datagrams_[right];
            return a.due_us > b.due_us || (a.due_us == b.due_us && a.order > b.order);
        };
    }

    std::array<DelayedDatagram, kDelayLaneCapacity> datagrams_;
    std::array<uint16_t, kDelayLaneCapacity> free_;
    std::array<Heap, Destinations> heaps_;
    size_t free_head_ = 0;
    size_t free_count_ = kDelayLaneCapacity;
    uint64_t order_ = 0;
};

class RollingStats {
public:
    void Advance(uint64_t now_us);
    void Tx(size_t bytes, bool dropped);
    void Rx(size_t bytes);
    TransportStats Read() const;

private:
    struct Bucket {
        uint64_t tx = 0;
        uint64_t rx = 0;
    };

    std::array<Bucket, 1000> buckets_{};
    uint64_t current_ms_ = 0;
    uint64_t tx_window_ = 0;
    uint64_t rx_window_ = 0;
    TransportStats totals_{};
};

// 回环与本机 UDP 共用这层会话管理。每个客户端有独立的序号和重传状态，解包后的消息汇集到后端的两个有界收件队列。
class TransportCore : public SessionIo {
public:
    TransportCore(const ServerHandshake& settings);
    TransportCore(const ClientHandshake& settings, uint64_t connection);
    virtual ~TransportCore() = default;

    void PollSessions(uint64_t now_us);
    void ReceiveDatagram(PeerId peer, const DatagramView& frame, uint64_t now_us);
    bool SendPacket(PeerId peer, NetChannel ch, const uint8_t* bytes, size_t size, uint64_t now_us);
    bool Pop(ReceivedPacket& meta, uint8_t* bytes, size_t capacity);
    void ResetPeer(PeerId peer);

    HandshakeState State(PeerId peer) const;
    PeerId AssignedPeer() const;
    // 复制指定对端的累计流量，编号超出槽表时返回全零，读取时不会创建新的对端记录。
    TransportStats GetPeerStats(PeerId peer) const {
        return peer < kPeerSlots ? peer_totals_[peer] : TransportStats{};
    }
    // 每次接受发送，在同一处更新对端累计量和本端滚动窗口。模拟丢失同样算一次发送尝试。
    void CountTx(PeerId peer, size_t size, bool dropped) {
        auto& s = peer_totals_[peer];
        ++s.tx_packets_total;
        s.tx_bytes_total += size;
        s.dropped_sim_packets += dropped;
        traffic_.Tx(size, dropped);
    }
    // 收到一份数据报时对该对端单独累加一次及其字节数。调用者必须先取得有效对端编号。
    void CountPeerRx(PeerId peer, size_t size) {
        ++peer_totals_[peer].rx_packets_total;
        peer_totals_[peer].rx_bytes_total += size;
    }
    // 仅服务端更新下次握手要发给新加入者的建筑状态。先清空旧数组，再复制本次实际建筑数，避免地图较小时残留多余的位。
    void SetBuildingMasks(const uint64_t* masks, size_t count) {
        if (server_ && count <= kMaxBuildings && (count == 0 || masks)) {
            settings_.building_alive_masks.fill(0);
            if (count) std::copy_n(masks, count, settings_.building_alive_masks.begin());
        }
    }
    // 告诉接入逻辑此次服务器是否仅接纳名单中的令牌；开启后不能随意把空槽派给陌生请求。
    bool RosterOnly() const { return settings_.roster_only; }
    // 调用方传入从 1 开始的合法客户端编号，减一对应名单槽。预留令牌非零的槽应避开普通空位分配。
    bool PeerReserved(PeerId peer) const { return settings_.roster_only &&
        settings_.slot_tokens[peer-1]!=0; }
    // 从首次握手请求读取令牌，在未兑换的预留表中找玩家。表下标是游戏槽号，返回给传输层时要加一；未找到返回无效编号。
    PeerId RosterPeer(const DatagramView& frame) const {
        if (!settings_.roster_only || !frame.IsOpeningRequest()) return kInvalidPeerId;
        uint64_t token = 0;
        for (size_t i = 0; i < 8; ++i) token |= uint64_t(frame.payload[i]) << (8*i);
        for (size_t i = 0; token && i < kMaxPlayers; ++i)
            if (settings_.slot_tokens[i] == token && !settings_.redeemed[i]) return PeerId(i+1);
        return kInvalidPeerId;
    }
    // 会话通过这个可写引用更新通道事件计数，多个对端的事件会汇总到同一后端。
    ChannelStats& Counters() override { return counters_; }
    // 向外部诊断代码提供计数副本，读取者修改它也不会更改正在积累的内部统计。
    ChannelStats ChannelCounters() const { return counters_; }
    // 先推进统计窗口再开始收包，保证本轮字节归入正确的毫秒格。
    void BeginPoll(uint64_t now_us) { traffic_.Advance(now_us); }
    // 原生 UDP 读到数据报就计入本端流量，找到合法对端后才额外调用 CountPeerRx。
    void CountRx(size_t size) { traffic_.Rx(size); }
    TransportStats GetStats() const { return traffic_.Read(); }

private:
    struct Packet {
        ReceivedPacket meta;
        std::array<uint8_t, kTrackBMaxPayload> bytes;
    };

    template <size_t N>
    struct Inbox {
        std::array<Packet, N> packets;
        size_t head = 0;
        size_t count = 0;

        // 只在收件箱非空时移走队首；下标到达固定数组末尾后回到零，无需搬运剩余消息。
        void Remove() {
            head = (head + 1) % N;
            --count;
        }

        // 上层检查容量后，用队头加当前数量求队尾下标，将元数据和负载一起复制。这样进入收件箱的消息不依赖套接字的临时收包数组。
        void Append(PeerId peer, NetChannel channel, const uint8_t* bytes, size_t size) {
            auto& packet = packets[(head + count) % N];
            packet.meta = {peer, channel, static_cast<uint16_t>(size)};
            if (size != 0) {
                std::memcpy(packet.bytes.data(), bytes, size);
            }
            ++count;
        }

        // 只有容量足够才向调用者复制完整的包并移走队首。缓冲过小会保留原消息，调用者可扩大缓冲后重试。
        bool Pop(ReceivedPacket& meta, uint8_t* bytes, size_t capacity) {
            const auto& packet = packets[head];
            if (packet.meta.byte_len > capacity || (packet.meta.byte_len != 0 && bytes == nullptr)) {
                return false;
            }
            meta = packet.meta;
            if (meta.byte_len != 0) {
                std::memcpy(bytes, packet.bytes.data(), meta.byte_len);
            }
            Remove();
            return true;
        }

        // 在环内按原先顺序压紧仍需保留的消息，只减少有效数量。清理某人时不会打乱其余玩家已排队的消息。
        void RemovePeer(PeerId peer) {
            size_t kept = 0;
            for (size_t i = 0; i < count; ++i) {
                const size_t from = (head + i) % N;
                if (packets[from].meta.from_peer != peer) {
                    const size_t to = (head + kept) % N;
                    if (to != from) {
                        packets[to] = packets[from];
                    }
                    ++kept;
                }
            }
            count = kept;
        }
    };

    bool Deliver(PeerId peer, NetChannel channel, const uint8_t* bytes, size_t size) override;
    DualChannelSession* Session(PeerId peer) const;

    const bool server_;
    ServerHandshake settings_{};
    std::unique_ptr<DualChannelSession[]> sessions_;
    Inbox<512> reliable_;
    Inbox<256> fast_;
    std::array<TransportStats, kPeerSlots> peer_totals_{};
    RollingStats traffic_;
    ChannelStats counters_{};
};

} // namespace bf::net::track_b
