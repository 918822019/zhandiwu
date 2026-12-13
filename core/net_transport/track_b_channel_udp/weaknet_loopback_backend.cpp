#include "weaknet_loopback_backend.hpp"

#include "transport_detail.hpp"

namespace bf::net {
using namespace track_b;

class WeakNetLoopback::Impl {
public:
    struct Endpoint {
        TransportCore* core = nullptr;
        uint64_t epoch = 0;
    };

    using Lane = DelayLane<kPeerSlots>;

    // 注销端点并通知相应对端重置会话。服务器退出要通知所有客户端，单个客户端离开只需通知服务器，然后清理以退出者为目的的延迟队列。
    void Detach(PeerId peer) {
        endpoints[peer].core = nullptr;
        const auto reset = [peer, this](PeerId other) {
            if (auto* core = endpoints[other].core) {
                core->ResetPeer(peer);
            }
        };
        if (peer == kServerPeerId) {
            for (PeerId client = 1; client <= kMaxPlayers; ++client) {
                reset(client);
            }
        } else {
            reset(kServerPeerId);
        }
        for (auto& lane : lanes) {
            lane.Clear(peer);
        }
    }

    // 按传入时间挑出该端点已经到期的数据报，再核对端点代号；这样断开后重新占用同一 peer 编号不会继承上一连接的在途消息。
    void DeliverDue(PeerId peer, uint64_t now_us, TransportCore& receiver) {
        for (size_t i = lanes.size(); i != 0; --i) {
            auto& lane = lanes[i - 1];
            while (const auto* packet = lane.Peek(peer, now_us)) {
                const auto& source = endpoints[packet->source];
                if (source.core != nullptr && source.epoch == packet->source_epoch &&
                    endpoints[peer].epoch == packet->dest_epoch) {
                    receiver.CountPeerRx(packet->source, packet->size);
                    receiver.CountRx(packet->size);
                    DatagramView frame;
                    if (DecodeDatagram(packet->bytes.data(), packet->size, frame)) {
                        receiver.ReceiveDatagram(packet->source, frame, now_us);
                    }
                }
                lane.Pop(peer);
            }
        }
    }

    std::array<Endpoint, kPeerSlots> endpoints{};
    std::array<Lane, 2> lanes;
    uint64_t next_epoch = 1;
};

class WeakNetLoopbackBackend::Impl final : public TransportCore {
public:
    // 同一 fabric 中 peer 0 留给服务器；下面的客户端构造函数绑定另一个 peer。双方在 fabric 登记指向本端会话的指针及此次连接的代号。
    Impl(std::shared_ptr<WeakNetLoopback::Impl> fabric, const ServerHandshake& settings)
        : TransportCore(settings), fabric_(std::move(fabric)), self_(kServerPeerId), model_(self_) {
        Register(fabric_->next_epoch++);
    }

    // 客户端用此次登记的代号作为握手连接编号，并以自己的 peer 值区分弱网随机序列。同一配置测试多个客户端时，各端点不会总在相同一步丢包。
    Impl(std::shared_ptr<WeakNetLoopback::Impl> fabric, PeerId peer, uint64_t epoch,
         const ClientHandshake& settings)
        : TransportCore(settings, epoch), fabric_(std::move(fabric)), self_(peer), model_(self_) {
        Register(epoch);
    }

    // 销毁这一端时从共享回环网络注销，避免其他端继续把旧地址当成有效会话。
    ~Impl() override { fabric_->Detach(self_); }

    // 用调用者的时间先投递已到期的包，再驱动握手和重传。不需要系统线程或睡眠，测试可按固定步长推进两端。
    void Poll(uint64_t now_us) {
        BeginPoll(now_us);
        fabric_->DeliverDue(self_, now_us, *this);
        PollSessions(now_us);
    }

    // 改变本端下一次发送时取样的弱网模型，回环测试可以让两个方向采用不同延迟。
    void Configure(const WeakNetConfig& config) { model_.Configure(config); }

private:
    // 把自己的地址和这次连接的代号一起公布给共享 fabric。析构要走对称的 Detach，确保 fabric 不会长期保留已销毁对象的地址。
    void Register(uint64_t epoch) { fabric_->endpoints[self_] = {this, epoch}; }

    // 模拟发送只在内存中复制字节。目标不存在或延迟队列满返回失败；被弱网随机丢弃则计入统计并返回已接受发送。
    bool Emit(PeerId peer, const uint8_t* bytes, size_t size, uint64_t now_us) override {
        const auto& target = fabric_->endpoints[peer];
        if (target.core == nullptr) {
            return false;
        }

        const auto channel = static_cast<NetChannel>(bytes[6]);
        auto& lane = fabric_->lanes[static_cast<size_t>(channel)];
        if (lane.Full()) {
            return false;
        }

        const auto delay = model_.Plan(channel, now_us);
        if (!delay.drop) {
            lane.Push(peer, self_, peer, fabric_->endpoints[self_].epoch, target.epoch, bytes,
                      size, delay.due_us);
        }
        CountTx(peer, size, delay.drop);
        return true;
    }

    std::shared_ptr<WeakNetLoopback::Impl> fabric_;
    PeerId self_;
    WeakNetModel model_;
};

// 建立供多个模拟端点共享的内存网络。服务端与客户端须使用同一实例才能互发消息。
WeakNetLoopback::WeakNetLoopback() : impl_(std::make_shared<Impl>()) {}
WeakNetLoopback::~WeakNetLoopback() = default;

WeakNetLoopbackBackend::WeakNetLoopbackBackend(WeakNetLoopback& fabric,
                                               const ServerHandshake& settings) {
    // 一个 fabric 只留一个服务端位置。重复创建会得到未打开的对象，可通过 IsOpen 识别，无需占用其他槽。
    if (fabric.impl_->endpoints[kServerPeerId].core == nullptr) {
        impl_ = std::make_unique<Impl>(fabric.impl_, settings);
    }
}

WeakNetLoopbackBackend::WeakNetLoopbackBackend(WeakNetLoopback& fabric,
                                               const ClientHandshake& settings) {
    for (PeerId peer = 1; peer <= kMaxPlayers; ++peer) {
        // 为这个回环客户端挑第一个空槽，新代号用于隔离上一次占用者的滞留包。若所有槽都满了，impl_ 保持为空。
        if (fabric.impl_->endpoints[peer].core == nullptr) {
            const uint64_t epoch = fabric.impl_->next_epoch++;
            impl_ = std::make_unique<Impl>(fabric.impl_, peer, epoch, settings);
            break;
        }
    }
}

WeakNetLoopbackBackend::~WeakNetLoopbackBackend() = default;

// 使用调用方提供的微秒时间投递到期包并驱动本端会话；未创建成功的端点可安全跳过。
void WeakNetLoopbackBackend::Poll(uint64_t now_us) {
    if (impl_) {
        impl_->Poll(now_us);
    }
}

// 指定目标对端和通道，交给回环会话路径处理；即使返回成功，模拟延迟或丢包仍可能让对方无法立即读取。
bool WeakNetLoopbackBackend::Send(PeerId to_peer, NetChannel ch, const uint8_t* data,
                                  size_t len, uint64_t now_us) {
    return impl_ && impl_->SendPacket(to_peer, ch, data, len, now_us);
}

// 把收件箱中的一条完整业务消息复制给调用者。端点无效、无包或缓冲区太小时返回 false。
bool WeakNetLoopbackBackend::PopPacket(ReceivedPacket& meta, uint8_t* bytes, size_t capacity) {
    return impl_ && impl_->Pop(meta, bytes, capacity);
}

// 为本端发出方向配置弱网，适合可重复地模拟某个客户端上传输入时的抖动或丢包。
void WeakNetLoopbackBackend::SetWeakNetConfig(const WeakNetConfig& cfg) {
    if (impl_) {
        impl_->Configure(cfg);
    }
}

// 提取指定端点的累计流量；本地端点尚未建立时也可以查询，此时得到零值。
TransportStats WeakNetLoopbackBackend::GetPeerStats(PeerId peer) const {
    return impl_ ? impl_->GetPeerStats(peer) : TransportStats{};
}
// 获取本端所有对端合计的流量和滚动带宽，未建立端点时返回空统计。
TransportStats WeakNetLoopbackBackend::GetStats() const {
    return impl_ ? impl_->GetStats() : TransportStats{};
}

// 读取可靠通道与快速通道运行期间的事件计数，便于在没有真实网络的测试中检验重传或淘汰行为。
ChannelStats WeakNetLoopbackBackend::GetChannelStats() const {
    return impl_ ? impl_->ChannelCounters() : ChannelStats{};
}

// 把最新建筑位图交给服务端握手配置，以便晚加入者从正确的建筑状态开始；客户端调用不更新此配置。
void WeakNetLoopbackBackend::SetBuildingMasks(const uint64_t* masks, size_t count) {
    if (impl_) impl_->SetBuildingMasks(masks, count);
}

// 这里的“打开”指回环端点拥有有效实现，并不会检查远端是否在线或握手是否完成。
bool WeakNetLoopbackBackend::IsOpen() const { return impl_ != nullptr; }

// 读取指定对端的握手进度；回环端点未建立时报告 Idle，适合测试等待握手进入下一阶段。
HandshakeState WeakNetLoopbackBackend::State(PeerId peer) const {
    return impl_ ? impl_->State(peer) : HandshakeState::Idle;
}

// 暴露本端的传输编号，端点无效时使用 kInvalidPeerId，调用者不能把该值当作玩家槽。
PeerId WeakNetLoopbackBackend::AssignedPeer() const {
    return impl_ ? impl_->AssignedPeer() : kInvalidPeerId;
}

} // namespace bf::net
