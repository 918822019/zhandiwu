#include "sim_ffi.h"

#include <stdlib.h>
#include <string.h>

enum { kPredictionFrames = 128, kInterpolationFrames = 32 };

/* All persistent fields use whole 64-bit words so both builds serialize the
   same data and exclude process-local pointers, including the render view. */
// 测试专用的简化核心。用于存档的状态只含可复制的数值，让两个测试版本可以接力运行；属于特定进程地址的指针不会写入存档。
typedef struct MockState {
    uint64_t format;
    uint64_t map_crc;
    uint64_t slot;
    uint64_t coords;
    uint64_t tick;
    uint64_t position_mm;
    uint64_t remote_tick;
    uint64_t render_options;
    uint64_t masks[SIM_MAX_BUILDINGS];
    uint64_t prediction[kPredictionFrames][3];
    uint64_t interpolation[kInterpolationFrames][3];
} MockState;

struct SimClientRuntime {
    MockState state;
    SimRenderView view;
    uint8_t slot_id;
    float position[3];
};

// 测试专用的版本探针。两版临时库用不同宏编译，返回值可区别热重载后实际运行的是哪一版。
uint32_t mock_bf_core_build_id(void) {
    return MOCK_CORE_BUILD_ID;
}

// 测试 DLL 的简版构造入口用空地图转调同一创建流程，让两种创建方法维护相同的实例布局。
SimClientRuntime* sim_client_create(uint8_t slot, SimCoordSystem coords) {
    return sim_client_create_with_map(slot, coords, NULL, 0);
}

// 为每个测试客户端分配独立状态。用地图字节计算测试标识并保存槽位与坐标模式，稍后反序列化就能拒绝把另一张地图的记录套过来。
SimClientRuntime* sim_client_create_with_map(uint8_t slot, SimCoordSystem coords,
                                           const void* map, size_t size) {
    if (slot >= SIM_MAX_PLAYERS ||
        (coords != SIM_COORD_RH_YUP_METERS && coords != SIM_COORD_LH_ZUP_CENTIMETERS) ||
        (!map && size != 0)) {
        return NULL;
    }

    SimClientRuntime* ctx = calloc(1, sizeof(*ctx));
    if (ctx) {
        const uint8_t* bytes = map;
        ctx->state.format = 1;
        ctx->state.slot = slot;
        ctx->state.coords = coords;
        ctx->state.map_crc = UINT64_C(14695981039346656037);
        for (size_t i = 0; i < size; ++i) {
            ctx->state.map_crc ^= bytes[i];
            ctx->state.map_crc *= UINT64_C(1099511628211);
        }
        ctx->slot_id = slot;
    }
    return ctx;
}

// 将测试 DLL 创建的模拟实例归还给它自己的分配器，实例拥有的视图与状态随后都不可再访问。
void sim_client_destroy(SimClientRuntime* ctx) {
    free(ctx);
}

// 把服务器帧号、确认号和建筑状态记入模拟的插值历史。只保留固定窗口，并清空未使用的建筑位，便于逐字节比较恢复结果。
void sim_client_ingest_snapshot(SimClientRuntime* ctx, const SimWorldSnapshot* snapshot) {
    if (!ctx || !snapshot || snapshot->building_count > SIM_MAX_BUILDINGS) {
        return;
    }
    MockState* state = &ctx->state;
    state->remote_tick = snapshot->server_tick;
    uint64_t* frame = state->interpolation[snapshot->server_tick % kInterpolationFrames];
    frame[0] = snapshot->server_tick;
    frame[1] = snapshot->ack_client_tick_for_receiver;
    frame[2] = snapshot->building_count ? snapshot->building_alive_masks[0] : 0;
    memset(state->masks, 0, sizeof(state->masks));
    memcpy(state->masks, snapshot->building_alive_masks,
           snapshot->building_count * sizeof(state->masks[0]));
}

// 这里用整数位置代替物理计算，让两版库都能得到可精确比较的测试结果。正 dt 更新预测历史；发布时把位移换成所选单位，并建立指向本实例的视图。
const SimRenderView* sim_client_tick_and_interpolate(SimClientRuntime* ctx, float dt,
                                                     const SimInputCmd* input) {
    if (!ctx) {
        return NULL;
    }
    MockState* state = &ctx->state;
    if (dt > 0) {
        ++state->tick;
        state->position_mm += input ? (uint64_t)(128 + input->move_forward_q7) : 0;
        uint64_t* frame = state->prediction[state->tick % kPredictionFrames];
        frame[0] = state->tick;
        frame[1] = state->position_mm;
        frame[2] = input ? input->button_mask : 0;
    }

    const float scale = state->coords == SIM_COORD_LH_ZUP_CENTIMETERS ? 0.1f : 0.001f;
    ctx->position[0] = (float)state->position_mm * scale;
    ctx->view.local_pred_tick = (uint32_t)state->tick;
    ctx->view.remote_interp_tick = (uint32_t)state->remote_tick;
    ctx->view.active_player_count = 1;
    ctx->view.player_slot_ids = &ctx->slot_id;
    ctx->view.player_positions = ctx->position;
    ctx->view.building_alive_masks = state->masks;
    return &ctx->view;
}

// 把平滑和插值开关分别存入第 0、1 位。热重载用例能直接比较这两个设置是否随状态恢复。
void sim_client_set_render_options(SimClientRuntime* ctx, bool smoothing, bool interpolation) {
    if (ctx) {
        ctx->state.render_options = (uint64_t)smoothing | ((uint64_t)interpolation << 1);
    }
}

// 取测试实例保存的地图校验值，空实例返回零，便于调用方在未创建核心时安全查询。
uint64_t sim_client_get_map_crc64(const SimClientRuntime* ctx) {
    return ctx ? ctx->state.map_crc : 0;
}

// 报告待序列化的持久状态字节数，空实例返回零。调用方可先检查缓冲容量，再决定是否保存。
size_t sim_client_serialize_size(const SimClientRuntime* ctx) {
    return ctx ? sizeof(ctx->state) : 0;
}

// 只复制固定布局的 MockState。渲染视图中的指针属于当前地址空间，不写入存档；容量不足时直接返回失败。
bool sim_client_serialize_memory(const SimClientRuntime* ctx, void* out, size_t capacity) {
    if (!ctx || !out || capacity < sizeof(ctx->state)) {
        return false;
    }
    memcpy(out, &ctx->state, sizeof(ctx->state));
    return true;
}

// 把输入读入临时对象，逐项验证格式、地图、槽位及坐标系统，全部匹配才覆盖当前状态。恢复后的视图在下一次 tick 时重新建立。
bool sim_client_deserialize_memory(SimClientRuntime* ctx, const void* in, size_t length) {
    MockState saved;
    if (!ctx || !in || length != sizeof(saved)) {
        return false;
    }
    memcpy(&saved, in, sizeof(saved));
    if (saved.format != ctx->state.format || saved.map_crc != ctx->state.map_crc ||
        saved.slot != ctx->state.slot || saved.coords != ctx->state.coords) {
        return false;
    }
    ctx->state = saved;
    return true;
}
