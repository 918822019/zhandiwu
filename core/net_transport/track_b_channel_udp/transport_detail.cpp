#include "transport_detail.hpp"

#include <cmath>

namespace bf::net::track_b {
namespace {

// 限制弱网参数到允许范围。NaN 没有可比较的大小，单独按零处理，避免后续换算得到异常延迟或概率。
float Limit(float value, float maximum) {
    return std::isnan(value) ? 0.0f : std::clamp(value, 0.0f, maximum);
}

// 推进当前通道私有的伪随机状态。Draw 把结果缩到指定整数范围，种子固定时即可重复模拟同一串丢包和乱序。
uint32_t NextRandom(uint32_t& state) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

// 推进伪随机状态，通过乘积的高 32 位把结果映射到从零到 limit 之前，用于延迟、丢包等取样。
uint32_t Draw(uint32_t& state, uint32_t limit) {
    return static_cast<uint32_t>((uint64_t{NextRandom(state)} * limit) >> 32);
}

} // namespace

// RTT 是一个往返的毫秒数，单程基础延迟按其一半换算成微秒。随机种子按通道和端点区分，方便用相同配置重复同一种弱网情形。
void WeakNetModel::Configure(const WeakNetConfig& config) {
    delay_us_ = static_cast<int32_t>(std::lround(Limit(config.rtt_ms, 300) * 500));
    jitter_us_ = static_cast<int32_t>(std::lround(Limit(config.jitter_ms, 300) * 1000));
    drop_ = static_cast<uint32_t>(std::lround(Limit(config.drop_percent, 100) * 10'000));
    reorder_ = static_cast<uint32_t>(std::lround(Limit(config.reorder_percent, 100) * 10'000));
    for (size_t i = 0; i < random_.size(); ++i) {
        const auto seed = config.prng_seed ^ ((salt_ + static_cast<uint32_t>(i) * 67u) * 0x9e3779b9u);
        random_[i] = seed == 0 ? 0x6d2b79f5u : seed;
    }
}

// 返回本次是否丢弃和最早交付的微秒时刻。先抽丢包，再将正负抖动加到基础单程延时；模拟乱序是给选中的包额外增加延迟。
DelayPlan WeakNetModel::Plan(NetChannel channel, uint64_t now_us) {
    if (!Enabled()) {
        return {now_us, false};
    }
    auto& random = random_[static_cast<size_t>(channel)];
    if (Draw(random, 1'000'000) < drop_) {
        return {now_us, true};
    }
    const int32_t jitter = static_cast<int32_t>(Draw(random, static_cast<uint32_t>(2 * jitter_us_ + 1))) -
                           jitter_us_;
    int32_t delay = std::max(0, delay_us_ + jitter);
    if (Draw(random, 1'000'000) < reorder_) {
        delay += 20'000 + 2 * jitter_us_;
    }
    return {now_us + static_cast<uint64_t>(delay), false};
}

// 用 1000 个按毫秒编号的格子维护最近一秒的流量。时间推进就减去过期格子的值，读带宽时不必遍历历史上的每个包。
void RollingStats::Advance(uint64_t now_us) {
    const uint64_t next = now_us / 1000;
    if (next <= current_ms_) {
        return;
    }
    if (next - current_ms_ >= buckets_.size()) {
        buckets_.fill({});
        tx_window_ = 0;
        rx_window_ = 0;
        current_ms_ = next;
        return;
    }
    while (current_ms_ < next) {
        auto& expired = buckets_[++current_ms_ % buckets_.size()];
        tx_window_ -= expired.tx;
        rx_window_ -= expired.rx;
        expired = {};
    }
}

// 发送与接收各自累加总量和本毫秒的流量。模拟丢包仍算一次已尝试发送，额外累计到 dropped_sim_packets，便于区别本地模拟丢失。
void RollingStats::Tx(size_t bytes, bool dropped) {
    ++totals_.tx_packets_total;
    totals_.tx_bytes_total += bytes;
    totals_.dropped_sim_packets += dropped;
    buckets_[current_ms_ % buckets_.size()].tx += bytes;
    tx_window_ += bytes;
}

// 接收总计与当前毫秒格都记录完整数据报的字节数。下一次 Advance 淘汰旧格后，累计值仍保留，只减去一秒窗口中的旧流量。
void RollingStats::Rx(size_t bytes) {
    ++totals_.rx_packets_total;
    totals_.rx_bytes_total += bytes;
    buckets_[current_ms_ % buckets_.size()].rx += bytes;
    rx_window_ += bytes;
}

// 窗口是最近约一秒。字节数乘 8 换成位、再除以 1000 得到 Kbps；累计字节与包数仍从端点创建时开始计算。
TransportStats RollingStats::Read() const {
    auto stats = totals_;
    stats.tx_kbps_rolling = static_cast<float>(tx_window_) * 0.008f;
    stats.rx_kbps_rolling = static_cast<float>(rx_window_) * 0.008f;
    return stats;
}

// 服务器为最多 64 位玩家各保留独立会话，客户端只建面向服务器的一份并立即排队握手。会话数组在构造时分配，不随每个包分配。
TransportCore::TransportCore(const ServerHandshake& settings)
    : server_(true), settings_(settings), sessions_(new DualChannelSession[kMaxPlayers]) {}

// 客户端仅与一台服务器通信，因此分配一个会话，并把连接标识与握手参数传给它以启动握手。
TransportCore::TransportCore(const ClientHandshake& settings, uint64_t connection)
    : server_(false), sessions_(new DualChannelSession[1]) {
    sessions_[0].StartClient(connection, settings);
}

// 原生 UDP 和回环服务端将 peer 1 映射到数组下标 0，依次类推。客户端只允许询问 peer 0，越界或角色方向不对返回空指针。
DualChannelSession* TransportCore::Session(PeerId peer) const {
    if (server_) {
        return peer > kServerPeerId && peer <= kMaxPlayers ? &sessions_[peer - 1] : nullptr;
    }
    return peer == kServerPeerId ? &sessions_[0] : nullptr;
}

// 将传输层编号映射为会话后才读取阶段，非法编号得到 Idle，避免索引到数组之外。
HandshakeState TransportCore::State(PeerId peer) const {
    const auto* session = Session(peer);
    return session != nullptr ? session->State() : HandshakeState::Idle;
}

// 服务端用保留编号代表自己；客户端从面向服务器的那一个会话读取分配结果，握手前可能尚无有效编号。
PeerId TransportCore::AssignedPeer() const {
    return server_ ? kServerPeerId : sessions_[0].AssignedPeer();
}

// 两种后端都在收包前用 BeginPoll 推进了带宽窗口。此处只检查非空闲会话的重传与待交付消息。
void TransportCore::PollSessions(uint64_t now_us) {
    const size_t count = server_ ? kMaxPlayers : 1;
    for (size_t i = 0; i < count; ++i) {
        if (sessions_[i].State() != HandshakeState::Idle) {
            sessions_[i].Poll(now_us, *this);
        }
    }
}

// 空槽必须是服务端收到开场请求才允许初始化，随后才把帧交给对应会话。客户端不会因收到陌生请求切换为服务端角色。
void TransportCore::ReceiveDatagram(PeerId peer, const DatagramView& frame, uint64_t now_us) {
    auto* session = Session(peer);
    if (session == nullptr) {
        return;
    }
    if (session->State() == HandshakeState::Idle) {
        if (!server_ || !frame.IsOpeningRequest()) {
            return;
        }
        session->StartServer(peer, frame.connection, settings_);
    }
    session->Receive(frame, now_us, *this);
}

// 先按当前时间更新流量窗口，再找到目标会话并发送；不合法的 peer 没有会话，此时直接返回 false。
bool TransportCore::SendPacket(PeerId peer, NetChannel ch, const uint8_t* bytes, size_t size,
                               uint64_t now_us) {
    traffic_.Advance(now_us);
    auto* session = Session(peer);
    return session != nullptr && session->Send(ch, bytes, size, now_us, *this);
}

// 队列满时策略随通道不同：快速消息淘汰最老一项保留新状态，可靠消息返回失败，交给上层会话稍后再尝试交付。
bool TransportCore::Deliver(PeerId peer, NetChannel channel, const uint8_t* bytes, size_t size) {
    if (channel == NetChannel::UnreliableFast) {
        if (fast_.count == fast_.packets.size()) {
            fast_.Remove();
            ++counters_.fast_inbox_evictions;
        }
        fast_.Append(peer, channel, bytes, size);
        return true;
    }
    if (reliable_.count == reliable_.packets.size()) {
        return false;
    }
    reliable_.Append(peer, channel, bytes, size);
    return true;
}

// 优先从快速队列取新鲜的状态或输入，快速队列为空才取可靠消息。这项优先级只作用于两条队列之间，同一可靠队列仍按顺序取。
bool TransportCore::Pop(ReceivedPacket& meta, uint8_t* bytes, size_t capacity) {
    if (fast_.count != 0) {
        return fast_.Pop(meta, bytes, capacity);
    }
    return reliable_.count != 0 && reliable_.Pop(meta, bytes, capacity);
}

// 断开后不仅要重置该玩家的序号窗口，还要从两个收件箱删掉尚未被应用读走的旧包。其他玩家的消息继续保留。
void TransportCore::ResetPeer(PeerId peer) {
    auto* session = Session(peer);
    if (session != nullptr) {
        session->Reset();
        fast_.RemovePeer(peer);
        reliable_.RemovePeer(peer);
    }
}

} // namespace bf::net::track_b
