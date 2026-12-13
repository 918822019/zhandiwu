#include "dual_channel_session.hpp"

#include <algorithm>
#include <cstring>

namespace bf::net::track_b {
namespace {

constexpr uint8_t kHasAck = 0x80;
constexpr uint16_t kHalfSequenceRange = 0x8000;
constexpr uint64_t kInitialRtoUs = 200'000;
constexpr uint64_t kMaxRtoUs = 1'000'000;
constexpr uint64_t kRejectHoldUs = 5'000'000;

template <class UInt>
// 下面的读写函数把无符号整数按小端字节序拆分与拼回。逐字节访问也允许包头字段位于非对齐地址。
UInt ReadLittle(const uint8_t* bytes) {
    uint64_t value = 0;
    for (size_t i = 0; i < sizeof(UInt); ++i) {
        value |= uint64_t{bytes[i]} << (8 * i);
    }
    return static_cast<UInt>(value);
}

template <class UInt>
// 把一个无符号协议字段拆成低字节在前的序列；包头按此约定构造，接收方无需猜测发送机器的字节序。
void WriteLittle(uint8_t* bytes, UInt value) {
    for (size_t i = 0; i < sizeof(UInt); ++i) {
        bytes[i] = static_cast<uint8_t>(value >> (8 * i));
    }
}

// 常规会话和无空槽时的拒绝包使用同一套包头，避免两边写出的字段位置不一致。
void WriteHeader(uint8_t* packet, NetChannel channel, FrameKind kind, uint64_t connection,
                 uint16_t seq, bool has_ack, uint16_t ack, uint32_t ack_bits) {
    WriteLittle(packet, kProtocolMagic);
    WriteLittle(packet + 4, kProtocolVersion);
    packet[6] = static_cast<uint8_t>(channel);
    packet[7] = static_cast<uint8_t>(static_cast<uint8_t>(kind) | (has_ack ? kHasAck : 0));
    WriteLittle(packet + 8, connection);
    WriteLittle(packet + 16, seq);
    WriteLittle<uint16_t>(packet + 18, has_ack ? ack : 0);
    WriteLittle<uint32_t>(packet + 20, has_ack ? ack_bits : 0);
}

// 使用 16 位无符号差计算从起点往前走多少个序号，例如从 65535 到 0 相距一步，供滑动窗口判定使用。
uint16_t Distance(uint16_t seq, uint16_t origin) {
    return static_cast<uint16_t>(seq - origin);
}

// 序号只有 16 位。刚收到 65535 时，下一个 0 的无符号距离是 1，应算作更新；差值恰好半圈时方向不明，快速通道不会将其作为新包交付。
bool Newer(uint16_t seq, uint16_t previous) {
    const uint16_t distance = Distance(seq, previous);
    return distance != 0 && distance < kHalfSequenceRange;
}

// 只有带分片标记的世界快照需要放行迟到的片。先核对外层长度和内层协议头，
// 再读紧跟消息类型的步号。完整校验和、分片合并仍由游戏会话负责。
uint16_t SnapshotChunkBit(const DatagramView& frame, uint32_t& tick, uint16_t& first_seq) {
    constexpr size_t outer = 4, envelope = 7, checksum = 4;
    if (frame.size < outer + envelope + sizeof(tick) + checksum) return 0;
    const auto tag = ReadLittle<uint16_t>(frame.payload);
    const size_t length = tag & kSnapshotLengthMask;
    if (tag == length || length < envelope + sizeof(tick) ||
        length > frame.size - outer - checksum) return 0;
    const auto* body = frame.payload + outer;
    // 魔数按可读字符顺序排列，其他整数均为小端序。
    for (unsigned i = 0; i < 4; ++i) {
        if (body[i] != static_cast<uint8_t>(kProtocolMagic >> (24 - i * 8))) return 0;
    }
    if (ReadLittle<uint16_t>(body + 4) != kProtocolVersion ||
        body[6] != static_cast<uint8_t>(WireMsgType::DeltaWorldSnapshot)) return 0;
    const auto index = (tag & ~kSnapshotMore) >> kSnapshotChunkShift;
    first_seq = static_cast<uint16_t>(frame.seq - index);
    tick = ReadLittle<uint32_t>(body + envelope);
    return static_cast<uint16_t>(1u << index);
}

// 握手控制包有固定长度，先检查长度才可按字段偏移读。例如请求含两个 64 位值，纯确认没有载荷。
bool ValidReliableSize(FrameKind kind, size_t size) {
    switch (kind) {
    case FrameKind::Data: return true;
    case FrameKind::Request: return size == 16;
    case FrameKind::Accept: return size == 3;
    case FrameKind::Reject: return size == 2;
    case FrameKind::BuildingSync: return size == 1 + kMaxBuildings * sizeof(uint64_t);
    case FrameKind::Ack: return size == 0;
    }
    return false;
}

} // namespace

// 对开场请求（序号 0）直接答复，不创建玩家会话。若答复丢包，客户端重发请求后仍会收到拒绝。
std::array<uint8_t, kTrackBHeaderBytes + 2> RejectUnavailableToken(uint64_t connection) {
    std::array<uint8_t, kTrackBHeaderBytes + 2> packet;
    WriteHeader(packet.data(), NetChannel::ReliableOrdered, FrameKind::Reject, connection, 0, true, 0, 0);
    packet[kTrackBHeaderBytes] = static_cast<uint8_t>(FrameKind::Reject);
    packet[kTrackBHeaderBytes + 1] = static_cast<uint8_t>(HandshakeRejectReason::InvalidToken);
    return packet;
}

// 只有可靠通道中编号零、没有夹带确认的 Request 可创建新会话。这样普通数据即便来自新地址也不会凭空占用槽位。
bool DatagramView::IsOpeningRequest() const {
    return channel == NetChannel::ReliableOrdered && kind == FrameKind::Request && seq == 0 &&
           !has_ack;
}

// 检查协议、连接编号、通道、消息种类和长度，再输出视图。payload 直接指向调用者的字节，若需跨轮保留，接收方必须复制。
bool DecodeDatagram(const uint8_t* bytes, size_t size, DatagramView& out) {
    if (size < kTrackBHeaderBytes || size > kMaxPacketBytes ||
        ReadLittle<uint32_t>(bytes) != kProtocolMagic ||
        ReadLittle<uint16_t>(bytes + 4) != kProtocolVersion ||
        bytes[6] > static_cast<uint8_t>(NetChannel::UnreliableFast)) {
        return false;
    }
    DatagramView value{
        static_cast<NetChannel>(bytes[6]), static_cast<FrameKind>(bytes[7] & 0x7f),
        ReadLittle<uint64_t>(bytes + 8), ReadLittle<uint16_t>(bytes + 16),
        ReadLittle<uint16_t>(bytes + 18), ReadLittle<uint32_t>(bytes + 20),
        (bytes[7] & kHasAck) != 0, bytes + kTrackBHeaderBytes, size - kTrackBHeaderBytes
    };
    if (value.connection == 0 || (!value.has_ack && (value.ack != 0 || value.ack_bits != 0))) {
        return false;
    }
    if (value.channel == NetChannel::UnreliableFast) {
        if (value.kind != FrameKind::Data || value.has_ack) {
            return false;
        }
    } else if (!ValidReliableSize(value.kind, value.size) ||
               (value.kind == FrameKind::Ack && (!value.has_ack || value.seq != 0)) ||
               (value.kind == FrameKind::Request && !value.IsOpeningRequest())) {
        return false;
    }
    if (value.kind == FrameKind::Accept || value.kind == FrameKind::Reject ||
        value.kind == FrameKind::BuildingSync) {
        if (value.payload[0] != static_cast<uint8_t>(value.kind)) {
            return false;
        }
    }
    out = value;
    return true;
}

// 回到空闲状态并清掉序号、待确认标记和接收槽占用位。复用 session 时旧包不能再借上一位玩家的状态获得交付。
void DualChannelSession::Reset() {
    // 只有认证成功的服务端会话才能归还自己的名额。拒绝重复登录时不能把在线玩家的令牌解锁。
    if (server_ && server_->roster_only && assigned_peer_ != kInvalidPeerId) {
        server_->redeemed[assigned_peer_ - 1] = false;
    }
    state_ = HandshakeState::Idle;
    server_ = nullptr;
    peer_ = kInvalidPeerId;
    assigned_peer_ = kInvalidPeerId;
    tx_base_ = 0;
    tx_count_ = 0;
    tx_seq_ = 0;
    rx_head_ = 0;
    rx_next_ = 0;
    rx_ack_bits_ = 0;
    rx_ack_valid_ = false;
    ack_pending_ = false;
    fast_tx_seq_ = 0;
    fast_rx_valid_ = false;
    chunk_mask_ = 0;
    for (auto& slot : rx_) {
        slot.occupied = false;
    }
}

// 客户端总是向 peer 0 发请求。令牌和地图校验值先复制入可靠队列，直到后续 Poll 才真正运送，故 Start 返回时可能还没有发出任何字节。
void DualChannelSession::StartClient(uint64_t connection, const ClientHandshake& settings) {
    Reset();
    connection_ = connection;
    peer_ = kServerPeerId;
    state_ = HandshakeState::Connecting;
    std::array<uint8_t, 16> request;
    WriteLittle(request.data(), settings.connect_token);
    WriteLittle(request.data() + 8, settings.map_crc64);
    Enqueue(FrameKind::Request, request.data(), request.size());
}

// 服务端在看到合法开场请求后才初始化单个玩家的会话，以收到的连接编号匹配后续帧，在 HandleRequest 中再决定能否加入。
void DualChannelSession::StartServer(PeerId peer, uint64_t connection,
                                     const ServerHandshake& settings) {
    Reset();
    connection_ = connection;
    peer_ = peer;
    // 握手配置由 TransportCore 持有，各会话共用授权表、在线占用标志和建筑掩码。
    server_ = &settings;
    state_ = HandshakeState::Connecting;
}

bool DualChannelSession::Enqueue(FrameKind kind, const uint8_t* bytes, size_t size) {
    if (tx_count_ == kTxCapacity) {
        return false;
    }
    // 先把可靠消息的字节复制进会话自己的固定槽。握手构造时使用的局部数组离开作用域后，Poll 仍能从这里取出原内容发送或重发。
    auto& slot = tx_[(tx_base_ + tx_count_) % kTxCapacity];
    slot.message.kind = kind;
    slot.message.size = static_cast<uint16_t>(size);
    if (size != 0) {
        std::memcpy(slot.message.bytes.data(), bytes, size);
    }
    slot.sent = false;
    slot.acked = false;
    ++tx_count_;
    return true;
}

bool DualChannelSession::Emit(FrameKind kind, NetChannel ch, uint16_t seq, const uint8_t* bytes,
                              size_t size, uint64_t now_us, SessionIo& io) {
    std::array<uint8_t, kMaxPacketBytes> packet;
    // 回传可靠包时可以顺带携带接收确认，省去一次单独发送。快速通道不含该确认；如果一直没有可靠数据可回，Poll 会按条件补发纯确认包。
    const bool has_ack = ch == NetChannel::ReliableOrdered && rx_ack_valid_ &&
                         kind != FrameKind::Request;
    WriteHeader(packet.data(), ch, kind, connection_, seq, has_ack, rx_ack_, rx_ack_bits_);
    if (size != 0) {
        std::memcpy(packet.data() + kTrackBHeaderBytes, bytes, size);
    }
    if (!io.Emit(peer_, packet.data(), kTrackBHeaderBytes + size, now_us)) {
        return false;
    }
    if (has_ack) {
        ack_pending_ = false;
    }
    return true;
}

// 仅已连通且长度合法才接收业务消息。可靠消息先排队，快速消息立即尝试发送并在成功时递增自己的序号，两个序列互不影响。
bool DualChannelSession::Send(NetChannel ch, const uint8_t* bytes, size_t size, uint64_t now_us,
                              SessionIo& io) {
    if (state_ != HandshakeState::Connected || size > kTrackBMaxPayload ||
        (size != 0 && bytes == nullptr)) {
        return false;
    }
    if (ch == NetChannel::ReliableOrdered) {
        return Enqueue(FrameKind::Data, bytes, size);
    }
    if (ch != NetChannel::UnreliableFast ||
        !Emit(FrameKind::Data, ch, fast_tx_seq_, bytes, size, now_us, io)) {
        return false;
    }
    ++fast_tx_seq_;
    return true;
}

// ack 确认一个可靠包，bits 的最低位确认 ack 之前一个包，依此可回报前 32 包。单个包可先标为已收，队首先后连续确认才释放空间。
void DualChannelSession::ApplyAck(uint16_t ack, uint32_t bits) {
    const size_t count = std::min(tx_count_, kReliableWindow);
    for (size_t i = 0; i < count; ++i) {
        auto& slot = tx_[(tx_base_ + i) % kTxCapacity];
        const auto seq = static_cast<uint16_t>(tx_seq_ + i);
        // 例如 ack=105，位图最低三位为 101（二进制），说明 105、104、102 已收到。103 的位为零，发送方保留该槽，等到超时再重传。
        const auto behind = Distance(ack, seq);
        if (slot.sent && (behind == 0 ||
                          (behind <= 32 && (bits & (uint32_t{1} << (behind - 1)))))) {
            slot.acked = true;
        }
    }
    while (tx_count_ != 0 && tx_[tx_base_].acked) {
        tx_base_ = (tx_base_ + 1) % kTxCapacity;
        --tx_count_;
        ++tx_seq_;
    }
}

// 本端每收到一个可靠包，就把它记进接收窗口。较新序号使位图整体移动，迟到的旧序号只需补上其对应的一位。
void DualChannelSession::TrackAck(uint16_t seq) {
    if (!rx_ack_valid_) {
        rx_ack_ = seq;
        rx_ack_valid_ = true;
    } else if (Newer(seq, rx_ack_)) {
        const uint16_t shift = Distance(seq, rx_ack_);
        rx_ack_bits_ = shift < 32 ? rx_ack_bits_ << shift : 0;
        if (shift <= 32) {
            rx_ack_bits_ |= uint32_t{1} << (shift - 1);
        }
        rx_ack_ = seq;
    } else {
        const uint16_t behind = Distance(rx_ack_, seq);
        if (behind != 0 && behind <= 32) {
            rx_ack_bits_ |= uint32_t{1} << (behind - 1);
        }
    }
    ack_pending_ = true;
}

// 例如第 2 片先到，第 1 片的序号会更小。若两片来自同一步、同一组且尚未交付过，
// 就把第 1 片也交给游戏会话。记录的最新序号只向前走，旧帧和重复包仍然丢弃。
bool DualChannelSession::AcceptFast(const DatagramView& frame) {
    uint32_t tick = 0;
    uint16_t first = 0;
    const uint16_t bit = server_ ? 0 : SnapshotChunkBit(frame, tick, first);
    const bool same = bit && chunk_mask_ && tick == chunk_tick_ && first == chunk_first_seq_;
    if (!fast_rx_valid_ || Newer(frame.seq, fast_rx_seq_)) {
        fast_rx_valid_ = true;
        fast_rx_seq_ = frame.seq;
        if (!same) {
            chunk_mask_ = 0;
            chunk_tick_ = tick;
            chunk_first_seq_ = first;
        }
    } else if (!same || (chunk_mask_ & bit)) {
        return false;
    }
    chunk_mask_ |= bit;
    return true;
}

// 先核对连接编号。快速通道按新旧筛选，可靠通道先处理对端确认，再将窗口内新收到的消息缓存到对应序号位置。
void DualChannelSession::Receive(const DatagramView& frame, uint64_t now_us, SessionIo& io) {
    if (state_ == HandshakeState::Idle || frame.connection != connection_) {
        return;
    }
    if (frame.channel == NetChannel::UnreliableFast) {
        if (state_ == HandshakeState::Connected) {
            if (!AcceptFast(frame)) {
                ++io.Counters().fast_stale_packets;
                return;
            }
            ++io.Counters().fast_fresh_packets;
            io.Deliver(peer_, frame.channel, frame.payload, frame.size);
        }
        return;
    }
    if (frame.has_ack) {
        ApplyAck(frame.ack, frame.ack_bits);
    }
    if (frame.kind == FrameKind::Ack) {
        return;
    }
    const uint16_t offset = Distance(frame.seq, rx_next_);
    if (offset >= kReliableWindow) {
        if (offset > kHalfSequenceRange) {
            ack_pending_ = true;
        }
        return;
    }

    // 例如期望序号 7 时先收到 8，把 8 放在队头后面并确认已收到。等 7 补来后，DrainReceived 才按 7、8 的顺序交给应用，避免入场数据先后颠倒。
    auto& slot = rx_[(rx_head_ + offset) % kReliableWindow];
    if (!slot.occupied) {
        slot.message.kind = frame.kind;
        slot.message.size = static_cast<uint16_t>(frame.size);
        if (frame.size != 0) {
            std::memcpy(slot.message.bytes.data(), frame.payload, frame.size);
        }
        slot.occupied = true;
    }
    TrackAck(frame.seq);
    DrainReceived(now_us, io);
}

// 握手成功分两条可靠消息交付：先告知分配的编号，再给出当前建筑掩码。地图不一致时不能用不同的地形共同模拟本局。
void DualChannelSession::HandleRequest(const Message& msg, uint64_t now_us) {
    const uint64_t token = ReadLittle<uint64_t>(msg.bytes.data());
    const uint64_t map = ReadLittle<uint64_t>(msg.bytes.data() + 8);
    const bool valid_token = server_->roster_only
        ? token != 0 && token == server_->slot_tokens[peer_ - 1] && !server_->redeemed[peer_ - 1]
        : token == server_->connect_token;
    if (!valid_token || map != server_->map_crc64) {
        const auto reason = !valid_token ? HandshakeRejectReason::InvalidToken
                                                           : HandshakeRejectReason::MapMismatch;
        const uint8_t reject[]{static_cast<uint8_t>(FrameKind::Reject), static_cast<uint8_t>(reason)};
        Enqueue(FrameKind::Reject, reject, sizeof(reject));
        state_ = HandshakeState::Rejected;
        rejected_at_ = now_us;
        return;
    }

    std::array<uint8_t, 3> accept{static_cast<uint8_t>(FrameKind::Accept)};
    WriteLittle(accept.data() + 1, peer_);
    Enqueue(FrameKind::Accept, accept.data(), accept.size());

    std::array<uint8_t, 1 + kMaxBuildings * sizeof(uint64_t)> sync;
    sync[0] = static_cast<uint8_t>(FrameKind::BuildingSync);
    for (size_t i = 0; i < kMaxBuildings; ++i) {
        WriteLittle(sync.data() + 1 + i * sizeof(uint64_t), server_->building_alive_masks[i]);
    }
    Enqueue(FrameKind::BuildingSync, sync.data(), sync.size());
    if (server_->roster_only) server_->redeemed[peer_ - 1] = true;
    assigned_peer_ = peer_;
    state_ = HandshakeState::Connected;
}

// 数据和握手消息共用可靠的接收序列。客户端先收 0 号 Accept 才保存分配的编号，随后收 1 号 BuildingSync 才进入 Connected。
// 返回 false 表示上层暂时放不下，调用者保留队首。已经处理或可以忽略的消息返回 true，允许序号继续前进。
bool DualChannelSession::HandleReliable(const Message& msg, uint64_t now_us, SessionIo& io) {
    const auto deliver = [&] {
        return io.Deliver(peer_, NetChannel::ReliableOrdered, msg.bytes.data(), msg.size);
    };
    if (msg.kind == FrameKind::Data) {
        return state_ != HandshakeState::Connected || deliver();
    }
    if (state_ != HandshakeState::Connecting) {
        return true;
    }
    if (server_ != nullptr) {
        if (msg.kind == FrameKind::Request) {
            HandleRequest(msg, now_us);
        }
        return true;
    }
    if (msg.kind == FrameKind::Reject && rx_next_ == 0) {
        if (!deliver()) {
            return false;
        }
        state_ = HandshakeState::Rejected;
    } else if (msg.kind == FrameKind::Accept && rx_next_ == 0) {
        const auto assigned = ReadLittle<PeerId>(msg.bytes.data() + 1);
        if (assigned == kServerPeerId || assigned > kMaxPlayers) {
            return true;
        }
        if (!deliver()) {
            return false;
        }
        assigned_peer_ = assigned;
    } else if (msg.kind == FrameKind::BuildingSync && rx_next_ == 1 &&
               assigned_peer_ != kInvalidPeerId) {
        if (!deliver()) {
            return false;
        }
        state_ = HandshakeState::Connected;
    }
    return true;
}

// 按预期的下一序号交付，先收到的后续包暂存。上层接收队列满时保留当前格，下一次 Poll 仍可继续交付。
void DualChannelSession::DrainReceived(uint64_t now_us, SessionIo& io) {
    while (rx_[rx_head_].occupied && HandleReliable(rx_[rx_head_].message, now_us, io)) {
        rx_[rx_head_].occupied = false;
        rx_head_ = (rx_head_ + 1) % kReliableWindow;
        ++rx_next_;
    }
}

// 每轮只看窗口内尚未确认的消息，首次发送后等待超时才重传。多次重传会逐步延长等待并设上限，避免丢包时反复占用带宽。
void DualChannelSession::Poll(uint64_t now_us, SessionIo& io) {
    DrainReceived(now_us, io);
    if (server_ != nullptr && state_ == HandshakeState::Rejected &&
        (tx_count_ == 0 || now_us - rejected_at_ >= kRejectHoldUs)) {
        Reset();
        return;
    }
    const size_t count = std::min(tx_count_, kReliableWindow);
    for (size_t i = 0; i < count; ++i) {
        auto& slot = tx_[(tx_base_ + i) % kTxCapacity];
        if (slot.acked || (slot.sent && now_us - slot.sent_at < slot.rto)) {
            continue;
        }
        const auto seq = static_cast<uint16_t>(tx_seq_ + i);
        const auto& msg = slot.message;
        if (!Emit(msg.kind, NetChannel::ReliableOrdered, seq, msg.bytes.data(), msg.size, now_us, io)) {
            break;
        }
        // 首次成功发送后，超时等待从 200 毫秒起；每次成功重发后依次等待 400、800 毫秒，最终封顶 1 秒。这里的等待是比较时间戳，线程仍可推进其他网络与游戏工作。
        if (slot.sent) {
            ++io.Counters().reliable_retransmissions;
            slot.rto = std::min(slot.rto * 2, kMaxRtoUs);
        } else {
            slot.rto = kInitialRtoUs;
            slot.sent = true;
        }
        slot.sent_at = now_us;
    }
    // 必须让拒绝消息本身确认请求，否则客户端可能先收到单独的确认包，误以为无需再等答复。
    if (ack_pending_ && (server_ == nullptr || state_ != HandshakeState::Rejected)) {
        Emit(FrameKind::Ack, NetChannel::ReliableOrdered, 0, nullptr, 0, now_us, io);
    }
}

} // namespace bf::net::track_b
