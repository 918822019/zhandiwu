#pragma once

#include "net_common.hpp"
#include "sim_ffi.h"

#include <memory>
#include <string_view>

namespace bf::net {

// UdpClientLink 在模拟核心的 C 接口和实际网络之间做转换。可以从 Hooks() 开始读。
// 发出时，核心的输入 → 发送回调 → GameClientSession 打包 → NativeUdpBackend 发出 UDP 数据报。
// 收到时，poll 回调先收包 → 会话还原快照 → 把本地玩家槽号、初始建筑状态和最新快照交给核心。
//
// 热重载时，宿主保留这个对象。新 DLL 再接上同一组回调，就能继续使用原套接字和快照历史。
// 回调里的 user 指向本对象，不能把它写入存档。所有使用回调的核心都停止访问后，宿主才能销毁它。
class UdpClientLink {
public:
    // host 和 port 指向服务器。握手时用 token 验证入场资格，用 map_crc 核对双方地图。
    UdpClientLink(std::string_view host, uint16_t port, uint64_t token, uint64_t map_crc);
    ~UdpClientLink();
    UdpClientLink(const UdpClientLink&) = delete;
    UdpClientLink& operator=(const UdpClientLink&) = delete;
    bool IsOpen() const;             // 仅表示本机套接字打开成功，握手可能仍在进行。
    uint8_t Slot() const;            // 服务端分配的玩家槽号。未分配时为 UINT8_MAX，不能用作数组下标。
    SimClientNetState Status() const; // 界面据此区分离线、连接中、已连接和被拒绝。
    TransportStats Stats() const;    // 收发包数、字节数和近期带宽，用于观察网络负载。
    // 查询输入发出到客户端轮询到相应确认的平滑耗时，单位毫秒。负值表示暂时没有有效样本，显示网络延迟时应与真实的 0 毫秒区分。
    float RttMs() const;
    SimClientNetHooks Hooks();              // 一起交出 user、收包回调和发送输入的回调。
    SimClientTacticalFetch TacticalFetch(); // 用相同的 user 额外查询据点、票数等战术信息。
    // 首份战术快照到达前返回空指针。后续轮询可能改写内容，需要保留历史时请复制。
    const SimTacticalSnapshot* LatestTactical() const;

private:
    // Pimpl 把套接字、会话和计时记录藏在 .cpp 中，这里只保留负责释放它们的指针。
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bf::net
