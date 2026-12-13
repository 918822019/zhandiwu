#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "native_udp_backend.hpp"
#include "transport_detail.hpp"

#include <atomic>
#include <chrono>

namespace bf::net {
using namespace track_b;
namespace {

#ifdef _WIN32
using SocketHandle = SOCKET;
using AddressLength = int;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
using AddressLength = socklen_t;
constexpr SocketHandle kInvalidSocket = -1;
#endif

struct Address {
    sockaddr_storage storage{};
    AddressLength length = 0;

    // 发送或绑定时把已有地址借给套接字接口读取，指针仍指向这个对象里的地址存储。
    const sockaddr* Data() const { return reinterpret_cast<const sockaddr*>(&storage); }
    // 接收端向系统提供可写地址区，以便 recvfrom 等接口填入实际发送者的 IP 和端口。
    sockaddr* Data() { return reinterpret_cast<sockaddr*>(&storage); }
};

// 把调用者给的数字 IP 和端口写进系统要求的地址结构。支持 IPv4、IPv6，端口用网络字节序；过长或含零字符的字符串直接拒绝。
bool ParseAddress(UdpEndpoint endpoint, Address& address) {
    char text[INET6_ADDRSTRLEN]{};
    if (endpoint.address.empty() || endpoint.address.size() >= sizeof(text) ||
        endpoint.address.find('\0') != std::string_view::npos) {
        return false;
    }
    std::memcpy(text, endpoint.address.data(), endpoint.address.size());

    sockaddr_in ipv4{};
    if (inet_pton(AF_INET, text, &ipv4.sin_addr) == 1) {
        ipv4.sin_family = AF_INET;
        ipv4.sin_port = htons(endpoint.port);
        std::memcpy(&address.storage, &ipv4, sizeof(ipv4));
        address.length = sizeof(ipv4);
        return true;
    }
    sockaddr_in6 ipv6{};
    if (inet_pton(AF_INET6, text, &ipv6.sin6_addr) == 1) {
        ipv6.sin6_family = AF_INET6;
        ipv6.sin6_port = htons(endpoint.port);
        ipv6.sin6_scope_id = endpoint.scope_id;
        std::memcpy(&address.storage, &ipv6, sizeof(ipv6));
        address.length = sizeof(ipv6);
        return true;
    }
    return false;
}

// getsockname 返回的是系统实际绑定的地址，从中取出端口并换成本机整数。这样端口传 0 的客户端也能查询系统给它分配了哪个端口。
uint16_t Port(const Address& address) {
    if (address.storage.ss_family == AF_INET) {
        sockaddr_in ipv4;
        std::memcpy(&ipv4, &address.storage, sizeof(ipv4));
        return ntohs(ipv4.sin_port);
    }
    sockaddr_in6 ipv6;
    std::memcpy(&ipv6, &address.storage, sizeof(ipv6));
    return ntohs(ipv6.sin6_port);
}

// 路由必须区分同机不同端口的玩家，先比较地址族，再比较地址与端口。IPv6 还比较作用域编号，以免混淆不同接口上的链路本地地址。
bool SameAddress(const Address& left, const Address& right) {
    if (left.storage.ss_family != right.storage.ss_family) {
        return false;
    }
    if (left.storage.ss_family == AF_INET) {
        sockaddr_in a, b;
        std::memcpy(&a, &left.storage, sizeof(a));
        std::memcpy(&b, &right.storage, sizeof(b));
        return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
    }
    sockaddr_in6 a, b;
    std::memcpy(&a, &left.storage, sizeof(a));
    std::memcpy(&b, &right.storage, sizeof(b));
    return a.sin6_port == b.sin6_port && a.sin6_scope_id == b.sin6_scope_id &&
           std::memcmp(&a.sin6_addr, &b.sin6_addr, sizeof(a.sin6_addr)) == 0;
}

enum class SocketResult { Success, Retry, Error };

class UdpSocket {
public:
    // 套接字资源和对象共存亡。Windows 要先初始化 Winsock；析构时先关闭套接字，再撤销本对象成功执行的初始化。
    UdpSocket() {
#ifdef _WIN32
        WSADATA data;
        ready_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
#endif
    }
    // 只有本对象初始化 Winsock 成功时才与一次 WSACleanup 配对。多个端点并存时不会因为某个对象初始化失败而额外减少使用计数。
    ~UdpSocket() {
        Close();
#ifdef _WIN32
        if (ready_) {
            WSACleanup();
        }
#endif
    }

    // 按地址族创建 UDP 套接字，设置非阻塞和收发缓冲后才绑定端口。中途失败关闭句柄，上层可用 IsOpen 判断是否具备轮询条件。
    bool Open(const Address& address) {
        if (!ready_) {
            return false;
        }
        socket_ = socket(address.storage.ss_family, SOCK_DGRAM, IPPROTO_UDP);
        if (socket_ == kInvalidSocket) {
            return false;
        }

        constexpr int buffer_bytes = 1024 * 1024;
        const auto* buffer = reinterpret_cast<const char*>(&buffer_bytes);
        Address local;
        local.length = sizeof(local.storage);
        if (!Nonblocking() ||
            setsockopt(socket_, SOL_SOCKET, SO_RCVBUF, buffer, sizeof(buffer_bytes)) != 0 ||
            setsockopt(socket_, SOL_SOCKET, SO_SNDBUF, buffer, sizeof(buffer_bytes)) != 0 ||
            bind(socket_, address.Data(), address.length) != 0 ||
            getsockname(socket_, local.Data(), &local.length) != 0) {
            Close();
            return false;
        }
        port_ = Port(local);
        return true;
    }

    // 句柄有效只表示这个本地 UDP 套接字可用；远端是否完成握手需另查会话状态。
    bool IsOpen() const { return socket_ != kInvalidSocket; }
    // 返回绑定后记录的本地端口。当绑定请求指定端口 0 时，调用方由此取得系统分配的实际端口。
    uint16_t LocalPort() const { return port_; }

    // 一个数据报必须整体发送成功。系统暂时没缓冲或调用被打断时归类为 Retry，其他失败归为 Error，这个区分决定延迟队列是否保留它。
    SocketResult Send(const Address& target, const uint8_t* data, size_t size) {
#ifdef _WIN32
        const int n = sendto(socket_, reinterpret_cast<const char*>(data), static_cast<int>(size),
                             0, target.Data(), target.length);
        if (n == SOCKET_ERROR) {
            const int error = WSAGetLastError();
            return error == WSAEWOULDBLOCK || error == WSAEINTR || error == WSAENOBUFS
                       ? SocketResult::Retry : SocketResult::Error;
        }
#else
        const auto n = sendto(socket_, data, size, 0, target.Data(), target.length);
        if (n < 0) {
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ENOBUFS
                       ? SocketResult::Retry : SocketResult::Error;
        }
#endif
        return static_cast<size_t>(n) == size ? SocketResult::Success : SocketResult::Error;
    }

    // Return -1 when drained and -2 when the current datagram should be skipped.
    // 一次最多取一个数据报并填回发送地址。-1 让外层结束本次接收循环，-2 表示跳过当前项继续读；缓冲多留一字节以识别超长包。
    int Receive(Address& source, std::array<uint8_t, kMaxPacketBytes + 1>& data) {
        source.length = sizeof(source.storage);
#ifdef _WIN32
        const int n = recvfrom(socket_, reinterpret_cast<char*>(data.data()),
                               static_cast<int>(data.size()), 0, source.Data(), &source.length);
        if (n == SOCKET_ERROR) {
            const int error = WSAGetLastError();
            return error == WSAEMSGSIZE || error == WSAEINTR || error == WSAECONNRESET ? -2 : -1;
        }
#else
        const auto n = recvfrom(socket_, data.data(), data.size(), MSG_TRUNC,
                                source.Data(), &source.length);
        if (n < 0) {
            return errno == EINTR || errno == ECONNREFUSED ? -2 : -1;
        }
#endif
        return static_cast<int>(n);
    }

private:
    // 打开非阻塞标志后，队列空时 recvfrom 会立即返回。这样同一线程既能收包又能按固定步推进模拟，不会因某个玩家没有输入而停住。
    bool Nonblocking() {
#ifdef _WIN32
        u_long enabled = 1;
        return ioctlsocket(socket_, FIONBIO, &enabled) == 0;
#else
        const int current = fcntl(socket_, F_GETFL, 0);
        return current >= 0 && fcntl(socket_, F_SETFL, current | O_NONBLOCK) == 0;
#endif
    }

    // 只在句柄有效时调用平台对应的关闭函数，再立即标无效。初始化失败清理和对象析构可能先后进入此处，不会重复关闭同一套接字。
    void Close() {
        if (socket_ == kInvalidSocket) {
            return;
        }
#ifdef _WIN32
        closesocket(socket_);
#else
        close(socket_);
#endif
        socket_ = kInvalidSocket;
    }

    bool ready_ = true;
    SocketHandle socket_ = kInvalidSocket;
    uint16_t port_ = 0;
};

// 为新客户端生成非零连接编号。单调时钟与递增序列帮助区分几乎同时创建的两个会话；接入资格由另一套握手令牌验证。
uint64_t NextConnection() {
    static std::atomic<uint64_t> serial{0};
    const auto clock = std::chrono::steady_clock::now().time_since_epoch().count();
    const uint64_t id = static_cast<uint64_t>(clock) ^ (++serial * 0x9e3779b97f4a7c15ull);
    return id == 0 ? 1 : id;
}

} // namespace

class NativeUdpBackend::Impl final : public TransportCore {
public:
    // 服务器只需绑定本地监听地址，来自各客户端的远端地址在首次握手时填入路由表。构造失败留下关闭的套接字。
    Impl(UdpEndpoint bind, const ServerHandshake& settings)
        : TransportCore(settings), server_(true), model_(0) {
        Address local;
        if (ParseAddress(bind, local)) {
            socket_.Open(local);
        }
    }

    // 客户端已知唯一远端，先检查远端端口非零且本地、远端地址族匹配，再开始收发。路由表的服务端项固定在 peer 0。
    Impl(UdpEndpoint bind, UdpEndpoint remote, const ClientHandshake& settings,
         uint64_t connection = NextConnection())
        : TransportCore(settings, connection), server_(false), model_(1) {
        Address local;
        auto& target = routes_[kServerPeerId];
        if (remote.port != 0 && ParseAddress(remote, target.address) && ParseAddress(bind, local) &&
            target.address.storage.ss_family == local.storage.ss_family && socket_.Open(local)) {
            target.connection = connection;
        }
    }

    // 套接字采用非阻塞模式。每轮最多处理指定数量的数据报，本轮暂时收不到就回到模拟；随后还要处理超时、重传和到期的模拟延迟包。
    void Poll(uint64_t now_us) {
        if (!IsOpen() || timed_out_) {
            return;
        }
        // 首次轮询才有调用者的时钟。即使从未收到握手回应，也能在等待 15 秒后离线。
        auto& remote = routes_[kServerPeerId];
        if (!server_ && !remote.epoch) {
            remote.epoch = 1;
            remote.last_rx_us = now_us;
        }
        BeginPoll(now_us);
        FlushDue(now_us);

        std::array<uint8_t, kMaxPacketBytes + 1> bytes;
        Address source;
        // 每次 Poll 只从非阻塞套接字尝试读取有限个数据报，即使本机一直有包，后面的超时检查和会话重传也有机会运行。
        for (size_t i = 0; i < kDelayCapacity; ++i) {
            const int n = socket_.Receive(source, bytes);
            if (n == -1) {
                break;
            }
            if (n < 0) {
                continue;
            }
            const auto size = static_cast<size_t>(n);
            CountRx(size);
            DatagramView frame;
            if (DecodeDatagram(bytes.data(), size, frame)) {
                const PeerId peer = FindPeer(source, frame);
                if (server_ && peer == kServerPeerId) {
                    // 64 个名额都已预留时，借服务端自己的路由发出拒绝，不能覆盖任何在线连接。
                    // 代号使延迟队列里的旧答复不会误发到下一位来访者的地址。
                    remote.address = source;
                    ++remote.epoch;
                    const auto reject = RejectUnavailableToken(frame.connection);
                    Emit(kServerPeerId, reject.data(), reject.size(), now_us);
                } else if (peer != kInvalidPeerId) {
                    CountPeerRx(peer, size);
                    auto& route = routes_[peer];
                    // 启用入站弱网时先决定是丢掉还是安排稍后到达；入队时复制数据报，因为下一次套接字读取会覆盖当前缓冲区。未启用时可直接交给会话。
                    if (ingress_ && inbound_model_.Enabled()) {
                        const auto delay = inbound_model_.Plan(frame.channel, now_us);
                        auto& lane = (*ingress_)[static_cast<size_t>(frame.channel)];
                        if (!delay.drop && !lane.Full()) {
                            route.last_rx_us = now_us;
                            ++route.in_flight;
                            lane.Push(0, peer, 0, route.epoch, 0, bytes.data(), size, delay.due_us);
                        }
                    } else {
                        route.last_rx_us = now_us;
                        ReceiveDatagram(peer, frame, now_us);
                    }
                }
            }
        }

        if (ingress_) {
            for (auto& lane : *ingress_) {
                while (const auto* item = lane.Peek(0, now_us)) {
                    auto& route = routes_[item->source];
                    // 接收方向的模拟延迟也会跨越连接生命周期。例如 1 号玩家退出，另一个人占用 1 号时，旧包虽已到期也不能当成新连接的输入。此处先匹配代号再交付。
                    if (route.epoch == item->source_epoch) {
                        --route.in_flight;
                        DatagramView frame;
                        if (DecodeDatagram(item->bytes.data(), item->size, frame))
                            ReceiveDatagram(item->source, frame, now_us);
                    }
                    lane.Pop(0);
                }
            }
        }
        // 本机发包成功只表示系统接收了数据。只有收到对端发给本次连接的包，才可刷新超时起点。
        if (server_) {
            for (PeerId peer = 1; peer <= kMaxPlayers; ++peer) {
                if (State(peer) == HandshakeState::Connected &&
                    now_us - routes_[peer].last_rx_us >= kIdleTimeoutUs) {
                    ResetPeer(peer);
                    ++routes_[peer].epoch;
                    routes_[peer].in_flight = 0;
                }
            }
        } else if (State(kServerPeerId) != HandshakeState::Rejected &&
                   now_us - remote.last_rx_us >= kIdleTimeoutUs) {
            // 清除旧输入、快照和重传窗口。后续轮询保持离线，重新建链时会分配新的连接号。
            ResetPeer(kServerPeerId);
            timed_out_ = true;
            return;
        }
        PollSessions(now_us);
        FlushDue(now_us);
    }

    // 将底层套接字的可用状态提供给传输后端，供后端在发送之前快速判断。
    bool IsOpen() const { return socket_.IsOpen(); }
    // 服务端名额可复用，客户端则应向界面保留本次失联的原因。
    HandshakeState State(PeerId peer) const {
        return timed_out_ && peer == kServerPeerId ? HandshakeState::TimedOut : TransportCore::State(peer);
    }
    // 从已绑定的套接字取端口，供监听端公布地址或同机测试的客户端拨入。
    uint16_t LocalPort() const { return socket_.LocalPort(); }
    // 只有启用收包侧弱网时才申请延迟队列。它与出包侧设置独立，服务器因而能在本机模拟两段链路。
    void ConfigureIngress(const WeakNetConfig& cfg) {
        inbound_model_.Configure(cfg);
        if (inbound_model_.Enabled() && !ingress_) ingress_ = std::make_unique<Ingress>();
    }
    // 更新发包方向的延迟、抖动和丢包模型；收包方向由单独的 ConfigureIngress 设置。
    void Configure(const WeakNetConfig& cfg) { model_.Configure(cfg); }

private:
    // 一个 peer 的路由同时记录地址和连接标识。epoch 是本地使用的代号，槽位复用后旧延迟包即便到期，也不能投递给新玩家。
    struct Route {
        Address address;
        uint64_t epoch = 0;
        uint64_t connection = 0;
        uint64_t last_rx_us = 0;
        size_t in_flight = 0;
    };

    // 客户端只接受设定的服务器地址。服务器优先匹配已有连接，只有合法形式的开场请求才尝试占用空槽，名单模式另查令牌对应的槽位。
    PeerId FindPeer(const Address& source, const DatagramView& frame) {
        if (!server_) {
            const auto& remote = routes_[kServerPeerId];
            return remote.connection == frame.connection && SameAddress(source, remote.address)
                ? kServerPeerId : kInvalidPeerId;
        }

        PeerId idle = kInvalidPeerId;
        for (PeerId peer = 1; peer <= kMaxPlayers; ++peer) {
            if (State(peer) == HandshakeState::Idle && !routes_[peer].in_flight) {
                if (idle == kInvalidPeerId && !PeerReserved(peer)) {
                    idle = peer;
                }
            } else if (SameAddress(source, routes_[peer].address)) {
                return routes_[peer].connection == frame.connection ? peer : kInvalidPeerId;
            }
        }
        if (RosterOnly() && frame.IsOpeningRequest()) {
            const auto assigned = RosterPeer(frame);
            if (assigned != kInvalidPeerId) {
                if (State(assigned) != HandshakeState::Idle || routes_[assigned].in_flight)
                    return kInvalidPeerId;
                idle = assigned;
            } else if (idle == kInvalidPeerId) {
                // 令牌无效或正在使用，且没有普通空位可以暂存拒绝消息。
                return kServerPeerId;
            }
        }
        if (idle != kInvalidPeerId && frame.IsOpeningRequest()) {
            auto& route = routes_[idle];
            route.address = source;
            route.connection = frame.connection;
            ++route.epoch;
            return idle;
        }
        return kInvalidPeerId;
    }

    // 实际发送的分岔点。正常网络直接交给系统；启用弱网时按通道入延迟队列，模拟丢失也计入发送尝试，只有队列已满才立即反馈无法暂存。
    bool Emit(PeerId peer, const uint8_t* bytes, size_t size, uint64_t now_us) override {
        auto& route = routes_[peer];
        if (!model_.Enabled()) {
            if (socket_.Send(route.address, bytes, size) != SocketResult::Success) {
                return false;
            }
            CountTx(peer, size, false);
            return true;
        }

        const auto channel = static_cast<NetChannel>(bytes[6]);
        auto& lane = lanes_[static_cast<size_t>(channel)];
        if (lane.Full()) {
            return false;
        }
        const auto delay = model_.Plan(channel, now_us);
        if (!delay.drop) {
            lane.Push(0, 0, peer, 0, route.epoch, bytes, size, delay.due_us);
        }
        CountTx(peer, size, delay.drop);
        return true;
    }

    // 仅检查已到投递时间的包，先核对目的端代号以免发给复用该槽的新连接。系统暂时不可写时留下队首，下次 Poll 继续。
    void FlushDue(uint64_t now_us) {
        for (size_t i = lanes_.size(); i != 0; --i) {
            auto& lane = lanes_[i - 1];
            while (const auto* packet = lane.Peek(0, now_us)) {
                const auto& route = routes_[packet->dest];
                if (route.epoch == packet->dest_epoch &&
                    socket_.Send(route.address, packet->bytes.data(), packet->size) == SocketResult::Retry) {
                    break;
                }
                lane.Pop(0);
            }
        }
    }

    static constexpr uint64_t kIdleTimeoutUs = 15'000'000;
    const bool server_;
    bool timed_out_ = false;
    UdpSocket socket_;
    std::array<Route, kPeerSlots> routes_;
    std::array<DelayLane<1>, 2> lanes_;
    WeakNetModel model_;
    using Ingress = std::array<DelayLane<1>, 2>;
    std::unique_ptr<Ingress> ingress_;
    WeakNetModel inbound_model_{73};
};

// 用绑定地址和服务端握手参数创建监听一侧的后端，后续 Poll 才逐步接收客户端的开场请求。
NativeUdpBackend::NativeUdpBackend(UdpEndpoint bind, const ServerHandshake& settings)
    : impl_(std::make_unique<Impl>(bind, settings)) {}

// 客户端同时需要本地绑定地址和远端服务器地址，握手参数随连接交给内部会话。
NativeUdpBackend::NativeUdpBackend(UdpEndpoint bind, UdpEndpoint server, const ClientHandshake& settings)
    : impl_(std::make_unique<Impl>(bind, server, settings)) {}

NativeUdpBackend::~NativeUdpBackend() = default;

// 外部接口通过 Impl 使用上述套接字与会话逻辑。Send 交入一条业务消息，PopPacket 从已交付队列复制一条，均由调用 Poll 的同一线程操作。
void NativeUdpBackend::Poll(uint64_t now_us) { impl_->Poll(now_us); }

// 把一条指定通道的业务消息交给对应玩家会话。本地套接字未打开时立刻返回 false；成功也不代表远端已收到。
bool NativeUdpBackend::Send(PeerId to_peer, NetChannel ch, const uint8_t* data,
                            size_t len, uint64_t now_us) {
    return impl_->IsOpen() && impl_->SendPacket(to_peer, ch, data, len, now_us);
}

// 将一条已交付的消息复制到调用方缓冲区，同时写入发送者、通道和长度；缓冲区过小会保留消息供下次读取。
bool NativeUdpBackend::PopPacket(ReceivedPacket& meta, uint8_t* bytes, size_t capacity) {
    return impl_->Pop(meta, bytes, capacity);
}

// 单独模拟到达本机的链路，例如可以给服务端收包增加延迟，保持出包方向原样。
void NativeUdpBackend::SetInboundWeakNetConfig(const WeakNetConfig& cfg) { impl_->ConfigureIngress(cfg); }
// 改变从本机发出去的数据报所经历的弱网条件，和仅影响收包的配置分开。
void NativeUdpBackend::SetWeakNetConfig(const WeakNetConfig& cfg) { impl_->Configure(cfg); }
// 原生后端在构造时就创建 Impl，即使端口绑定失败也能查询统计。对端编号越界时得到全零。
TransportStats NativeUdpBackend::GetPeerStats(PeerId peer) const {
    return impl_->GetPeerStats(peer);
}
// 读取本地后端汇总的流量快照，其中包括所有对端的收发量和滚动时间窗口结果。
TransportStats NativeUdpBackend::GetStats() const { return impl_->GetStats(); }
// 复制通道级事件计数，例如重传与快速收件箱淘汰次数，便于区分它们和底层字节流量。
ChannelStats NativeUdpBackend::GetChannelStats() const { return impl_->ChannelCounters(); }
// 服务端将最新建筑存活位图复制到握手配置，供随后加入的玩家使用；已经连接者的变化由对局同步。
void NativeUdpBackend::SetBuildingMasks(const uint64_t* masks, size_t count) {
    impl_->SetBuildingMasks(masks, count);
}

// 供调用方检查本机 UDP 资源是否成功打开，仍需查询 State 才知道某个对端能否通信。
bool NativeUdpBackend::IsOpen() const { return impl_->IsOpen(); }
// 返回本机绑定端口，便于服务端发布实际监听地址；客户端的目的端口由构造参数单独给定。
uint16_t NativeUdpBackend::LocalPort() const { return impl_->LocalPort(); }
// 只有本地套接字可用才读取指定对端的握手进度；打开失败时对外报告 Idle。
HandshakeState NativeUdpBackend::State(PeerId peer) const {
    return IsOpen() ? impl_->State(peer) : HandshakeState::Idle;
}
// 取握手层保存的本端编号；服务端使用保留编号，客户端使用服务端给它分配的编号。
PeerId NativeUdpBackend::AssignedPeer() const { return impl_->AssignedPeer(); }

} // namespace bf::net
