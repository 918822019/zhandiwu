#pragma once

// 这部分是普通 C++。上层 UE 把输入交给桥接类，再取回画面数据；DLL 边界只交换约定好的 C 类型、函数和数组。
// The only contract shared with the simulation. No Unreal or Jolt headers.
#include "sim_ffi_c_abi.h"
#include <array>
#include <filesystem>
#include <vector>

namespace bf::shell {

// 量化把连续的视角和移动量变成有限范围的整数，便于核心按约定的格式消费同一条输入。
struct BfInputQuantizer {
    static SimInputCmd Quantize(float yaw_degrees, float pitch_degrees,
                                float forward, float right, uint16_t buttons) noexcept;
};

// The arrays are indexed by stable slot/instance ID, not the compact SoA index.
struct BfTransform {
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0, 0, 0, 1}; // XYZW, already LH Z-up
    std::array<float, 3> scale{0, 0, 0};       // hidden by default
};
// 一条弹迹保存前后两个位置，单位是 UE 厘米，同时缓存渲染立方体所需的中心、姿态和缩放。
struct BfTracer {
    BfTransform transform{};
    std::array<float, 3> tail{};
    std::array<float, 3> head{};
};
// 碎片事件只需建筑号和块号，发生地点可在装载地图时记住的墙块变换里查出。
struct BfDebrisTrigger {
    uint16_t building_id{};
    uint8_t piece_id{};
};
// 一份用于显示的帧，拥有自己的数组。soldiers 可用玩家槽号查找，未活动的角色用零缩放隐藏，FX 等事件则按对应 count 遍历。
struct BfFrame {
    uint64_t render_sequence{};
    std::array<BfTransform, SIM_MAX_PLAYERS> soldiers{};
    std::array<uint8_t, SIM_MAX_PLAYERS> stance{}, health{};
    std::array<uint16_t, SIM_MAX_PLAYERS> anim_id{};
    std::array<BfTracer, SIM_MAX_PROJECTILES> tracers{};
    std::array<uint64_t, SIM_MAX_BUILDINGS> alive_masks{};
    std::array<uint8_t, SIM_MAX_BUILDINGS * 64> wall_visible{};
    std::array<BfDebrisTrigger, SIM_MAX_BUILDINGS * 64> debris{};
    std::array<SimFxEvent, SIM_MAX_FX_EVENTS> fx{};
    std::array<uint8_t, SIM_MAX_FX_EVENTS> fx_damage{}, fx_rewind_ticks{};
    uint32_t player_count{}, projectile_count{}, building_count{}, debris_count{}, fx_count{};
    uint32_t local_pred_tick{}, remote_interp_tick{};
    float remote_interp_alpha{};
    uint32_t ffi_calls{};
    bool has_hud{};
    SimMatchHudState hud{};
    bool has_ui_extras{};
    SimLocalUiExtras ui_extras{};
    float last_reload_ms{};
    uint64_t rollback_count{};
    uint32_t last_ack_tick{}, last_replayed_ticks{};
    float rtt_ms{}; // local matches do not traverse a network
    std::array<float, 3> camera_position{};
};

// 函数表保存从动态库导出名称解析出的地址。宿主调用哪个版本的核心，取决于当前装载的是哪一代 DLL。
// Every symbol is resolved at load time; there is no import-library dependency.
struct BfCoreApi {
    decltype(&sim_client_create) create{};
    decltype(&sim_client_create_with_map) create_with_map{};
    decltype(&sim_client_destroy) destroy{};
    decltype(&sim_client_ingest_snapshot) ingest{};
    decltype(&sim_client_tick_and_interpolate) tick{};
    decltype(&sim_client_set_render_options) set_render_options{};
    decltype(&sim_client_get_map_crc64) get_map_crc64{};
    decltype(&sim_client_serialize_size) serialize_size{};
    decltype(&sim_client_serialize_memory) serialize_memory{};
    decltype(&sim_client_deserialize_memory) deserialize_memory{};
    decltype(&sim_client_connect_udp) connect_udp{};
    decltype(&sim_client_attach_network) attach_network{};
    decltype(&sim_client_network_state) network_state{};
    decltype(&sim_client_local_slot) local_slot{};
    // Wave 3 tactical extension (optional for older Wave 2 DLLs).
    decltype(&sim_client_ingest_tactical_snapshot) ingest_tactical{};
    decltype(&sim_client_start_local_match) start_local_match{};
    decltype(&sim_client_get_match_hud) get_match_hud{};
    decltype(&sim_client_get_ui_extras) get_ui_extras{};
    decltype(&sim_client_reset_local_match) reset_local_match{};
    // 老版 DLL 可能没有这些入口。分别检查，查不到的函数指针保留为空。
    decltype(&sim_client_load_weapons) load_weapons{};
    decltype(&sim_client_get_weapon_count) get_weapon_count{};
    decltype(&sim_client_get_weapon_info) get_weapon_info{};
    decltype(&sim_client_get_weapons_crc64) get_weapons_crc64{};
    decltype(&sim_client_get_map_info) get_map_info{};
};

// 桥接对象持有 DLL 和由该 DLL 分配的运行实例。禁止复制可避免出现两个所有者重复释放同一份资源。
// One owner and caller thread. Load/reload/close are frame-boundary operations,
// outside the steady-state rendering path.
class BfShellCoreBridge {
public:
    BfShellCoreBridge() = default;
    ~BfShellCoreBridge();
    BfShellCoreBridge(const BfShellCoreBridge&) = delete;
    BfShellCoreBridge& operator=(const BfShellCoreBridge&) = delete;

    // 地图内容取自 map。提供文件路径能帮助本地对局找到同一套动作包和装备包。
    bool Open(const std::filesystem::path& dll, const std::filesystem::path& shadow_directory,
              uint8_t local_slot = 0, const void* map = nullptr, size_t map_size = 0,
              const std::filesystem::path& map_path = {});
    // 在第一步模拟前加载。查询结果复制到调用者的结构体里，换 DLL 时不必保留旧地址。
    bool LoadWeapons(const void* data, size_t size);
    [[nodiscard]] uint32_t WeaponCount() const noexcept;
    [[nodiscard]] bool GetWeaponInfo(uint8_t id, SimWeaponInfo& out) const noexcept;
    [[nodiscard]] uint64_t WeaponsCrc64() const noexcept;
    [[nodiscard]] bool GetMapInfo(SimMapInfo& out) const noexcept;
    bool StartLocalMatch();
    bool ResetLocalMatch() noexcept;
    bool Reload();
    void Close() noexcept;
    bool AttachNetwork(const SimClientNetHooks& hooks) noexcept;
    // Internal UDP socket lifetime belongs to the DLL. Use host-owned hooks
    // instead if networking must survive a hot reload.
    bool ConnectUdp(const char* host, uint16_t port, uint64_t token) noexcept;
    bool Serialize(std::vector<uint8_t>& bytes) const;
    // CRC64 是地图字节的校验值，可用于比较加载内容是否一致。实例尚未建立时本接口返回 0。
    [[nodiscard]] uint64_t MapCrc64() const noexcept {
        return IsOpen() ? library_.api.get_map_crc64(runtime_) : 0;
    }
    // 用运行时句柄判断实例是否已创建。即使有文件路径，没有该句柄也不能向核心提交帧。
    [[nodiscard]] bool IsOpen() const noexcept { return runtime_ != nullptr; }
    // 重载核验通过后才出现新代号。ShadowPath 是这代模块的实际加载路径，可配合代号诊断使用的是哪份 DLL。
    [[nodiscard]] uint64_t Generation() const noexcept { return generation_; }
    // 实际装入进程的是此影子副本；与可被重新构建的原 DLL 路径分开。
    [[nodiscard]] const std::filesystem::path& ShadowPath() const noexcept { return shadow_path_; }

private:
    friend class BfRenderFrameBatcher;
    struct Library {
        void* module{};
        BfCoreApi api{};
    };
    static bool Load(const std::filesystem::path& source, const std::filesystem::path& shadow,
                     Library& library);
    static void Unload(Library& library, const std::filesystem::path& shadow) noexcept;
    SimClientRuntime* Create(const BfCoreApi& api, uint8_t slot) const noexcept;
    bool ApplyCachedWeapons(const BfCoreApi& api, SimClientRuntime* runtime) const noexcept;
    std::filesystem::path NextShadow(uint64_t generation) const;

    Library library_{};
    SimClientRuntime* runtime_{};
    std::filesystem::path source_, shadow_dir_, shadow_path_, cooked_dir_;
    std::vector<uint8_t> map_;
    // SWEP v1 的文件头占 16 字节，每项占 64 字节。提前留足空间，缓存时无需申请堆内存。
    std::array<uint8_t, 16 + SIM_MAX_WEAPONS * 64> weapons_{};
    size_t weapons_size_{};
    SimClientNetHooks hooks_{};
    uint64_t generation_{};
    float last_reload_ms_{};
    uint8_t local_slot_{};
    bool attached_{}, standalone_udp_{}, local_match_{};
};

// Render 消费 DLL 暂借的视图，整理成 BfFrame。取得的 Frame 引用属于这个对象，下一次 Render 会改写其内容。
class BfRenderFrameBatcher {
public:
    // snapshot may be null when no new external snapshot arrived: tick also
    // polls any attached network session. View memory is consumed immediately.
    bool Render(BfShellCoreBridge& core, const SimWorldSnapshot* snapshot,
                float render_dt, const SimInputCmd* input) noexcept;
    // 借用本批次已经组装的显示数据。下一次 Render 会更新同一份存储，需要跨帧保留时应复制。
    [[nodiscard]] const BfFrame& Frame() const noexcept { return frame_; }
    // 清空上一帧可见状态和每栋建筑是否已知的标记。下一次接到建筑差异时，会从该差异自带的旧位图开始比较。
    void Reset() noexcept { frame_ = {}; known_buildings_ = {}; }

private:
    bool Assemble(const SimRenderView& view) noexcept;
    BfFrame frame_{};
    std::array<bool, SIM_MAX_BUILDINGS> known_buildings_{};
};

} // namespace bf::shell
