#pragma once

// ============================================================================
// 文件导读：联机游戏会话层（GameServerPeer / GameClientSession / SnapshotHistory）
// ----------------------------------------------------------------------------
// 小白理解：站在字节编解码（Track A）与双通道传输（Track B/C）之上，负责把
//   “玩家输入包”送给服务器、把“世界增量快照与可靠击杀播报”分片同步回客户端。
// ============================================================================

#include "input_bundle_codec.hpp"
#include "sim_ffi.h"

#include <array>
#include <memory>

namespace bf::net {

inline constexpr uint64_t kGameConnectToken = 0x42463530u;

// 基准帧是双方都能还原的一份旧快照。分片全部到齐后，才能把合并后的世界存入历史。
class SnapshotHistory {
public:
    SnapshotHistory();
    ~SnapshotHistory();
    const NetWorldSnap* Find(uint32_t tick) const;
    void Store(const NetWorldSnap& world);
    void Clear();
private:
    struct Storage;
    std::unique_ptr<Storage> history_;
};

// 每个远端玩家各持有一份。ReceiveInput 同时读取操作和客户端确认的快照步号，SendSnapshot 据此为该玩家编码下一份状态。
class GameServerPeer {
public:
    bool ReceiveInput(const uint8_t* payload, size_t len, InputBundle& out);
    bool SendSnapshot(ITransportBackend& backend, PeerId peer, const SimWorldSnapshot& current,
                      uint64_t now_us, const SimTacticalSnapshot* tactical = nullptr);
    void Reset();
private:
    // 记住上次发出的数值，优先轮到发生变化的行。游标按发包次数前进，不依赖步号奇偶。
    std::array<SimSlotStats, kMaxPlayers> sent_stats_{};
    uint8_t score_cursor_ = 0;
    uint8_t sweep_cursor_ = 0;
    uint8_t score_round_ = 0;
    SnapshotHistory history_;
    uint32_t ack_ = 0;
    // 记录捎来确认号的输入步号。UDP 乱序时，后到的旧输入不能覆盖更新的确认。
    uint32_t ack_input_tick_ = 0;
    bool has_input_ = false;
    bool has_ack_ = false;
};

// 从客户端视角看，握手要拿到自己的槽位和建筑初始状态，才允许发送输入。Latest 返回最近成功解码的世界，由本对象保存。
class GameClientSession {
public:
    // 保存当前地图的校验值；客户端把网络数据还原成 SimWorldSnapshot 时用它填写地图字段。
    explicit GameClientSession(uint64_t map_crc) : map_crc_(map_crc) {}
    void Poll(ITransportBackend& backend, uint64_t now_us);
    bool SendInput(ITransportBackend& backend, const SimInputCmd& cmd, uint64_t now_us);
    // 返回服务端分配的玩家槽位，未分配时为 UINT8_MAX，外部不要直接拿这个值作数组下标。
    uint8_t Slot() const { return slot_; }
    // 进入对局需要有效槽位、收到建筑初始掩码且未被拒绝。仅知道槽号仍不足以开始发输入。
    bool Connected() const { return slot_ < kMaxPlayers && received_masks_ && !rejected_; }
    // 记录是否处理过服务端的拒绝消息，调用方可据此区分“还在等”和“这次握手已被拒绝”。
    bool Rejected() const { return rejected_; }
    // Latest 和 Tactical 返回的是会话内部成员的地址。可在本次轮询后立即读取；如需保存某一步供稍后比较，应在后续 Poll 改写这些成员前复制所需字段。
    const SimWorldSnapshot* Latest() const { return received_world_ ? &world_ : nullptr; }
    // 只有成功收到战术状态才交出会话内部的地址；开局时允许返回空，即使已经能收世界快照。
    const SimTacticalSnapshot* Tactical() const { return received_tactical_ ? &tactical_ : nullptr; }
    // 返回会话保存的建筑初始位图首地址，握手尚未送达这组数据时返回空指针。
    const uint64_t* InitialMasks() const { return received_masks_ ? initial_masks_.data() : nullptr; }
private:
    bool ReceiveSnapshot(const uint8_t* bytes, size_t size);
    // 分片可以乱序。只有首片包含表现和战术数据，先保留它的包尾，等全部槽位到齐再一起发布。
    struct Assembly {
        NetWorldSnap frame{};
        uint64_t updated = 0;
        uint32_t baseline = 0;
        bool has_baseline = false;
        uint16_t received = 0, expected = 0;
        uint8_t effects = 0, flags = 0;
        std::array<uint8_t, kMaxPacketBytes> tail{};
    } assembling_;
    // 可靠通知和快照走不同的路。先到的通知等快照，晚到的通知要核对已经展示过的击杀。
    void QueueKills(const uint8_t* bytes, size_t size);
    void PublishKills();
    static constexpr size_t kKillCapacity = 1024;
    std::array<NetKillEvent, kKillCapacity> pending_kills_{}, shown_kills_{};
    size_t pending_count_ = 0, shown_count_ = 0, shown_next_ = 0;
    SnapshotHistory history_;
    InputBundle input_{};
    SimWorldSnapshot world_{};
    SimTacticalSnapshot tactical_{};
    bool received_tactical_ = false;
    std::array<uint64_t, kMaxBuildings> initial_masks_{};
    uint64_t map_crc_;
    uint8_t slot_ = UINT8_MAX;
    bool rejected_ = false;
    bool received_masks_ = false;
    bool received_world_ = false;
};

} // namespace bf::net

