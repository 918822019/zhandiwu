#include "sim_ffi_c_abi.h"
#include <array>
#include <cmath>
#include <cstring>
#include <new>

// This test DLL independently exercises the ABI, including borrowed SoA arrays.
// Serializable fields contain no host addresses, transient views or callbacks.
// 测试 DLL 只实现桥接器需要的接口，使渲染输入可预期。可保存的状态单独放在这里，跨热重载时不会带入已经失效的数组地址。
struct MockState {
    SimWorldSnapshot snapshot{};
    uint64_t old_masks[SIM_MAX_BUILDINGS]{};
    uint64_t ticks{};
    float accumulator{};
    uint8_t slot{};
    SimCoordSystem coordinates{};
    SimInputCmd command{};
};
// 下面这些数组归当前运行实例所有。SoA 表示“按字段分组”，例如把所有位置连续放在 positions 中。
// view 借出这些数组的地址。下一帧会重写同一块内存，所以宿主要在本帧就把需要的值取走。
struct SimClientRuntime {
    MockState state{};
    SimRenderView view{};
    std::array<uint8_t, SIM_MAX_PLAYERS> slots{}, stances{}, health{};
    std::array<uint16_t, SIM_MAX_PLAYERS> anims{};
    std::array<float, SIM_MAX_PLAYERS * 3> positions{};
    std::array<float, SIM_MAX_PLAYERS * 4> rotations{};
    std::array<float, SIM_MAX_PROJECTILES * 3> heads{}, tails{};
    std::array<SimDestructionDiff, SIM_MAX_BUILDINGS> diffs{};
    std::array<SimFxEvent, SIM_MAX_FX_EVENTS> events{};
#ifdef BF_MOCK_UI_EXTENSIONS
    std::array<uint8_t, SIM_MAX_FX_EVENTS> damage{}, rewind_ticks{};
#endif
    SimClientNetHooks hooks{};
    bool attached{};
    bool pending_ingest{}, unexpected_ingest{};
};

extern "C" {
// 替身只记录槽号和坐标约定。带地图的创建入口也委托到这里，地图格式的校验另由真实核心承担。
SimClientRuntime* sim_client_create(uint8_t slot, SimCoordSystem coordinates) {
    auto* runtime = new (std::nothrow) SimClientRuntime{};
    if (runtime) { runtime->state.slot = slot; runtime->state.coordinates = coordinates; }
    return runtime;
}
// 替身只需要槽号和坐标模式，地图字节未参与运算，因此转交给基础创建函数。
SimClientRuntime* sim_client_create_with_map(uint8_t slot, SimCoordSystem coordinates,
                                            const void*, size_t) {
    return sim_client_create(slot, coordinates);
}
// 由创建对象的测试 DLL 释放运行时，宿主不会直接 delete 跨模块对象。
void sim_client_destroy(SimClientRuntime* ctx) { delete ctx; }
void sim_client_ingest_snapshot(SimClientRuntime* ctx, const SimWorldSnapshot* snapshot) {
    // Independently enforce one ingest call before each tick, even on frames
    // with no new network packet.
    // 允许快照为空，但同一渲染帧只接收一次 ingest。连续调两次会留下标志，取视图时就会发现宿主顺序有误。
    if (ctx->pending_ingest) ctx->unexpected_ingest = true;
    ctx->pending_ingest = true;
    if (snapshot) ctx->state.snapshot = *snapshot;
}
const SimRenderView* sim_client_tick_and_interpolate(SimClientRuntime* ctx, float dt,
                                                     const SimInputCmd* input) {
    // 桥接器按帧先送一次快照（可以为空），再取一次视图。替身记录调用顺序，违反约定就返回空指针让测试发现。
    if (!ctx->pending_ingest || ctx->unexpected_ingest) return nullptr;
    ctx->pending_ingest = false;
    auto& s = ctx->state;
    auto& v = ctx->view;
    auto& snap = s.snapshot;
    if (ctx->attached) {
        SimClientNetFrame frame{};
        if (ctx->hooks.poll(ctx->hooks.user, &frame) == SIM_NET_CONNECTED && frame.latest)
            snap = *frame.latest;
    }
    if (input) s.command = *input;
    // 本测试用 144 Hz 刷新画面、60 Hz 推进模拟。每帧把经过的秒数存起来，攒够一步才扣掉这段时间。
    // 剩余的小数留给下一帧，避免每帧直接取整导致时间白白丢失。
    s.accumulator += dt;
    while (s.accumulator >= 1.0f / 60) {
        s.accumulator -= 1.0f / 60;
        ++s.ticks;
        if (ctx->attached) ctx->hooks.send_input(ctx->hooks.user, &s.command);
    }
    v = {};
    v.local_pred_tick = static_cast<uint32_t>(s.ticks);
    v.remote_interp_tick = snap.server_tick;
    v.player_slot_ids = ctx->slots.data();
    v.player_positions = ctx->positions.data();
    v.player_quaternions = ctx->rotations.data();
    v.player_anim_ids = ctx->anims.data();
    v.player_stances = ctx->stances.data();
    v.player_health = ctx->health.data();
    // 用核心的米制位置造测试输入，再按宿主要求输出。切到 UE 模式时 (x,y,z) 变成 (z,x,y) 并乘 100，壳层可直接以厘米核对。
    const auto convert = [&](const float* in, float* out) {
        if (s.coordinates == SIM_COORD_LH_ZUP_CENTIMETERS) {
            out[0] = in[2] * 100; out[1] = in[0] * 100; out[2] = in[1] * 100;
        } else std::memcpy(out, in, 3 * sizeof(float));
    };
    for (uint32_t i = 0; i < snap.player_count; ++i) {
        const auto& p = snap.players[i];
        if (!p.active) continue;
        // j 只数当前活跃角色。另存原始 slot_id 后，即使输入快照按槽号倒序排列，桥接器也能把角色映射回正确显示对象。
        const auto j = v.active_player_count++;
        ctx->slots[j] = p.slot_id;
        ctx->anims[j] = p.anim_id;
        ctx->stances[j] = p.stance;
        ctx->health[j] = p.health;
        convert(p.pos, ctx->positions.data() + j * 3);
        const float half_yaw = p.yaw_q16 * (3.14159265358979323846f / 65536.0f);
        ctx->rotations[j * 4] = ctx->rotations[j * 4 + 1] = 0;
        ctx->rotations[j * 4 + 2] = std::sin(half_yaw);
        ctx->rotations[j * 4 + 3] = std::cos(half_yaw);
    }
    v.active_projectile_count = snap.projectile_count;
    v.projectile_positions = ctx->heads.data();
    v.projectile_prev_pos = ctx->tails.data();
    for (uint32_t i = 0; i < snap.projectile_count; ++i) {
        convert(snap.projectiles[i].pos, ctx->heads.data() + i * 3);
        convert(snap.projectiles[i].prev_pos, ctx->tails.data() + i * 3);
    }
    v.building_count = snap.building_count;
    v.building_alive_masks = snap.building_alive_masks;
    v.destruction_diffs = ctx->diffs.data();
    for (uint16_t i = 0; i < snap.building_count; ++i) {
        const auto before = s.old_masks[i], after = snap.building_alive_masks[i];
        // 比较同一栋建筑前后两份状态，仅遍历从存在变为消失的块，以便检查外壳产生的碎片数量。
        const auto collapsed = before & ~after;
        if (collapsed) {
            uint16_t count = 0;
            for (uint64_t bits = collapsed; bits; bits &= bits - 1) ++count;
            ctx->diffs[v.destruction_diff_count++] = {i, count, before, after, collapsed};
        }
        s.old_masks[i] = after;
    }
    v.fx_event_count = snap.fx_event_count;
    v.fx_events = ctx->events.data();
#ifdef BF_MOCK_UI_EXTENSIONS
    // 同一份源码编译出两种 DLL。只有带扩展的版本才提供这两列数据，测试可据此检查缺列时的回退值。
    v.fx_damage = ctx->damage.data();
    v.fx_rewind_ticks = ctx->rewind_ticks.data();
#endif
    for (uint32_t i = 0; i < snap.fx_event_count; ++i) {
#ifdef BF_MOCK_UI_EXTENSIONS
        ctx->damage[i] = snap.fx_events[i].damage;
        ctx->rewind_ticks[i] = snap.fx_events[i].rewind_ticks;
#endif
        ctx->events[i] = snap.fx_events[i].event;
        convert(snap.fx_events[i].event.pos, ctx->events[i].pos);
    }
    // 同一份快照可能连续显示多帧。事件已经复制到 events，清空计数才能避免下一帧再播一次。
    snap.fx_event_count = 0;
    return &v;
}
// 保留与真实 DLL 相同的导出签名。替身使用给定快照产生可预测视图，这里不切换平滑或插值算法。
void sim_client_set_render_options(SimClientRuntime*, bool, bool) {}
// 返回测试快照记录的地图校验值；此替身没有加载或重新计算真实地图的校验值。
uint64_t sim_client_get_map_crc64(const SimClientRuntime* ctx) { return ctx->state.snapshot.map_crc64; }
// 返回保存 MockState 所需的固定字节数，宿主据此预分配迁移缓冲区。
size_t sim_client_serialize_size(const SimClientRuntime*) { return sizeof(MockState); }
// 存档只复制状态值，包括当前快照与未用完的时间。回调和借出的数组指针依赖本次加载，新实例必须自己持有。
bool sim_client_serialize_memory(const SimClientRuntime* ctx, void* out, size_t capacity) {
    if (!out || capacity < sizeof(MockState)) return false;
    std::memcpy(out, &ctx->state, sizeof(MockState));
    return true;
}
// 读取端要求长度与 MockState 完全一致才接受，避免把旧布局或不完整的数据误当成当前运行时的完整状态。
bool sim_client_deserialize_memory(SimClientRuntime* ctx, const void* in, size_t size) {
    if (!in || size != sizeof(MockState)) return false;
    std::memcpy(&ctx->state, in, size);
    return true;
}
// 替身不自行打开 UDP 套接字，这条连接入口固定失败。测试需要网络输入时使用宿主回调。
bool sim_client_connect_udp(SimClientRuntime*, const char*, uint16_t, uint64_t) { return false; }
// 连接由测试宿主提供。收和发的回调都必须存在，之后通过同一个 user 上下文找到测试会话。
bool sim_client_attach_network(SimClientRuntime* ctx, const SimClientNetHooks* hooks) {
    if (!hooks || !hooks->poll || !hooks->send_input) return false;
    ctx->hooks = *hooks;
    ctx->attached = true;
    return true;
}
// 替身没有异步握手过程，用是否已挂接网络回调来模拟在线或离线状态。
SimClientNetState sim_client_network_state(const SimClientRuntime* ctx) {
    return ctx->attached ? SIM_NET_CONNECTED : SIM_NET_OFFLINE;
}
// 返回创建替身时保存的角色槽号，恢复测试状态后仍从同一字段读取。
uint8_t sim_client_local_slot(const SimClientRuntime* ctx) { return ctx->state.slot; }
// 替身通过普通快照入口提供基本显示数据，下面的 HUD 返回清零状态。实际计分与占点行为需由真实核心验证。
bool sim_client_ingest_tactical_snapshot(SimClientRuntime* ctx, const SimTacticalSnapshot* snapshot) {
    if (!snapshot) return false;
    sim_client_ingest_snapshot(ctx, &snapshot->base);
    return true;
}
// 非空输出填一份零初始化 HUD 以满足接口契约；这个测试 DLL 不负责生成真实比赛比分。
bool sim_client_get_match_hud(const SimClientRuntime*, SimMatchHudState* out) {
    if (!out) return false;
    *out = {};
    return true;
}
#ifdef BF_MOCK_UI_EXTENSIONS
// 填固定的测试辅助字段，每逢 tick 为 17 的倍数返回失败，使宿主可以检查失败帧是否还错误使用上帧提示。
bool sim_client_get_ui_extras(const SimClientRuntime* ctx, SimLocalUiExtras* out) {
    if (!ctx || !out) return false;
    *out = {120, 3, 48, 5, 7, 1, 4, 107.5f, 16.0f, 8.0f, 2};
    // Simulate a transient failure to check that last frame's data expires.
    return ctx->state.ticks % 17 != 0;
}
// 测试替身清零自己保存的 MockState，同时保留创建时的角色槽号和输出坐标模式，用来让宿主测试重置后的读取行为。
bool sim_client_reset_local_match(SimClientRuntime* ctx) {
    if (!ctx) return false;
    const auto slot = ctx->state.slot;
    const auto coordinates = ctx->state.coordinates;
    ctx->state = {};
    ctx->state.slot = slot;
    ctx->state.coordinates = coordinates;
    return true;
}
#endif
}
