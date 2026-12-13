#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#endif

#include "udp_client_link.hpp"
#include "game_session.hpp"
#include "native_udp_backend.hpp"

#include <array>
#include <chrono>

namespace bf::net {
namespace {
// 把单调时钟统一换成微秒传给后端。重传和超时只依赖时间差，本机调整日期或时区不会直接改变它们。
uint64_t MonotonicMicros() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct ResolvedHost {
    char address[INET6_ADDRSTRLEN]{};
    bool ipv6 = false;
    uint32_t scope = 0;
};

// 只在建立连接时查一次地址。字符串视图可能没有结尾的零，必须先复制，再交给系统解析。
// 目前独服默认监听 IPv4，因此双栈域名优先用 IPv4。只有 IPv6 时保留其网卡编号。
ResolvedHost ResolveHost(std::string_view host) {
    if (host.starts_with('[') && host.ends_with(']')) host = host.substr(1, host.size() - 2);
    char name[256]{};
    if (host.empty() || host.size() >= sizeof(name) || host.find('\0') != host.npos) return {};
    host.copy(name, host.size());
#ifdef _WIN32
    // 此时原生后端还没构造，查询也需要单独初始化一次 Winsock。
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return {};
#endif
    ResolvedHost result;
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    addrinfo* list = nullptr;
    if (getaddrinfo(name, nullptr, &hints, &list) == 0) {
        for (const auto* entry = list; entry; entry = entry->ai_next) {
            if (!entry->ai_addr) continue;
            ResolvedHost candidate;
            if (entry->ai_family == AF_INET && entry->ai_addrlen >= sizeof(sockaddr_in)) {
                const auto& addr = *reinterpret_cast<const sockaddr_in*>(entry->ai_addr);
                if (!inet_ntop(AF_INET, &addr.sin_addr, candidate.address, sizeof(candidate.address))) continue;
                result = candidate;
                break;
            }
            if (!result.ipv6 && entry->ai_family == AF_INET6 && entry->ai_addrlen >= sizeof(sockaddr_in6)) {
                const auto& addr = *reinterpret_cast<const sockaddr_in6*>(entry->ai_addr);
                if (!inet_ntop(AF_INET6, &addr.sin6_addr, candidate.address, sizeof(candidate.address))) continue;
                candidate.ipv6 = true;
                candidate.scope = addr.sin6_scope_id;
                result = candidate;
            }
        }
        freeaddrinfo(list);
    }
#ifdef _WIN32
    WSACleanup();
#endif
    return result;
}
}

static_assert(kGameConnectToken == SIM_DEFAULT_CONNECT_TOKEN);
// session 负责握手结果、输入和快照的含义，io 负责通过 UDP 套接字运送字节。本地绑定端口 0，让系统分配一个临时端口。
struct UdpClientLink::Impl {
    GameClientSession session;
    NativeUdpBackend io;
    struct SentInput {
        uint32_t tick = 0;
        uint64_t time_us = 0;
    };
    std::array<SentInput, 128> sent_inputs{};
    float rtt_ms = -1.0f;

    // 用快照里的输入确认号，找到发出这条指令时的本机时间，与本轮轮询开始的时间相减。样本含上行、服务器处理及等快照、下行和客户端等轮询的时间。
    void ObserveAck(const SimWorldSnapshot* snapshot, uint64_t now_us) {
        if (!snapshot || !snapshot->ack_client_tick_for_receiver) return;
        const uint32_t ack = snapshot->ack_client_tick_for_receiver;
        auto& sent = sent_inputs[ack % sent_inputs.size()];
        // 例如输入 17 和 145 都映射到第 17 格。若格内已是 145，迟到的 17 就无法再准确计时，必须忽略。
        if (sent.tick != ack) return;
        const float sample_ms = static_cast<float>(now_us - sent.time_us) * 0.001f;
        // 先将微秒差换成毫秒。第一份样本直接作为估计，以后每次向新样本靠近八分之一（80 毫秒遇到 120 毫秒会更新为 85 毫秒）。
        rtt_ms = rtt_ms < 0.0f ? sample_ms : rtt_ms + (sample_ms - rtt_ms) * 0.125f;
        // 标记这条发送记录已消费。同一快照会被多次轮询，后续回包也可能重复同一确认号，都不能让这份旧样本再次计入。
        sent.tick = 0;
    }

    // 按解析结果选择相同版本的本地通配地址。若解析失败，空地址会让后端保持关闭。
    Impl(const ResolvedHost& host, uint16_t port, uint64_t token, uint64_t crc)
        : session(crc), io({host.ipv6 ? "::" : "0.0.0.0", 0},
                          {host.address, port, host.scope}, {token, crc}) {}
};

// 将原生 UDP 后端与玩家会话保存在同一份私有实现中，调用方只需持有这个链路对象。
UdpClientLink::UdpClientLink(std::string_view host, uint16_t port, uint64_t token, uint64_t crc)
    : impl_(std::make_unique<Impl>(ResolveHost(host), port, token, crc)) {}
UdpClientLink::~UdpClientLink() = default;
// 仅检查本机套接字是否打开，登录被拒或仍在等建筑初始状态时也可能为真，业务就绪需看 Status。
bool UdpClientLink::IsOpen() const { return impl_->io.IsOpen(); }
// 把服务端分配的模拟玩家槽位交给宿主，尚未分配时保留 UINT8_MAX，不能拿它索引角色数组。
uint8_t UdpClientLink::Slot() const { return impl_->session.Slot(); }
// 把套接字和握手的各自状态折叠成 C 接口能识别的四种结果。即使套接字已打开，也要等槽位与建筑掩码齐备才报告已连接。
SimClientNetState UdpClientLink::Status() const {
    // 会话里可能还保存着上次成功的握手和快照，断线后以底层当前状态为准。
    const auto state = impl_->io.State();
    if (state == HandshakeState::Idle || state == HandshakeState::TimedOut) return SIM_NET_OFFLINE;
    if (impl_->session.Rejected() || state == HandshakeState::Rejected) return SIM_NET_REJECTED;
    return state == HandshakeState::Connected && impl_->session.Connected()
        ? SIM_NET_CONNECTED : SIM_NET_CONNECTING;
}
// 返回 UDP 后端汇总的包数、字节数等流量统计。输入确认估算的往返时间另由 RttMs 提供。
TransportStats UdpClientLink::Stats() const { return impl_->io.GetStats(); }
// 只返回现有估计，不主动发探测包。刚建连但还没有可匹配的输入确认时返回 -1。
float UdpClientLink::RttMs() const { return impl_->rtt_ms; }
// C 调用者通过 user 找回该 C++ 对象。接收回调先轮询网络，再借出当前状态的指针；发送回调把模拟输入交给会话编码。
SimClientNetHooks UdpClientLink::Hooks() {
    return {this, [](void* user, SimClientNetFrame* frame) {
        auto& link = *static_cast<UdpClientLink*>(user);
        auto& impl = *link.impl_;
        const auto now_us = MonotonicMicros();
        impl.session.Poll(impl.io, now_us);
        const auto* snapshot = impl.session.Latest();
        impl.ObserveAck(snapshot, now_us);
        *frame = {impl.session.Slot(), impl.session.InitialMasks(), snapshot};
        return link.Status();
    }, [](void* user, const SimInputCmd* cmd) {
        auto& impl = *static_cast<UdpClientLink*>(user)->impl_;
        const auto now_us = MonotonicMicros();
        if (!impl.session.SendInput(impl.io, *cmd, now_us)) return false;
        const auto tick = static_cast<uint32_t>(cmd->client_tick);
        // 只记此次成功交给会话发送的最新输入。包中顺带的旧指令保留原先的时间戳，不会因为被冗余携带而重新开始计时。
        impl.sent_inputs[tick % impl.sent_inputs.size()] = {tick, now_us};
        return true;
    }};
}

// 将会话里最近一份战术快照借给渲染或界面，首次成功接收前返回空，如需保存历史应复制内容。
const SimTacticalSnapshot* UdpClientLink::LatestTactical() const { return impl_->session.Tactical(); }
// 额外挂接的读取函数与基础轮询共用同一个 user 指针。取回的是会话内部的最新战术视图，模型中没有新的战术信息时可为空。
SimClientTacticalFetch UdpClientLink::TacticalFetch() {
    return [](void* user) { return static_cast<UdpClientLink*>(user)->LatestTactical(); };
}

} // namespace bf::net
