#pragma once

#include <cstdint>

// Standalone GNS source contract used by Track C. Handles and exported entry
// points match GNS; the private in-memory objects are built with the shim headers.
// 未安装 GameNetworkingSockets 时，构建可以选用这里的接口及内存实现。连接、监听套接字、轮询组分别用整数句柄标识，测试可在进程内驱动两端。
using HSteamNetConnection = uint32_t;
using HSteamListenSocket = uint32_t;
using HSteamNetPollGroup = uint32_t;
using SteamNetworkingErrMsg = char[1024];
struct SteamNetworkingIdentity;
inline constexpr HSteamNetConnection k_HSteamNetConnection_Invalid = 0;
inline constexpr HSteamListenSocket k_HSteamListenSocket_Invalid = 0;
inline constexpr HSteamNetPollGroup k_HSteamNetPollGroup_Invalid = 0;
inline constexpr int k_nSteamNetworkingSend_Reliable = 8;
inline constexpr int k_nSteamNetworkingSend_UnreliableNoDelay = 4 | 1;

enum EResult {
    k_EResultOK = 1, k_EResultNoConnection = 3, k_EResultInvalidParam = 8,
    k_EResultInvalidState = 11, k_EResultLimitExceeded = 25, k_EResultIgnored = 41
};

enum ESteamNetworkingConnectionState {
    k_ESteamNetworkingConnectionState_None = 0,
    k_ESteamNetworkingConnectionState_Connecting = 1,
    k_ESteamNetworkingConnectionState_FindingRoute = 2,
    k_ESteamNetworkingConnectionState_Connected = 3,
    k_ESteamNetworkingConnectionState_ClosedByPeer = 4,
    k_ESteamNetworkingConnectionState_ProblemDetectedLocally = 5
};

enum ESteamNetworkingConfigValue {
    k_ESteamNetworkingConfig_FakePacketLoss_Send = 2,
    k_ESteamNetworkingConfig_FakePacketLoss_Recv = 3,
    k_ESteamNetworkingConfig_FakePacketLag_Send = 4,
    k_ESteamNetworkingConfig_FakePacketLag_Recv = 5,
    k_ESteamNetworkingConfig_FakePacketReorder_Send = 6,
    k_ESteamNetworkingConfig_FakePacketReorder_Recv = 7,
    k_ESteamNetworkingConfig_MTU_PacketSize = 32,
    k_ESteamNetworkingConfig_Unencrypted = 34,
    k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged = 201
};

struct SteamNetworkingIPAddr {
    uint8_t ip[16];
    uint16_t m_port;
    bool ParseString(const char* address);
};

struct SteamNetworkingConfigValue_t {
    ESteamNetworkingConfigValue key;
    union {
        void* ptr;
        int32_t integer;
    } value;

    // 将选项名和指针写进同一个配置项，例如安装状态通知的回调地址；该槽不会复制指针所指的内容。
    void SetPtr(ESteamNetworkingConfigValue option, void* pointer) { key = option; value.ptr = pointer; }
    // 填写整数类型的配置项，调用者要选择接受整数的选项，让后续读取按正确的类型解释。
    void SetInt32(ESteamNetworkingConfigValue option, int32_t number) { key = option; value.integer = number; }
};

struct SteamNetConnectionStatusChangedCallback_t {
    HSteamNetConnection m_hConn;
    struct {
        HSteamListenSocket m_hListenSocket;
        ESteamNetworkingConnectionState m_eState;
        int m_eEndReason;
    } m_info;
    ESteamNetworkingConnectionState m_eOldState;
};
using FnSteamNetConnectionStatusChanged = void (*)(SteamNetConnectionStatusChangedCallback_t*);

// 接收接口返回借用底层存储的消息对象。读完应调用 Release 归还它，不能在归还后保存 m_pData 继续使用。
struct SteamNetworkingMessage_t {
    void* m_pData;
    int m_cbSize;
    HSteamNetConnection m_conn;
    int m_nFlags;
    void (*m_pfnRelease)(SteamNetworkingMessage_t*);

    // 处理一条接收消息后调用它自带的释放回调；替身据此回收消息槽，调用者不应直接 delete。
    void Release() { m_pfnRelease(this); }
};

class ISteamNetworkingSockets {
public:
    HSteamListenSocket CreateListenSocketIP(const SteamNetworkingIPAddr&, int, const SteamNetworkingConfigValue_t*);
    bool GetListenSocketAddress(HSteamListenSocket, SteamNetworkingIPAddr*);
    bool CloseListenSocket(HSteamListenSocket);
    HSteamNetConnection ConnectByIPAddress(const SteamNetworkingIPAddr&, int, const SteamNetworkingConfigValue_t*);
    EResult AcceptConnection(HSteamNetConnection);
    bool CloseConnection(HSteamNetConnection, int, const char*, bool);
    HSteamNetPollGroup CreatePollGroup();
    bool DestroyPollGroup(HSteamNetPollGroup);
    bool SetConnectionPollGroup(HSteamNetConnection, HSteamNetPollGroup);
    EResult SendMessageToConnection(HSteamNetConnection, const void*, uint32_t, int, int64_t*);
    int ReceiveMessagesOnPollGroup(HSteamNetPollGroup, SteamNetworkingMessage_t**, int);
    int ReceiveMessagesOnConnection(HSteamNetConnection, SteamNetworkingMessage_t**, int);
    void RunCallbacks();
};

class ISteamNetworkingUtils {
public:
    bool SetGlobalConfigValueFloat(ESteamNetworkingConfigValue, float);
};

extern "C" {
bool GameNetworkingSockets_Init(const SteamNetworkingIdentity*, SteamNetworkingErrMsg&);
void GameNetworkingSockets_Kill();
ISteamNetworkingSockets* SteamNetworkingSockets_LibV12();
ISteamNetworkingUtils* SteamNetworkingUtils_LibV4();
}

// 后端使用普通套接字接口名，测试时会落到提供第 12 版接口的替身入口。
inline ISteamNetworkingSockets* SteamNetworkingSockets() { return SteamNetworkingSockets_LibV12(); }
// 将后端通用的工具接口名转接到第 4 版模拟实现，使配置相关代码也能在无真实库时测试。
inline ISteamNetworkingUtils* SteamNetworkingUtils() { return SteamNetworkingUtils_LibV4(); }

namespace bf::net::gns_shim {

struct Counters {
    uint64_t reliable_sends;
    uint64_t no_delay_sends;
    uint64_t dropped_attempts;
    uint64_t reliable_retries;
    uint64_t received;
    uint64_t released;
};

void SetTime(uint64_t now_us);
void ResetTrace(uint32_t seed);
Counters GetCounters();
float GetFloat(ESteamNetworkingConfigValue);
bool SimulateTimeout(HSteamNetConnection);

} // namespace bf::net::gns_shim
