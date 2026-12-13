#include "client_runtime.hpp"

// ============================================================================
// 文件导读：bf_core.dll 对外暴露的 26 个 C99 接口入口（FFI 门面层）
// ----------------------------------------------------------------------------
// 为什么要有这一层？
//   UE 5.8 客户端和 Raylib 查看器不会直接链接 C++ 类，而是通过标准 C 函数调用
//   bf_core.dll，避免不同编译器/引擎之间的 C++ ABI 兼容问题。
//   所有函数声明以 core/include/sim_ffi.h 为准，Windows 导出名固定在 core/bf_core.def。
//   每个入口都先做空指针检查，再转交给真正的 C++ 运行时 SimClientRuntime。
// ============================================================================
extern "C" {

// ----------------------------------------------------------------------------
// 1. 生命周期：创建与销毁客户端模拟实例
// ----------------------------------------------------------------------------

// 创建默认场景（内置靶场）的客户端模拟实例，指定本机玩家槽号与输出坐标系。
SimClientRuntime* sim_client_create(uint8_t slot, SimCoordSystem coords) {
    return SimClientRuntime::Create(slot, coords, nullptr, 0);
}

// 创建带外部 SMAP 地图字节流的客户端模拟实例（鹿特丹、战壕前哨等实战地图走这里）。
SimClientRuntime* sim_client_create_with_map(uint8_t slot, SimCoordSystem coords, const void* map, size_t size) {
    return SimClientRuntime::Create(slot, coords, map, size);
}

// 销毁客户端模拟实例，释放内部物理世界与网络资源。
void sim_client_destroy(SimClientRuntime* ctx) {
    delete ctx;
}

// ----------------------------------------------------------------------------
// 2. 资源加载与元数据查询（动作包、武器包、地图信息）
// ----------------------------------------------------------------------------

// 加载烘焙好的角色动作碰撞包（.simanim）。字节仅在本次调用期间借用，调用完即可释放。
bool sim_client_load_animation(SimClientRuntime* ctx, const void* bytes, size_t size) {
    return ctx && bytes && size && ctx->LoadAnimation({static_cast<const std::byte*>(bytes), size});
}

// 加载烘焙好的主武器数值包（weapons.simwep），替换内置的 4 把默认武器。
bool sim_client_load_weapons(SimClientRuntime* ctx, const void* bytes, size_t size) {
    return ctx && bytes && size && ctx->LoadWeapons({static_cast<const std::byte*>(bytes), size});
}

// 查询当前已加载的主武器总数（例如 Wave 11 为 8 把；未加载外部包时为 4 把）。
uint32_t sim_client_get_weapon_count(const SimClientRuntime* ctx) {
    return ctx ? ctx->WeaponCount() : 0;
}

// 按武器编号（0 起）查询单把武器的射速、伤害、弹匣等只读参数，供 UI 显示。
bool sim_client_get_weapon_info(const SimClientRuntime* ctx, uint8_t weapon_id, SimWeaponInfo* out) {
    return ctx && out && ctx->GetWeaponInfo(weapon_id, *out);
}

// 查询当前武器包的 CRC64 校验值，用于核对客户端与服务端武器数据是否一致。
uint64_t sim_client_get_weapons_crc64(const SimClientRuntime* ctx) {
    return ctx ? ctx->WeaponsCRC64() : 0;
}

// 查询当前地图的 CRC64 校验值，联机进房时必须与服务器下发的房票校验值匹配。
uint64_t sim_client_get_map_crc64(const SimClientRuntime* ctx) {
    return ctx ? ctx->MapCRC64() : 0;
}

// 查询当前地图的格式版本、主题标识、据点与出生区数量等基本信息。
bool sim_client_get_map_info(const SimClientRuntime* ctx, SimMapInfo* out) {
    if (!ctx || !out) return false;
    ctx->GetMapInfo(*out);
    return true;
}

// ----------------------------------------------------------------------------
// 3. 单机离线试玩（在 DLL 内部另开一份本地权威世界充当服务器）
// ----------------------------------------------------------------------------

// 启动单机本地对局（1 名真人 + 若干 AI 机器人），内部会复制一份地图和动作数据留作重开用。
bool sim_client_start_local_match(SimClientRuntime* ctx, const void* map, size_t map_size,
                                  const void* animation, size_t animation_size) {
    if (!ctx || !map || !map_size || !animation || !animation_size) return false;
    return ctx->StartLocalMatch({static_cast<const std::byte*>(map), map_size},
                                {static_cast<const std::byte*>(animation), animation_size});
}

// 重开当前单机本地对局（复用已缓存的地图和动作，重置比分、建筑与角色）。
bool sim_client_reset_local_match(SimClientRuntime* ctx) {
    return ctx && ctx->ResetLocalMatch();
}

// ----------------------------------------------------------------------------
// 4. 权威快照输入与每帧模拟推进（主循环核心）
// ----------------------------------------------------------------------------

// 喂入一份基础世界快照（不含据点/兵力票等战术 HUD 字段，用于早期测试或沙盘）。
void sim_client_ingest_snapshot(SimClientRuntime* ctx, const SimWorldSnapshot* snapshot) {
    if (ctx && snapshot) ctx->Ingest(*snapshot);
}

// 喂入一份完整战术快照（含基础世界状态 + 据点占领/兵力票/计分板/击杀播报）。
bool sim_client_ingest_tactical_snapshot(SimClientRuntime* ctx, const SimTacticalSnapshot* snapshot) {
    return ctx && snapshot && ctx->Ingest(snapshot->base, snapshot);
}

// 宿主每渲染一帧调用一次：累加 dt、执行 60 Hz 预测与网络收发，返回已转成目标坐标系的画面视图。
const SimRenderView* sim_client_tick_and_interpolate(SimClientRuntime* ctx, float dt, const SimInputCmd* input) {
    return ctx ? ctx->TickAndInterpolate(dt, input) : nullptr;
}

// 调试开关：控制是否启用回滚误差平滑（F1）以及远端玩家插值（F3）。
void sim_client_set_render_options(SimClientRuntime* ctx, bool smoothing, bool interpolation) {
    if (ctx) ctx->SetRenderOptions(smoothing, interpolation);
}

// ----------------------------------------------------------------------------
// 5. 界面与 HUD 数据读取
// ----------------------------------------------------------------------------

// 读取当前战术对局的 HUD 状态（兵力票、旗点进度、计分板、本机弹药与血量）。
bool sim_client_get_match_hud(const SimClientRuntime* ctx, SimMatchHudState* out) {
    return ctx && out && ctx->GetMatchHud(*out);
}

// 读取本机额外 UI 提示（翻越提示、复活倒计时、可接管队友槽号、往返延迟 RTT 等）。
bool sim_client_get_ui_extras(const SimClientRuntime* ctx, SimLocalUiExtras* out) {
    if (!ctx || !out) return false;
    ctx->GetUiExtras(*out);
    return true;
}

// ----------------------------------------------------------------------------
// 6. 联机网络接入（自定义回调钩子 或 内置 UDP 直连独服）
// ----------------------------------------------------------------------------

// 挂载宿主自定义的网络收发回调（基础快照模式，常用于测试沙盘或模拟弱网）。
bool sim_client_attach_network(SimClientRuntime* ctx, const SimClientNetHooks* hooks) {
    return ctx && hooks && ctx->AttachNetwork(*hooks);
}

// 挂载宿主自定义的网络收发回调（战术快照模式，额外提供拉取战术 HUD 数据的函数指针）。
bool sim_client_attach_tactical_network(SimClientRuntime* ctx, const SimClientNetHooks* hooks,
                                        SimClientTacticalFetch fetch) {
    return ctx && hooks && fetch && ctx->AttachNetwork(*hooks, fetch);
}

// 让 DLL 内部创建内置 UDP 连接并携带大厅签发的入场令牌直连指定独立服务器。
bool sim_client_connect_udp(SimClientRuntime* ctx, const char* host, uint16_t port, uint64_t token) {
    return ctx && ctx->ConnectUdp(host, port, token);
}

// 查询当前联机状态（离线 / 握手中 / 已连上 / 断开等）。
SimClientNetState sim_client_network_state(const SimClientRuntime* ctx) {
    return ctx ? ctx->NetworkState() : SIM_NET_OFFLINE;
}

// 查询本机当前实际控制的玩家槽号（联机由服务器分配，小队换人后也会跟着变；无效返回 255）。
uint8_t sim_client_local_slot(const SimClientRuntime* ctx) {
    return ctx ? ctx->LocalSlot() : UINT8_MAX;
}

// ----------------------------------------------------------------------------
// 7. DLL 热重载状态保存与恢复（开发期按 F5 替换 bf_core.dll 不丢当前位置）
// ----------------------------------------------------------------------------

// 查询热重载存档所需的固定字节数，宿主据此分配连续内存缓冲区。
size_t sim_client_serialize_size(const SimClientRuntime* ctx) {
    return ctx ? ctx->SerializeSize() : 0;
}

// 将旧 DLL 实例里的预测状态、物理接触与当前快照打包写入宿主内存（带 CRC64 保护头）。
bool sim_client_serialize_memory(const SimClientRuntime* ctx, void* out, size_t capacity) {
    return ctx && ctx->Serialize(out, capacity);
}

// 从宿主内存校验并恢复状态到新加载的 DLL 实例中，校验不通过时返回 false 以便回退。
bool sim_client_deserialize_memory(SimClientRuntime* ctx, const void* in, size_t length) {
    return ctx && ctx->Deserialize(in, length);
}

} // extern "C"
