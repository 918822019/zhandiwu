#include "gns_api_shim.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstring>

namespace {

constexpr uint64_t kRetryUs = 20'000;
constexpr uint64_t kReorderUs = 15'000;
constexpr uint64_t kConnectTimeoutUs = 10'000'000;
constexpr size_t kPayloadCapacity = 2048;
constexpr int kTimeoutReason = 5003;

struct Listener {
    HSteamListenSocket handle;
    SteamNetworkingIPAddr address;
    FnSteamNetConnectionStatusChanged callback;
};

struct Connection {
    HSteamNetConnection handle;
    HSteamNetConnection remote;
    HSteamListenSocket listener;
    HSteamNetPollGroup group;
    ESteamNetworkingConnectionState state;
    FnSteamNetConnectionStatusChanged callback;
    uint64_t started_us;
    uint64_t reliable_sent_to;
    uint64_t reliable_received;
    int64_t message_number;
};

struct Callback {
    FnSteamNetConnectionStatusChanged fn;
    SteamNetConnectionStatusChangedCallback_t event;
};

struct MessageSlot {
    SteamNetworkingMessage_t message;
    MessageSlot* next;
    uint64_t due_us;
    uint64_t seq;
    bool retry;
    uint8_t payload[kPayloadCapacity];
};

ISteamNetworkingSockets sockets;
ISteamNetworkingUtils utils;
std::array<Listener, 16> listeners{};
std::array<HSteamNetPollGroup, 16> groups{};
std::array<Connection, 256> connections{};
std::array<Callback, 2048> callbacks{};
size_t callback_front = 0;
size_t callback_count = 0;
std::array<MessageSlot, 4096> messages{};
MessageSlot* free_messages = nullptr;
MessageSlot* pending_head = nullptr;
MessageSlot* pending_tail = nullptr;
bf::net::gns_shim::Counters trace{};
std::array<float, 8> fake_config{};
uint64_t now_us = 0;
uint32_t prng = 0xC0FFEE01u;
uint32_t next_handle = 0;
uint16_t next_ephemeral_port = 30000;

// 测试后端把句柄与真实对象分开。下面两个查找函数分别扫描固定的连接表和监听表，句柄为零或已关闭都返回空。
Connection* FindConnection(HSteamNetConnection handle) {
    if (!handle) {
        return nullptr;
    }
    const auto it = std::find_if(connections.begin(), connections.end(), [handle](const Connection& entry) {
        return entry.handle == handle;
    });
    return it == connections.end() ? nullptr : &*it;
}

// 监听器有自己的句柄表，查不到就返回空。关闭监听、读取实际绑定的地址都用它确认对象是否仍然存在。
Listener* FindListener(HSteamListenSocket handle) {
    if (!handle) {
        return nullptr;
    }
    const auto it = std::find_if(listeners.begin(), listeners.end(), [handle](const Listener& entry) {
        return entry.handle == handle;
    });
    return it == listeners.end() ? nullptr : &*it;
}

// 取一个空槽并生成新句柄，记下监听方、回调和模拟时间。固定池没有空位时返回空，由调用者决定接入失败或等待超时。
Connection* OpenConnection(HSteamListenSocket listener, FnSteamNetConnectionStatusChanged callback) {
    const auto free = std::find_if(connections.begin(), connections.end(), [](const Connection& entry) {
        return !entry.handle;
    });
    if (free == connections.end()) {
        return nullptr;
    }
    *free = {};
    free->handle = ++next_handle;
    free->listener = listener;
    free->callback = callback;
    free->started_us = now_us;
    return &*free;
}

// 配置是键值数组，找出代表状态回调的那一项。未提供时仍可改变状态，只是 Transition 不会向回调队列投递事件。
FnSteamNetConnectionStatusChanged CallbackOption(int count, const SteamNetworkingConfigValue_t* options) {
    for (int index = 0; index < count; ++index) {
        if (options[index].key == k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged) {
            return reinterpret_cast<FnSteamNetConnectionStatusChanged>(options[index].value.ptr);
        }
    }
    return nullptr;
}

// 先把旧状态、新状态、原因和所属连接复制到待处理队列，再改当前状态。业务逻辑在 RunCallbacks 时收到通知，不会嵌套在这次写入里。
void Transition(Connection& connection, ESteamNetworkingConnectionState state, int reason = 0) {
    if (connection.callback) {
        assert(callback_count < callbacks.size());
        if (callback_count < callbacks.size()) {
            callbacks[(callback_front + callback_count++) % callbacks.size()] = {connection.callback,
                {connection.handle, {connection.listener, state, reason}, connection.state}};
        }
    }
    connection.state = state;
}

// 等待连接与已连接都算尚可关闭或报告故障。能否真正发送数据还要在发送函数里检查远端和已连接状态。
bool Live(const Connection& connection) {
    return connection.state == k_ESteamNetworkingConnectionState_Connected ||
           connection.state == k_ESteamNetworkingConnectionState_Connecting;
}

// 将测试配置的百分数变成一次可重放的随机判断。种子一致、调用次序一致时，丢包或乱序发生的位置也一致。
bool Chance(float percent) {
    if (percent <= 0.0f) {
        return false;
    }
    prng ^= prng << 13;
    prng ^= prng >> 17;
    prng ^= prng << 5;
    return prng % 10000u < static_cast<uint32_t>(percent * 100.0f);
}

// 内存后端用可重复的随机序列模拟丢包、延迟和乱序，填的是模拟时钟上的可交付时刻。测试推进时间即可触发事件。
bool SimulateAttempt(MessageSlot& slot) {
    if (Chance(fake_config[k_ESteamNetworkingConfig_FakePacketLoss_Send]) ||
        Chance(fake_config[k_ESteamNetworkingConfig_FakePacketLoss_Recv])) {
        ++trace.dropped_attempts;
        slot.due_us = now_us + kRetryUs;
        slot.retry = true;
        return false;
    }
    const float lag = fake_config[k_ESteamNetworkingConfig_FakePacketLag_Send] +
                      fake_config[k_ESteamNetworkingConfig_FakePacketLag_Recv];
    slot.due_us = now_us + static_cast<uint64_t>(lag * 1000.0f);
    if (Chance(fake_config[k_ESteamNetworkingConfig_FakePacketReorder_Send])) {
        slot.due_us += kReorderUs;
    }
    if (Chance(fake_config[k_ESteamNetworkingConfig_FakePacketReorder_Recv])) {
        slot.due_us += kReorderUs;
    }
    slot.retry = false;
    return true;
}

// 将用完的模拟消息槽放回空闲链表表头，下一次接收可直接复用已有内存。
void Recycle(MessageSlot* slot) {
    slot->next = free_messages;
    free_messages = slot;
}

// 消息从复用池借出，Release 把对应槽位归还空闲链表。把回收次数和接收次数对照，可以在测试中发现漏归还的消息。
void ReleaseMessage(SteamNetworkingMessage_t* message) {
    // The message is the first member of the standard-layout pool slot.
    auto* slot = reinterpret_cast<MessageSlot*>(message);
    ++trace.released;
    Recycle(slot);
}

// 从待投递链表摘除一个槽，必要时同时更新首尾指针，返回原后继供遍历继续。摘链本身不会回收负载，接收者可能还在读它。
MessageSlot* Unlink(MessageSlot* slot, MessageSlot* previous) {
    auto* next = slot->next;
    if (previous) {
        previous->next = next;
    } else {
        pending_head = next;
    }
    if (slot == pending_tail) {
        pending_tail = previous;
    }
    return next;
}

// 断开时找出所有原本要送往此连接的消息，将其摘链后还给空闲池，避免旧连接残留消息长期占用固定容量。
void DiscardPending(HSteamNetConnection connection) {
    MessageSlot* previous = nullptr;
    for (auto* slot = pending_head; slot;) {
        if (slot->message.m_conn == connection) {
            auto* discarded = slot;
            slot = Unlink(slot, previous);
            Recycle(discarded);
        } else {
            previous = slot;
            slot = slot->next;
        }
    }
}

// 按单连接或轮询组选出到期消息。可靠包还须轮到自己的序号；未到期或前面有缺口时继续查看其他消息。返回的每个对象都要由接收方 Release。
int Receive(HSteamNetConnection connection, HSteamNetPollGroup group,
            SteamNetworkingMessage_t** out, int limit) {
    int count = 0;
    MessageSlot* previous = nullptr;
    for (auto* slot = pending_head; slot && count < limit;) {
        auto* destination = FindConnection(slot->message.m_conn);
        const bool matches = destination && (group ? destination->group == group : destination->handle == connection);
        const bool reliable = (slot->message.m_nFlags & k_nSteamNetworkingSend_Reliable) != 0;
        if (matches && slot->due_us <= now_us) {
            if (slot->retry) {
                ++trace.reliable_retries;
                SimulateAttempt(*slot);
            }
            if (!slot->retry && slot->due_us <= now_us &&
                (!reliable || slot->seq == destination->reliable_received)) {
                if (reliable) {
                    ++destination->reliable_received;
                }
                out[count++] = &slot->message;
                ++trace.received;
                slot = Unlink(slot, previous);
                continue;
            }
        }
        previous = slot;
        slot = slot->next;
    }
    return count;
}

// 这里只查内存中的监听表，不向操作系统绑定端口。同进程测试里用它防止两个模拟监听者占同一个端口。
bool PortInUse(uint16_t port) {
    return std::any_of(listeners.begin(), listeners.end(), [port](const Listener& entry) {
        return entry.handle && entry.address.m_port == port;
    });
}

} // namespace

// 先按 IPv6 解析，失败再试数字 IPv4；后者存为 16 字节 IPv4 映射地址。端口另设，此处不负责域名解析。
bool SteamNetworkingIPAddr::ParseString(const char* address) {
    m_port = 0;
    if (address && inet_pton(AF_INET6, address, ip) == 1) {
        return true;
    }
    uint8_t ipv4[4];
    if (!address || inet_pton(AF_INET, address, ipv4) != 1) {
        return false;
    }
    std::memset(ip, 0, sizeof(ip));
    ip[10] = ip[11] = 0xff;
    std::memcpy(ip + 12, ipv4, sizeof(ipv4));
    return true;
}

// 建立测试用的空网络环境。复位监听表、连接表、弱网设置和时钟，把预分配的消息槽逐个挂回空闲链表。
bool GameNetworkingSockets_Init(const SteamNetworkingIdentity*, SteamNetworkingErrMsg& error) {
    error[0] = '\0';
    listeners.fill({});
    groups.fill(0);
    connections.fill({});
    fake_config.fill(0.0f);
    callback_front = callback_count = 0;
    pending_head = pending_tail = free_messages = nullptr;
    for (auto& message : messages) {
        Recycle(&message);
    }
    prng = 0xC0FFEE01u;
    trace = {};
    now_us = 0;
    return true;
}

// 这是测试替身保留的库关闭入口，函数体为空；调用它本身不会重置模拟器计数或释放网络连接。
void GameNetworkingSockets_Kill() {}
// 提供与 GNS 第 12 版套接字接口兼容的入口，测试后端借到同一个模拟套接字对象。
ISteamNetworkingSockets* SteamNetworkingSockets_LibV12() { return &sockets; }
// 返回共享的第 4 版工具接口替身，与连接收发接口分开，用于配置和查询库级选项。
ISteamNetworkingUtils* SteamNetworkingUtils_LibV4() { return &utils; }

// 从监听表取得槽位。指定的端口被占用会失败，传零则在模拟临时端口范围内选空闲值，可用 GetListenSocketAddress 读回。
HSteamListenSocket ISteamNetworkingSockets::CreateListenSocketIP(const SteamNetworkingIPAddr& address,
        int count, const SteamNetworkingConfigValue_t* options) {
    const auto free = std::find_if(listeners.begin(), listeners.end(), [](const Listener& entry) {
        return !entry.handle;
    });
    if (free == listeners.end() || PortInUse(address.m_port)) {
        return k_HSteamListenSocket_Invalid;
    }
    *free = {++next_handle, address, CallbackOption(count, options)};
    if (!address.m_port) {
        do {
            if (next_ephemeral_port == 60000) {
                next_ephemeral_port = 30000;
            }
            ++next_ephemeral_port;
        } while (PortInUse(next_ephemeral_port));
        free->address.m_port = next_ephemeral_port;
    }
    return free->handle;
}

// 向调用者复制监听器保存的实际地址，临时端口也已经包含在内。输出指针为空或句柄已经关闭时返回失败。
bool ISteamNetworkingSockets::GetListenSocketAddress(HSteamListenSocket handle, SteamNetworkingIPAddr* address) {
    const auto* listener = FindListener(handle);
    if (!listener || !address) {
        return false;
    }
    *address = listener->address;
    return true;
}

// 关闭此监听器名下已创建的连接，再清空监听槽。失效句柄找不到所有者，因此直接返回 false。
bool ISteamNetworkingSockets::CloseListenSocket(HSteamListenSocket handle) {
    auto* listener = FindListener(handle);
    if (!listener) {
        return false;
    }
    for (const auto& connection : connections) {
        if (connection.handle && connection.listener == handle) {
            CloseConnection(connection.handle, 1000, nullptr, false);
        }
    }
    *listener = {};
    return true;
}

// 在同一进程内按地址和端口找监听者，分别建立客户端和服务端记录，并用 remote 句柄互相关联。没有匹配监听器也先返回客户端句柄，后续用模拟时钟触发超时。
HSteamNetConnection ISteamNetworkingSockets::ConnectByIPAddress(const SteamNetworkingIPAddr& address,
        int count, const SteamNetworkingConfigValue_t* options) {
    auto* client = OpenConnection(k_HSteamListenSocket_Invalid, CallbackOption(count, options));
    if (!client) {
        return k_HSteamNetConnection_Invalid;
    }
    Transition(*client, k_ESteamNetworkingConnectionState_Connecting);
    static constexpr uint8_t any_v6[16]{};
    static constexpr uint8_t any_v4[16]{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 0, 0};
    for (const auto& listener : listeners) {
        if (listener.handle && listener.address.m_port == address.m_port &&
            (std::memcmp(listener.address.ip, address.ip, sizeof(address.ip)) == 0 ||
             std::memcmp(listener.address.ip, any_v6, sizeof(any_v6)) == 0 ||
             (std::memcmp(listener.address.ip, any_v4, sizeof(any_v4)) == 0 &&
              std::memcmp(address.ip, any_v4, 12) == 0))) {
            auto* server = OpenConnection(listener.handle, listener.callback);
            if (server) {
                client->remote = server->handle;
                server->remote = client->handle;
                Transition(*server, k_ESteamNetworkingConnectionState_Connecting);
            }
            break;
        }
    }
    return client->handle;
}

// 仅接受属于监听端且两侧仍在 Connecting 的连接。成功同时更新两侧底层状态，应用层令牌由 GNS 适配器稍后另行核验。
EResult ISteamNetworkingSockets::AcceptConnection(HSteamNetConnection handle) {
    auto* server = FindConnection(handle);
    if (!server || !server->listener) {
        return k_EResultInvalidParam;
    }
    auto* client = FindConnection(server->remote);
    if (!client || server->state != k_ESteamNetworkingConnectionState_Connecting ||
        client->state != k_ESteamNetworkingConnectionState_Connecting) {
        return k_EResultInvalidState;
    }
    Transition(*server, k_ESteamNetworkingConnectionState_Connected);
    Transition(*client, k_ESteamNetworkingConnectionState_Connected);
    return k_EResultOK;
}

// 断开 remote 关联，清掉两侧待投递数据；仍在活动的对端会收到带原因的关闭通知。被主动关闭的一侧将自己的槽还给连接表。
bool ISteamNetworkingSockets::CloseConnection(HSteamNetConnection handle, int reason, const char*, bool) {
    auto* connection = FindConnection(handle);
    if (!connection) {
        return false;
    }
    auto* remote = FindConnection(connection->remote);
    if (remote) {
        remote->remote = k_HSteamNetConnection_Invalid;
        DiscardPending(remote->handle);
        if (Live(*remote)) {
            Transition(*remote, k_ESteamNetworkingConnectionState_ClosedByPeer, reason);
        }
    }
    DiscardPending(handle);
    *connection = {};
    return true;
}

// 轮询组使服务端能一次从多条连接取消息。新建时分配一个组句柄，固定表已满时返回无效句柄。
HSteamNetPollGroup ISteamNetworkingSockets::CreatePollGroup() {
    const auto free = std::find(groups.begin(), groups.end(), k_HSteamNetPollGroup_Invalid);
    if (free == groups.end()) {
        return k_HSteamNetPollGroup_Invalid;
    }
    *free = ++next_handle;
    return *free;
}

// 先清除属于本组的连接记录上的组号，再回收组句柄。连接仍可通过单连接接口接收。
bool ISteamNetworkingSockets::DestroyPollGroup(HSteamNetPollGroup group) {
    const auto it = std::find(groups.begin(), groups.end(), group);
    if (!group || it == groups.end()) {
        return false;
    }
    for (auto& connection : connections) {
        if (connection.group == group) {
            connection.group = k_HSteamNetPollGroup_Invalid;
        }
    }
    *it = k_HSteamNetPollGroup_Invalid;
    return true;
}

// 有效连接可加入已存在的组，传零则解除分组。收包时按这个关联决定某条消息能否由指定轮询组取出。
bool ISteamNetworkingSockets::SetConnectionPollGroup(HSteamNetConnection handle, HSteamNetPollGroup group) {
    auto* connection = FindConnection(handle);
    if (!connection || (group && std::find(groups.begin(), groups.end(), group) == groups.end())) {
        return false;
    }
    connection->group = group;
    return true;
}

// 模拟库只接受指定的两种发送模式。通过检查后借一个槽保存负载与收件方句柄，可靠消息还要按收件方记录递增序号。
EResult ISteamNetworkingSockets::SendMessageToConnection(HSteamNetConnection handle, const void* data,
        uint32_t size, int flags, int64_t* message_number) {
    auto* connection = FindConnection(handle);
    if (!connection || !Live(*connection)) {
        return k_EResultNoConnection;
    }
    if (!data || size > kPayloadCapacity ||
        (flags != k_nSteamNetworkingSend_Reliable && flags != k_nSteamNetworkingSend_UnreliableNoDelay)) {
        return k_EResultInvalidParam;
    }
    const bool reliable = flags == k_nSteamNetworkingSend_Reliable;
    auto* remote = FindConnection(connection->remote);
    if (!remote || connection->state != k_ESteamNetworkingConnectionState_Connected) {
        return reliable ? k_EResultInvalidState : k_EResultIgnored;
    }
    if (!free_messages) {
        return k_EResultLimitExceeded;
    }
    auto* slot = free_messages;
    free_messages = slot->next;
    if (message_number) {
        *message_number = ++connection->message_number;
    } else {
        ++connection->message_number;
    }
    if (reliable) {
        ++trace.reliable_sends;
        slot->seq = remote->reliable_sent_to++;
    } else {
        ++trace.no_delay_sends;
    }
    // 模拟链路丢包时，不可靠消息直接回收，发送调用依然成功；可靠消息留在待投递队列，之后到达重试时刻会再模拟一次。
    if (!SimulateAttempt(*slot) && !reliable) {
        Recycle(slot);
        return k_EResultOK;
    }
    slot->message = {slot->payload, static_cast<int>(size), remote->handle,
                     flags & k_nSteamNetworkingSend_Reliable, &ReleaseMessage};
    std::memcpy(slot->payload, data, size);
    slot->next = nullptr;
    if (pending_tail) {
        pending_tail->next = slot;
    } else {
        pending_head = slot;
    }
    pending_tail = slot;
    return k_EResultOK;
}

// 下面两种取包入口共享 Receive，分别按组或单连接过滤。无效句柄返回 -1，返回 0 则表示本轮还没有可交付消息。
int ISteamNetworkingSockets::ReceiveMessagesOnPollGroup(HSteamNetPollGroup group,
        SteamNetworkingMessage_t** messages_out, int limit) {
    if (!group || std::find(groups.begin(), groups.end(), group) == groups.end()) {
        return -1;
    }
    return Receive(0, group, messages_out, limit);
}

// 仅从指定连接取消息，limit 限制调用者数组能装的条数。找不到连接时以 -1 表示错误。
int ISteamNetworkingSockets::ReceiveMessagesOnConnection(HSteamNetConnection connection,
        SteamNetworkingMessage_t** messages_out, int limit) {
    return FindConnection(connection) ? Receive(connection, 0, messages_out, limit) : -1;
}

// 检查超过 10 秒仍在连接中的条目，再派发本轮开始时已有的通知。回调新产生的通知留给下轮，避免一次轮询无限递归。
void ISteamNetworkingSockets::RunCallbacks() {
    for (auto& connection : connections) {
        if (connection.state == k_ESteamNetworkingConnectionState_Connecting &&
            now_us - connection.started_us >= kConnectTimeoutUs) {
            Transition(connection, k_ESteamNetworkingConnectionState_ProblemDetectedLocally, kTimeoutReason);
        }
    }
    const size_t ready = callback_count;
    for (size_t index = 0; index < ready; ++index) {
        auto callback = callbacks[callback_front];
        callback_front = (callback_front + 1) % callbacks.size();
        --callback_count;
        callback.fn(&callback.event);
    }
}

// 只接受模拟丢包、延迟、乱序这几类设置。延迟取整为毫秒，概率限制在 0 到 100 的范围内，参数由全进程共享。
bool ISteamNetworkingUtils::SetGlobalConfigValueFloat(ESteamNetworkingConfigValue key, float value) {
    if (key < k_ESteamNetworkingConfig_FakePacketLoss_Send || key > k_ESteamNetworkingConfig_FakePacketReorder_Recv) {
        return false;
    }
    const bool lag = key == k_ESteamNetworkingConfig_FakePacketLag_Send || key == k_ESteamNetworkingConfig_FakePacketLag_Recv;
    const float positive = value > 0.0f ? value : 0.0f;
    fake_config[key] = lag ? std::round(std::clamp(positive, 0.0f, 5000.0f)) : std::clamp(positive, 0.0f, 100.0f);
    return true;
}

namespace bf::net::gns_shim {

// 这些入口只供 shim 测试使用。SetTime 设定当前模拟时间，ResetTrace 清计数并重置随机序列，随后可查询各类收发次数。
void SetTime(uint64_t time_us) { now_us = time_us; }
// 清空测试追踪次数并重置伪随机序列，种子零替换为一，让相同配置的弱网用例可重复运行。
void ResetTrace(uint32_t seed) {
    trace = {};
    prng = seed ? seed : 1;
}
// 按值复制当前测试计数，适合在一次操作前后各取一次，比较操作究竟发出了多少消息。
Counters GetCounters() { return trace; }
// 以配置键为下标读取替身中保存的浮点设置，用来验证后端给 GNS 配置了哪些模拟参数。
float GetFloat(ESteamNetworkingConfigValue key) { return fake_config.at(static_cast<size_t>(key)); }

// 在测试中直接给仍活动的两端排入故障通知，省去真实超时等待。回收连接由后续回调驱动。
bool SimulateTimeout(HSteamNetConnection handle) {
    auto* connection = FindConnection(handle);
    if (!connection || !Live(*connection)) {
        return false;
    }
    auto* remote = FindConnection(connection->remote);
    if (remote && Live(*remote)) {
        Transition(*remote, k_ESteamNetworkingConnectionState_ProblemDetectedLocally, kTimeoutReason);
    }
    Transition(*connection, k_ESteamNetworkingConnectionState_ProblemDetectedLocally, kTimeoutReason);
    return true;
}

} // namespace bf::net::gns_shim
