#include "game_session.hpp"

#include "dual_channel_session.hpp"
#include "packet_format.hpp"
#include "snapshot_delta_codec.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <span>
#include <type_traits>

// 从这里读一次完整的对局通信。会话负责“传什么”，传输后端负责“把字节送到对面”。
//   客户端 SendInput  → 最近的操作 + 上次收到的世界步号 → 服务器 ReceiveInput
//   服务器 SendSnapshot → 世界变化 + 特效 + 可选战术信息 → 客户端 Poll → ReceiveSnapshot
// 模拟每秒前进 60 步（tick），网络可以隔几步才送一包。两端都记住已解码的旧世界，
// 下次只发相对旧世界发生的变化，叫作“差量”。收到并还原成功后再用输入包捎回确认号（ACK）。
namespace bf::net {
namespace {

// 快照从左往右读。前 4 字节先告诉接收方后面各段有多长，曳光计数的最高位表示有无战术段。
// [差量字节数 2][特效数 1][标志和曳光数 1][差量][特效][曳光][可选战术段][CRC32]
// 差量包自带一次校验，最末的 CRC32 再把外层包头和所有附加数据一起纳入校验。
constexpr size_t kHeaderBytes = 4;
constexpr size_t kCrcBytes = sizeof(uint32_t);
constexpr uint8_t kTacticalFlag = 0x80;
constexpr uint8_t kTracerMask = 0x7f;
constexpr size_t kXYZBytes = 3 * sizeof(uint32_t);
constexpr size_t kFxBytes = 6 + 2 * kXYZBytes; // 六个单字节字段、位置、法线
constexpr size_t kTracerBytes = 2 * kXYZBytes; // 本步位置、上一步位置
constexpr size_t kEffectBudget = kTrackBMaxPayload / 3;
static_assert(kEffectBudget / kFxBytes <= UINT8_MAX && kEffectBudget / kTracerBytes <= kTracerMask);
static_assert(kTracerMask <= SIM_MAX_PROJECTILES);

// 线上只传下列字段。C 结构体在字段之间可能留有空隙，不能用 sizeof(整个结构体) 计算包长。
constexpr size_t kScoreRows = 2;
constexpr size_t kCompactRowBytes = 1 + 5 * sizeof(uint16_t);
constexpr size_t kLocalBytes = 3 * kXYZBytes + 4 * sizeof(uint16_t) + 8;
constexpr size_t kFlagBytes = kXYZBytes + sizeof(uint16_t) + 3;
constexpr size_t kTacticalBytes = kLocalBytes + 2 + 4 + 5  // 本地动作、复活倒计时、两队票数、五项 HUD 信息
                              + SIM_MAX_FLAGS * kFlagBytes + 5 * sizeof(uint32_t) + kScoreRows * kCompactRowBytes;
static_assert(kHeaderBytes + kEffectBudget + kTacticalBytes + kCrcBytes < kTrackBMaxPayload);

// 发送前用它给包尾留空间，接收时用同一个公式核对总长度，再逐字段读取。
constexpr size_t TailBytes(size_t effects, size_t tracers, bool tactical) {
    return effects * kFxBytes + tracers * kTracerBytes + (tactical ? kTacticalBytes : 0);
}

// 小端序表示低位字节在前。例如 0x1234 写成 34 12。逐字节读写，避免依赖本机字节序和内存对齐。
template<class T>
T ReadLE(const uint8_t* bytes) {
    static_assert(std::is_unsigned_v<T>);
    T value{};
    for (size_t i = 0; i < sizeof(T); ++i)
        value |= T(bytes[i]) << (8*i);
    return value;
}

template<class T>
void WriteLE(uint8_t* bytes, T value) {
    static_assert(std::is_unsigned_v<T>);
    for (size_t i = 0; i < sizeof(T); ++i)
        bytes[i] = uint8_t(value >> (8*i));
}

// 把三个单精度坐标的位型逐轴写出，每轴 4 字节；引用传入的指针会停在下一字段起点。ReadXYZ 对称读回，并拒绝非有限数。
void WriteXYZ(uint8_t*& dst, const float* xyz) {
    for (size_t i = 0; i < 3; ++i, dst += 4)
        WriteLE(dst, std::bit_cast<uint32_t>(xyz[i]));
}

// 每读一轴推进 4 字节，同时检查是否出现无穷或 NaN。若中途失败，调用者放弃当前临时快照，不能把已读的一两轴当成完整位置。
bool ReadXYZ(const uint8_t*& src, float* xyz) {
    for (size_t i = 0; i < 3; ++i, src += 4) {
        xyz[i] = std::bit_cast<float>(ReadLE<uint32_t>(src));
        if (!std::isfinite(xyz[i])) return false;
    }
    return true;
}

// 包里最多能放十几条特效。按优先级分组，每组只保留最多能装进一包的下标。
// 一次遍历同时找出开火角色并写好可靠击杀通知，避免每个收件人都来回扫描特效表。
constexpr size_t kKillBytes = 8;
static_assert(SIM_MAX_FX_EVENTS <= UINT8_MAX && 1 + SIM_MAX_FX_EVENTS * kKillBytes <= kTrackBMaxPayload);

struct EffectBatch {
    struct Group {
        std::array<uint8_t, kEffectBudget / kFxBytes> indices;
        size_t count = 0;
    };
    std::array<Group, 6> groups;
    std::array<uint8_t, 1 + SIM_MAX_FX_EVENTS * kKillBytes> kills;
    size_t kill_bytes = 1;
    uint64_t fired = 0;

    explicit EffectBatch(const SimWorldSnapshot& sim) {
        kills[0] = uint8_t(WireMsgType::KillFeedEvent);
        for (size_t i = 0; i < sim.fx_event_count; ++i) {
            const auto& e = sim.fx_events[i].event;
            size_t priority = 5; // 未知类型排最后，同一组里按快照的原始顺序播放。
            switch (e.fx_type) {
            case SIM_FX_PLAYER_KILL:
                priority = 0;
                // 可靠通道要补报全部击杀，不能受普通特效数量限制。最后一字节保留默认装备编号。
                WriteLE(kills.data() + kill_bytes, sim.server_tick);
                kill_bytes += 4;
                kills[kill_bytes++] = e.shooter_slot;
                kills[kill_bytes++] = e.target_slot;
                kills[kill_bytes++] = e.hit_zone;
                kills[kill_bytes++] = 0;
                break;
            case SIM_FX_BUILDING_BREAK: priority = 1; break;
            case SIM_FX_IMPACT_PLAYER: priority = 2; break;
            case SIM_FX_IMPACT_WORLD: priority = 3; break;
            case SIM_FX_MUZZLE_FLASH:
                priority = 4;
                if (e.shooter_slot < kMaxPlayers) fired |= UINT64_C(1) << e.shooter_slot;
                break;
            }
            auto& group = groups[priority];
            if (group.count < group.indices.size()) group.indices[group.count++] = uint8_t(i);
        }
    }

    void WriteEffects(uint8_t*& dst, const SimWorldSnapshot& sim, size_t remaining) const {
        for (const auto& group : groups) {
            if (!remaining) break;
            const auto count = std::min(remaining, group.count);
            for (size_t i = 0; i < count; ++i) {
                const auto& f = sim.fx_events[group.indices[i]];
                *dst++ = f.event.fx_type; *dst++ = f.event.hit_zone;
                *dst++ = f.event.shooter_slot; *dst++ = f.event.target_slot;
                *dst++ = f.damage; *dst++ = f.rewind_ticks;
                WriteXYZ(dst, f.event.pos); WriteXYZ(dst, f.event.normal);
            }
            remaining -= count;
        }
    }
};

using ScoreSlots = std::array<uint8_t, kScoreRows>;
bool StatsChanged(const SimSlotStats& a, const SimSlotStats& b) {
    return a.kills != b.kills || a.deaths != b.deaths || a.headshots != b.headshots ||
           a.captures != b.captures || a.buildings_broken != b.buildings_broken;
}

// 先发刚变化的战绩，其次是在线角色。每隔几包留一行给全表巡查，让丢失的更新也能补回来。
ScoreSlots ChooseScores(const SimMatchHudState& hud, uint64_t active,
                        const std::array<SimSlotStats, kMaxPlayers>& previous,
                        uint8_t& cursor, uint8_t& sweep, uint8_t round) {
    ScoreSlots slots{};
    size_t count = 0;
    uint64_t changed = 0;
    for (size_t i = 0; i < kMaxPlayers; ++i)
        if (StatsChanged(hud.stats[i], previous[i])) changed |= UINT64_C(1) << i;
    uint64_t used = UINT64_C(1) << hud.local_slot_id; // 自己有专门的全精度行。
    for (uint64_t mask : {changed, active, uint64_t(UINT64_MAX)}) {
        mask &= ~used;
        while (count < kScoreRows && mask) {
            const auto slot = uint8_t((cursor + std::countr_zero(std::rotr(mask, cursor))) % kMaxPlayers);
            slots[count++] = slot;
            used |= UINT64_C(1) << slot;
            mask &= ~used;
            cursor = uint8_t((slot + 1) % kMaxPlayers);
        }
    }
    if ((round % 8) == 7 && !(changed & (UINT64_C(1) << slots.back()))) {
        while (sweep == slots.front() || sweep == hud.local_slot_id) sweep = uint8_t((sweep + 1) % kMaxPlayers);
        slots.back() = sweep;
        sweep = uint8_t((sweep + 1) % kMaxPlayers);
    }
    return slots;
}
// 战术段包含本地动作和 HUD（界面上的票数、据点、战绩等）。读写按同一顺序推进指针，
// 即使当前地图只用两个据点，也为全部 SIM_MAX_FLAGS 个据点保留位置，使战术段长度固定。
void WriteTactical(uint8_t*& dst, const SimTacticalSnapshot& t, const ScoreSlots& slots) {
    const auto u16 = [&](uint16_t v) { WriteLE(dst, v); dst += 2; };
    const auto u32 = [&](uint32_t v) { WriteLE(dst, v); dst += 4; };
    const auto& local = t.local;
    WriteXYZ(dst, local.slide_dir);
    WriteXYZ(dst, local.vault_start);
    WriteXYZ(dst, local.vault_end);
    for (auto v : {local.previous_buttons, local.reload_ticks, local.fire_cooldown, local.recoil_q16})
        u16(v);
    for (auto v : {local.stance, local.slide_ticks, local.slide_cooldown, local.vault_ticks,
                   local.weapon, local.ammo, local.raise_ticks, local.crouch_tap_ticks})
        *dst++ = v;
    u16(t.respawn_ticks);

    const auto& hud = t.hud;
    u16(hud.tickets[0]);
    u16(hud.tickets[1]);
    for (auto v : {hud.flag_count, hud.winner_team, hud.match_over, hud.local_slot_id, hud.squad_alive})
        *dst++ = v;
    for (const auto& f : hud.flags) {
        WriteXYZ(dst, f.center);
        u16(uint16_t(f.progress));
        *dst++ = f.owner;
        *dst++ = f.occupants[0];
        *dst++ = f.occupants[1];
    }

    // 本人每包都拿到完整的 32 位统计。轮流发送的两行用 16 位计数，超过上限时保留 65535，避免绕回零。
    const auto& stats = hud.stats[hud.local_slot_id];
    for (auto v : {stats.kills, stats.deaths, stats.headshots, stats.captures, stats.buildings_broken})
        u32(v);
    for (const auto slot : slots) {
        *dst++ = slot;
        const auto& row = hud.stats[slot];
        for (auto v : {row.kills, row.deaths, row.headshots, row.captures, row.buildings_broken})
            u16(static_cast<uint16_t>(std::min<uint32_t>(v, UINT16_MAX)));
    }
}

// 外层已核对战术段的固定长度。这里再检查槽号、旗点数、枚举等，避免把无效的数当作数组下标。
bool ReadTactical(const uint8_t*& src, SimTacticalSnapshot& t) {
    const auto u16 = [&]() { auto v = ReadLE<uint16_t>(src); src += 2; return v; };
    const auto u32 = [&]() { auto v = ReadLE<uint32_t>(src); src += 4; return v; };
    auto& local = t.local;
    if (!ReadXYZ(src, local.slide_dir) || !ReadXYZ(src, local.vault_start) || !ReadXYZ(src, local.vault_end))
        return false;
    local.previous_buttons = u16();
    local.reload_ticks = u16();
    local.fire_cooldown = u16();
    local.recoil_q16 = u16();
    local.stance = *src++;
    local.slide_ticks = *src++;
    local.slide_cooldown = *src++;
    local.vault_ticks = *src++;
    local.weapon = *src++;
    local.ammo = *src++;
    local.raise_ticks = *src++;
    local.crouch_tap_ticks = *src++;
    t.respawn_ticks = u16();

    auto& hud = t.hud;
    hud.tickets[0] = u16();
    hud.tickets[1] = u16();
    hud.flag_count = *src++;
    hud.winner_team = *src++;
    hud.match_over = *src++;
    hud.local_slot_id = *src++;
    hud.squad_alive = *src++;
    // 编号仍占原来的一字节。这里先查目录容量上限，客户端再按实际加载的目录检查编号和弹药。
    if (hud.flag_count > SIM_MAX_FLAGS || hud.local_slot_id >= SIM_MAX_PLAYERS ||
        hud.squad_alive > SIM_MAX_PLAYERS || local.stance > SIM_STANCE_VAULT || local.weapon >= SIM_MAX_WEAPONS)
        return false;
    for (auto& f : hud.flags) {
        if (!ReadXYZ(src, f.center)) return false;
        f.progress = int16_t(u16());
        f.owner = *src++;
        f.occupants[0] = *src++;
        f.occupants[1] = *src++;
        if (f.progress < -100 || f.progress > 100 || (f.owner > 1 && f.owner != UINT8_MAX)) return false;
    }

    // 轮询的两行可以不相邻，必须检查越界和重复。旧服的相邻两行也能直接读取。
    const SimSlotStats local_stats{u32(), u32(), u32(), u32(), u32()};
    uint64_t seen = 0;
    for (size_t i = 0; i < kScoreRows; ++i) {
        const auto slot = *src++;
        if (slot >= kMaxPlayers || (seen & (UINT64_C(1) << slot))) return false;
        seen |= UINT64_C(1) << slot;
        hud.stats[slot] = {u16(), u16(), u16(), u16(), u16()};
    }
    hud.stats[hud.local_slot_id] = local_stats;

    // 这些界面数值在本地动作里已有一份，直接抄过来就能省去重复传输。
    hud.stance = local.stance;
    hud.weapon = local.weapon;
    hud.ammo = local.ammo;
    hud.reload_ticks = local.reload_ticks;
    hud.recoil_q16 = local.recoil_q16;
    return true;
}

// 客户端内部步号是 64 位，这里仅传低 32 位以节省包长；接收端按最近已见的步号恢复时间顺序。reserved_pad 必须清零才能编码。
NetInputCmd ToNet(const SimInputCmd& cmd) {
    return {uint32_t(cmd.client_tick), uint32_t(cmd.view_interp_tick), cmd.yaw_q16, cmd.pitch_q16,
            cmd.move_forward_q7, cmd.move_right_q7, cmd.view_interp_alpha_q8, 0, cmd.button_mask};
}

// 从物理快照提取差量编码器关心的玩家和建筑。弹道与表现事件另写在外层包尾；下方编译期断言检查两种玩家记录的字段布局能否逐位复制。
bool ToNet(const SimWorldSnapshot& sim, NetWorldSnap& net, uint64_t& present, uint64_t& active) {
    // 编码器只读两个 count 指定的有效区间。转换时顺手记录位图，后面不用再跑一遍全表。
    net.server_tick = sim.server_tick;
    net.ack_client_tick = sim.ack_client_tick_for_receiver;
    net.player_count = sim.player_count;
    net.building_count = sim.building_count;
    present = active = 0;
    for (size_t i = 0; i < net.player_count; ++i) {
        const auto& p = sim.players[i];
        if (p.slot_id >= kMaxPlayers) return false;
        const auto bit = UINT64_C(1) << p.slot_id;
        present |= bit;
        if (p.active) active |= bit;
        net.players[i] = std::bit_cast<NetPlayerSnap>(p);
    }
    std::copy_n(sim.building_alive_masks, sim.building_count, net.building_alive_masks);
    return true;
}

static_assert(SIM_MAX_PLAYERS == kMaxPlayers && SIM_MAX_BUILDINGS == kMaxBuildings);
#define SAME_PLAYER_FIELD(field) static_assert(offsetof(SimPlayerSnapshot, field) == offsetof(NetPlayerSnap, field))
SAME_PLAYER_FIELD(slot_id); SAME_PLAYER_FIELD(active); SAME_PLAYER_FIELD(stance);
SAME_PLAYER_FIELD(ground_status); SAME_PLAYER_FIELD(health); SAME_PLAYER_FIELD(anim_id);
SAME_PLAYER_FIELD(anim_frame); SAME_PLAYER_FIELD(yaw_q16); SAME_PLAYER_FIELD(pitch_q16);
SAME_PLAYER_FIELD(pos); SAME_PLAYER_FIELD(vel);
#undef SAME_PLAYER_FIELD
} // namespace

// 历史按 tick 对 64 取余定位。新旧两帧可能分到同一格，因此查找时既检查占用位，也核对格内保存的完整 tick。
// 这就是环形缓冲区。写到第 63 格后又从第 0 格开始，循环使用同一块内存。occupied 的每一位对应一格。
struct SnapshotHistory::Storage {
    static constexpr size_t size = 64;
    std::array<NetWorldSnap, size> frames{};
    uint64_t occupied = 0;
};

// 这种只在头文件里留指针、在实现文件里定义具体存储的做法叫 Pimpl。使用者无需了解表的布局，
// 这块较大的内存也只在构造时申请一次，之后收发每一帧都能复用。
SnapshotHistory::SnapshotHistory() : history_(std::make_unique<Storage>()) {}
SnapshotHistory::~SnapshotHistory() = default;
// 返回历史格内对象的借用指针。判断有效后要及时用于本次编解码，后续 Store 可能覆盖同一格；未命中时让调用者走无基准或拒收路径。
const NetWorldSnap* SnapshotHistory::Find(uint32_t tick) const {
    const size_t i = tick % Storage::size;
    const auto& entry = history_->frames[i];
    return (history_->occupied & (UINT64_C(1) << i)) && entry.server_tick == tick ? &entry : nullptr;
}
// 写入已实际解码出的世界，并设置对应格的占用位。
void SnapshotHistory::Store(const NetWorldSnap& world) {
    const size_t i = world.server_tick % Storage::size;
    history_->frames[i] = world;
    history_->occupied |= UINT64_C(1) << i;
}
// 只清除“槽位有效”的位图，Find 就会忽略旧帧；整块快照内存留下供下一局复用。
void SnapshotHistory::Clear() { history_->occupied = 0; }

// 一个玩家槽被离开的人让出时，清空它的历史和确认标志。下一个人从自己的世界视图重新建立基准，不会继承前人的差量包。
void GameServerPeer::Reset() {
    has_input_ = false;
    has_ack_ = false;
    sent_stats_ = {};
    score_cursor_ = sweep_cursor_ = score_round_ = 0;
    history_.Clear();
}

// 客户端随输入回传“最近成功还原的服务器步号”。只有这个步号还在本玩家的历史中，才可作为下个差量包的基准。
bool GameServerPeer::ReceiveInput(const uint8_t* payload, size_t len, InputBundle& out) {
    if (!payload || len > kTrackBMaxPayload || !DecodeInputBundle({payload, len}, out)) return false;
    // 旧包的移动指令仍可能补上丢失的输入，但不能把差量基准退回更早的帧。
    // 比较输入序号而非确认号，新包仍可主动清空基准。先做无符号减法可跨越 32 位回绕点。
    const auto input_tick = out.commands[0].client_tick;
    if (has_input_ && int32_t(input_tick - ack_input_tick_) < 0) return true;
    has_input_ = true;
    ack_input_tick_ = input_tick;
    ack_ = out.last_recv_server_tick;
    has_ack_ = history_.Find(ack_) != nullptr;
    return true;
}

bool GameServerPeer::SendSnapshot(ITransportBackend& backend, PeerId peer, const SimWorldSnapshot& sim,
                                  uint64_t now_us, const SimTacticalSnapshot* tactical) {
    if (!peer || peer > kMaxPlayers || sim.player_count > kMaxPlayers ||
        sim.building_count > kMaxBuildings || sim.projectile_count > SIM_MAX_PROJECTILES ||
        sim.fx_event_count > SIM_MAX_FX_EVENTS) return false;
    if (tactical && (tactical->hud.local_slot_id >= kMaxPlayers || tactical->hud.flag_count > SIM_MAX_FLAGS))
        return false;

    NetWorldSnap net;
    uint64_t present, active;
    if (!ToNet(sim, net, present, active)) return false;
    // 例如，客户端确认了服务器第 100 步，而第 102 步的包在途中丢失。只要第 100 步还在历史里，第 104 步仍可相对 100 编码，客户端无需等 102。
    // 这里要再查一次历史。确认后若第 164 步覆盖了与 100 共用的格子，查找会返回空，改为发送不依赖旧快照的更新。
    const auto* base = has_ack_ ? history_.Find(ack_) : nullptr;
    // AOI（兴趣范围）按每位收件人的位置和朝向裁剪更新。编码器优先照顾附近或视线前方的角色，
    // 远处的普通变化可分几步轮流发。这里用 64 位数记录本步开火的槽位，让远处的这类更新也能优先入包。
    SnapshotEncodeOptions options{tactical ? tactical->hud.local_slot_id : uint8_t(peer - 1)};
    const EffectBatch events(sim);
    options.fired_slot_mask = events.fired & present;
    SnapshotDeltaBatch batch;
    if (!batch.Prepare(base, net, options)) return false;
    // 先给前四条曳光各留 24 字节。没有那么多弹体时，空余预算仍可分给其他特效。
    const size_t reserve = std::min<size_t>(sim.projectile_count, 4) * kTracerBytes;
    const size_t effects = std::min<size_t>(sim.fx_event_count, (kEffectBudget - reserve) / kFxBytes);
    const size_t tracers = std::min<size_t>(sim.projectile_count, (kEffectBudget - effects * kFxBytes) / kTracerBytes);
    const size_t tail = TailBytes(effects, tracers, tactical != nullptr);
    std::array<uint8_t, kTrackBMaxPayload> packet;
    ScoreSlots rows{};
    bool reliable_ok = true;
    for (uint16_t part = 0; part < 16; ++part) {
        // 续片只带差量，和首片共享同一基准。即使遇到全量坐标需要第三片，也接着发到没有剩余槽位。
        auto body = std::span(packet).subspan(kHeaderBytes, packet.size() - kHeaderBytes - kCrcBytes - (part ? 0 : tail));
        SnapshotDeltaInfo sent;
        const size_t length = batch.Next(body, sent);
        if (!length) return false;
        const bool more = sent.deferred_slot_mask != 0;
        WriteLE(packet.data(), uint16_t(length | (part << kSnapshotChunkShift) | (more ? kSnapshotMore : 0)));
        packet[2] = packet[3] = 0;
        auto* next = packet.data() + kHeaderBytes + length;
        if (!part) {
            reliable_ok = events.kill_bytes == 1 ||
                backend.Send(peer, NetChannel::ReliableOrdered, events.kills.data(), events.kill_bytes, now_us);
            packet[2] = uint8_t(effects);
            packet[3] = uint8_t(tracers) | (tactical ? kTacticalFlag : 0);
            events.WriteEffects(next, sim, effects);
            for (size_t i = 0; i < tracers; ++i) {
                WriteXYZ(next, sim.projectiles[i].pos); WriteXYZ(next, sim.projectiles[i].prev_pos);
            }
            if (tactical) {
                rows = ChooseScores(tactical->hud, active, sent_stats_, score_cursor_, sweep_cursor_, score_round_++);
                WriteTactical(next, *tactical, rows);
            }
        }
        const size_t n = size_t(next - packet.data());
        WriteLE(next, detail::Crc32(std::span(packet).first(n)));
        if (!backend.Send(peer, NetChannel::UnreliableFast, packet.data(), n + kCrcBytes, now_us)) return false;
        if (!more) {
            // 只提交发送完整的帧。编码时已经按接收端的舍入方式还原，无需把每片再解码一遍。
            history_.Store(batch.Reconstructed());
            if (tactical) {
                for (auto slot : rows) sent_stats_[slot] = tactical->hud.stats[slot];
            }
            return reliable_ok;
        }
    }
    return false;
}

bool GameClientSession::ReceiveSnapshot(const uint8_t* bytes, size_t size) {
    if (size < kHeaderBytes + kCrcBytes || size > kTrackBMaxPayload) return false;
    const auto field = ReadLE<uint16_t>(bytes);
    const size_t length = field & kSnapshotLengthMask;
    const unsigned part = (field & ~kSnapshotMore) >> kSnapshotChunkShift;
    const bool more = (field & kSnapshotMore) != 0;
    uint8_t effects = bytes[2], flags = bytes[3];
    const size_t tail = TailBytes(effects, flags & kTracerMask, flags & kTacticalFlag);
    if ((part && tail) || (part == 15 && more) || effects > SIM_MAX_FX_EVENTS ||
        size != kHeaderBytes + length + tail + kCrcBytes) return false;
    const size_t crc_offset = size - kCrcBytes;
    if (detail::Crc32({bytes, crc_offset}) != ReadLE<uint32_t>(bytes + crc_offset)) return false;

    std::span<const uint8_t> body(bytes + kHeaderBytes, length);
    SnapshotDeltaReader reader;
    if (!reader.Open(body)) return false;
    const auto& header = reader.Header();
    if (received_world_ && int32_t(header.server_tick - world_.server_tick) <= 0) return false;
    const auto* base = header.delta.has_baseline ? history_.Find(header.delta.baseline_server_tick) : nullptr;
    NetWorldSnap decoded;
    SnapshotDeltaInfo info;
    if (!reader.Decode(base, decoded, info)) return false;
    const auto* next = bytes + kHeaderBytes + length;
    if (part || more) {
        auto& a = assembling_;
        const uint16_t bit = uint16_t(1u << part);
        if (!info.updated_slot_mask) return false;
        if (!a.received || int32_t(decoded.server_tick - a.frame.server_tick) > 0) {
            // 新步号淘汰上次缺片的临时状态，缺片的步号不会出现在输入确认里。
            a.frame = decoded;
            a.baseline = info.baseline_server_tick;
            a.has_baseline = info.has_baseline;
            a.updated = 0;
            a.received = a.expected = 0;
        } else {
            // 不同基准、重复槽位、相互矛盾的末片不能混成一份世界。
            if (a.frame.server_tick != decoded.server_tick || a.baseline != info.baseline_server_tick ||
                a.has_baseline != info.has_baseline || (a.received & bit) || (a.updated & info.updated_slot_mask) ||
                (a.expected && (!more || !(a.expected & bit))) || (!more && a.received >= bit) ||
                !MergeSnapshotChunk(a.frame, decoded, info)) return false;
        }
        if (!part) {
            a.effects = effects;
            a.flags = flags;
            std::copy_n(next, tail, a.tail.data());
        }
        if (!more) a.expected = uint16_t((1u << (part + 1)) - 1u);
        a.received |= bit;
        a.updated |= info.updated_slot_mask;
        if (a.received != a.expected) return false;
        decoded = a.frame;
        effects = a.effects;
        flags = a.flags;
        next = a.tail.data();
        a.received = 0;
    }
    const bool has_tactical = (flags & kTacticalFlag) != 0;
    const size_t tracers = flags & kTracerMask;

    // 先将所有字段解到临时快照。即使最后才发现事件坐标无效，也保留上一次成功接收的世界，避免显示只更新了一半的状态。
    SimWorldSnapshot candidate{};
    candidate.server_tick = decoded.server_tick;
    // 注意这里确认的是客户端输入步号。例如服务器第 104 步可能只处理到这个玩家的输入 97；本机预测应回看保存的第 97 步，远端显示按服务器步号 104 排列。
    candidate.ack_client_tick_for_receiver = decoded.ack_client_tick;
    candidate.player_count = decoded.player_count;
    candidate.building_count = decoded.building_count;
    candidate.map_crc64 = map_crc_;
    for (size_t i = 0; i < decoded.player_count; ++i)
        candidate.players[i] = std::bit_cast<SimPlayerSnapshot>(decoded.players[i]);
    std::copy_n(decoded.building_alive_masks, decoded.building_count, candidate.building_alive_masks);
    candidate.fx_event_count = uint32_t(effects);
    candidate.projectile_count = uint32_t(tracers);

    for (size_t i = 0; i < effects; ++i) {
        auto& f = candidate.fx_events[i];
        f.event.fx_type = *next++; f.event.hit_zone = *next++;
        f.event.shooter_slot = *next++; f.event.target_slot = *next++;
        f.damage = *next++; f.rewind_ticks = *next++;
        if (!ReadXYZ(next, f.event.pos) || !ReadXYZ(next, f.event.normal)) return false;
    }
    for (size_t i = 0; i < tracers; ++i) {
        if (!ReadXYZ(next, candidate.projectiles[i].pos) ||
            !ReadXYZ(next, candidate.projectiles[i].prev_pos)) return false;
    }
    if (has_tactical) {
        // 大块的 base 已经在 candidate 中准备好。这里只清空小表，验证通过后再赋值给 base。
        SimTacticalSnapshot t;
        t.local = {};
        t.hud = {};
        // 先继承上次已知的整张成绩表，再刷新本次两行和个人数据。其余玩家暂沿用旧值，丢掉一包也不会把缺少更新的行清零。
        std::copy_n(tactical_.hud.stats, kMaxPlayers, t.hud.stats);
        if (!ReadTactical(next, t)) return false;
        t.base = candidate;
        tactical_ = t;
    }
    received_tactical_ = has_tactical;
    history_.Store(decoded);
    world_ = candidate;
    received_world_ = true;
    return true;
}

void GameClientSession::QueueKills(const uint8_t* bytes, size_t size) {
    if (size <= 1 || (size - 1) % kKillBytes || (size - 1) / kKillBytes > SIM_MAX_FX_EVENTS) return;
    for (size_t i = 1; i < size; i += kKillBytes) {
        const auto* p = bytes + i;
        const NetKillEvent kill{ReadLE<uint32_t>(p), p[4], p[5], p[6], p[7]};
        if (kill.victim_slot >= kMaxPlayers || (kill.killer_slot >= kMaxPlayers && kill.killer_slot != UINT8_MAX) ||
            kill.hit_zone > 3 || kill.weapon_type > 1) continue;
        if (pending_count_ < pending_kills_.size()) pending_kills_[pending_count_++] = kill;
    }
}

void GameClientSession::PublishKills() {
    // 只有本轮最后一帧会交给上层。前面的快照即使解码成功，被后续帧覆盖的击杀仍要靠可靠通知补齐。
    const auto remember = [&](NetKillEvent kill) {
        shown_kills_[shown_next_] = kill;
        shown_next_ = (shown_next_ + 1) % kKillCapacity;
        shown_count_ = std::min(shown_count_ + 1, kKillCapacity);
    };
    for (size_t i = 0; i < world_.fx_event_count; ++i) {
        const auto& e = world_.fx_events[i].event;
        if (e.fx_type == SIM_FX_PLAYER_KILL)
            remember({world_.server_tick, e.shooter_slot, e.target_slot, e.hit_zone, 0});
    }
    size_t kept = 0;
    for (size_t i = 0; i < pending_count_; ++i) {
        const auto kill = pending_kills_[i];
        if (int32_t(kill.server_tick - world_.server_tick) > 0 || world_.fx_event_count == SIM_MAX_FX_EVENTS) {
            pending_kills_[kept++] = kill;
            continue;
        }
        const auto same = [&](const NetKillEvent& old) {
            return old.server_tick == kill.server_tick && old.killer_slot == kill.killer_slot &&
                   old.victim_slot == kill.victim_slot;
        };
        if (std::any_of(shown_kills_.begin(), shown_kills_.begin() + shown_count_, same)) continue;
        // 补报没有位置和伤害数据。把未携带的字段清零，防止沿用旧事件的坐标。
        auto& fx = world_.fx_events[world_.fx_event_count++];
        fx = {};
        fx.event.fx_type = SIM_FX_PLAYER_KILL;
        fx.event.shooter_slot = kill.killer_slot;
        fx.event.target_slot = kill.victim_slot;
        fx.event.hit_zone = kill.hit_zone;
        remember(kill);
    }
    if (received_tactical_ && tactical_.base.fx_event_count != world_.fx_event_count)
        tactical_.base = world_;
    pending_count_ = kept;
}

// 两条通道的到达顺序没有保证。先读完本轮数据，再把通知合到一份新的快照里。
void GameClientSession::Poll(ITransportBackend& backend, uint64_t now_us) {
    backend.Poll(now_us);
    bool published = false;
    std::array<uint8_t, kTrackBMaxPayload> bytes;
    ReceivedPacket meta{};
    while (backend.PopPacket(meta, bytes.data(), bytes.size())) {
        if (meta.from_peer != kServerPeerId || !meta.byte_len) continue;
        if (meta.channel == NetChannel::UnreliableFast) {
            published |= ReceiveSnapshot(bytes.data(), meta.byte_len);
        } else {
            const auto type = WireMsgType(bytes[0]);
            if (type == WireMsgType::KillFeedEvent) QueueKills(bytes.data(), meta.byte_len);
            if (type == WireMsgType::HandshakeReject && meta.byte_len == 2) rejected_ = true;
            // 线上客户端编号从 1 起，模拟里的玩家槽位从 0 起。建筑初始掩码由随后另一条可靠消息给出，中途加入的人也能看到已破坏的部件。
            if (type == WireMsgType::HandshakeAccept && meta.byte_len == 3) {
                const auto assigned = ReadLE<uint16_t>(&bytes[1]);
                if (assigned && assigned <= kMaxPlayers) slot_ = uint8_t(assigned - 1);
            }
            if (type == WireMsgType::FullBuildingSync && meta.byte_len == 1 + 8*kMaxBuildings) {
                for (size_t i = 0; i < kMaxBuildings; ++i)
                    initial_masks_[i] = ReadLE<uint64_t>(&bytes[1+8*i]);
                received_masks_ = true;
            }
        }
    }
    // 客户端只消费一次同一步号。迟到的通知留到下一份新快照，不能悄悄改写上次读过的帧。
    if (published) PublishKills();
}

bool GameClientSession::SendInput(ITransportBackend& backend, const SimInputCmd& cmd, uint64_t now_us) {
    if (!Connected()) return false;
    // 每包最多带最新连续三步的输入。例如步 10 的包丢了，步 11 的包仍可能带回步 10；若步号本身中断，旧历史不能继续按连续步号编码。
    const auto next = ToNet(cmd);
    if (input_.count && input_.commands[0].client_tick+1 != next.client_tick) input_.count = 0;
    input_.count = uint8_t(std::min<size_t>(input_.count+1, kInputRedundancy));
    for (size_t i = input_.count-1; i > 0; --i) input_.commands[i] = input_.commands[i-1];
    input_.commands[0] = next;
    // 把已成功解码的最新服务器步号附在每个输入包上。即使一个带确认的输入包丢了，下次输入仍可带回这个或更新的确认号。
    input_.last_recv_server_tick = received_world_ ? world_.server_tick : 0;
    std::array<uint8_t, 128> bytes;
    auto n = EncodeInputBundle(input_, bytes);
    return n && backend.Send(kServerPeerId, NetChannel::UnreliableFast, bytes.data(), n, now_us);
}
} // namespace bf::net
