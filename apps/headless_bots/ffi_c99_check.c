#include "sim_ffi.h"

// C99 用这个数组长度做编译期检查。字段偏移一旦改变，长度会成为负数，编译立即报错；由此发现两端的内存布局失配。
typedef char sim_c99_keeps_button_offset[offsetof(SimInputCmd, button_mask) == 22 ? 1 : -1];
typedef char sim_c99_keeps_alpha_offset[offsetof(SimInputCmd, view_interp_alpha_q8) == 24 ? 1 : -1];
typedef char sim_c99_ui_extras_size[sizeof(SimLocalUiExtras) == 24 ? 1 : -1];
typedef char sim_c99_ui_extras_rtt_offset[offsetof(SimLocalUiExtras, rtt_ms) == 8 ? 1 : -1];

// 从普通 C 调用者的角度先检查空指针、非本地对局的重置和初始默认值，再注入含多个角色的战术快照核对 UI 辅助字段。
static bool check_ui_extras(SimClientRuntime* runtime, const SimRenderView* view) {
    SimLocalUiExtras extras;
    SimTacticalSnapshot snapshot = {0};
    if (sim_client_get_ui_extras(NULL, &extras) || sim_client_get_ui_extras(runtime, NULL) ||
        sim_client_reset_local_match(runtime) || !sim_client_get_ui_extras(runtime, &extras) ||
        extras.squad_next_slot != UINT8_MAX || extras.can_vault_hint != 0) {
        return false;
    }

    snapshot.base.building_count = 1;
    snapshot.base.building_alive_masks[0] = view->building_alive_masks[0];
    snapshot.base.player_count = 6;
    snapshot.base.players[0] = (SimPlayerSnapshot){.slot_id = 0, .active = 1, .health = 100};
    snapshot.base.players[1] = (SimPlayerSnapshot){.slot_id = 2, .active = 1, .health = 100, .pos = {9, 0, 0}};
    snapshot.base.players[2] = (SimPlayerSnapshot){.slot_id = 1, .active = 1, .health = 100};
    snapshot.base.players[3] = (SimPlayerSnapshot){.slot_id = 8, .active = 1, .health = 100};
    snapshot.base.players[4] = (SimPlayerSnapshot){.slot_id = 4, .active = 1, .health = 0};
    snapshot.base.players[5] = (SimPlayerSnapshot){.slot_id = 6, .active = 1, .health = 100, .pos = {2, 0, 0}};
    // 伪造快照中的角色距离、阵营和存活状态不同。这里期望建议下一个队员是槽 6，并原样读回滑行及冷却计数。
    snapshot.local.stance = SIM_STANCE_SLIDE;
    snapshot.local.slide_ticks = 3;
    snapshot.local.slide_cooldown = 30;
    snapshot.local.fire_cooldown = 5;
    return sim_client_ingest_tactical_snapshot(runtime, &snapshot) &&
           sim_client_get_ui_extras(runtime, &extras) && extras.squad_next_slot == 6 &&
           extras.can_vault_hint == 0 && extras.slide_ticks == 3 &&
           extras.slide_cooldown == 30 && extras.fire_cooldown == 5;
}

// 从 C 代码调用创建、取视图和销毁，验证入口能在实际运行中使用。dt 为零时，可以先读初始场景而不推进模拟。
bool sim_ffi_c99_smoke(void) {
    SimInputCmd input = {0};
    SimClientRuntime* runtime = sim_client_create(0, SIM_COORD_RH_YUP_METERS);
    if (runtime == NULL) {
        return false;
    }
    const SimRenderView* view = sim_client_tick_and_interpolate(runtime, 0.0f, &input);
    const bool valid = view != NULL && view->building_count == 1 && view->active_player_count == 1 &&
                       sim_client_serialize_size(runtime) != 0 && sim_client_get_map_crc64(runtime) != 0 &&
                       check_ui_extras(runtime, view);
    sim_client_destroy(runtime);
    return valid;
}

#ifdef SIM_FFI_C99_STANDALONE
// 独立构建此 C99 验收程序时，将布尔检查结果换成进程退出码：成功为 0，失败为 1。
int main(void) {
    return sim_ffi_c99_smoke() ? 0 : 1;
}
#endif
