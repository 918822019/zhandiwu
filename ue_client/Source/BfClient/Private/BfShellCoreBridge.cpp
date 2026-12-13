#include "BfShellCoreBridge.h"

// DLL 是程序运行时可以装入的一组函数。这个文件把 UE 客户端与模拟核心连接起来，也能单独编译进测试程序。
// 从 Open 看装载与实例创建，从 Render 看每帧的数据流，从 Reload 看新旧实例如何交接。

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <cmath>
#include <cstring>
#include <system_error>

namespace bf::shell {
namespace {
// 一整圈对应 65536 个刻度，先对 360 度取余，再转为无符号 16 位整数。因此小于零的朝向也能用同一圈的刻度表示。
uint16_t QuantizeAngle(float degrees) noexcept {
    if (!std::isfinite(degrees)) return 0;
    // Truncate toward zero in signed space, then wrap modulo one turn.
    const auto units = static_cast<int32_t>(std::fmod(static_cast<double>(degrees), 360.0)
                                            * (65536.0 / 360.0));
    return static_cast<uint16_t>(units);
}
// 将连续移动轴截到 [-1,1] 后乘 127，得到有符号的八位命令值。正负方向得以保留，非有限值回落为静止。
int8_t QuantizeMove(float axis) noexcept {
    if (!std::isfinite(axis)) return 0;
    return static_cast<int8_t>(std::clamp(axis, -1.0f, 1.0f) * 127.0f);
}
template <typename T>
// 按导出名向 Windows 查询函数地址，装入当前这一代 DLL 的函数表。找不到必需符号时上层会放弃加载。
bool Bind(HMODULE module, const char* name, T& function) noexcept {
    const FARPROC address = GetProcAddress(module, name);
    static_assert(sizeof(address) == sizeof(function));
    std::memcpy(&function, &address, sizeof(function));
    return function != nullptr;
}
} // namespace

// 这里只写玩家当下可以提供的角度、前后左右和按键；一条画面帧输入在哪些模拟步被使用，由核心分配步号。
SimInputCmd BfInputQuantizer::Quantize(float yaw_degrees, float pitch_degrees,
                                       float forward, float right, uint16_t buttons) noexcept {
    SimInputCmd cmd{};
    cmd.yaw_q16 = QuantizeAngle(yaw_degrees);
    cmd.pitch_q16 = QuantizeAngle(pitch_degrees);
    cmd.move_forward_q7 = QuantizeMove(forward);
    cmd.move_right_q7 = QuantizeMove(right);
    cmd.button_mask = buttons;
    // The core assigns tick and interpolation metadata at each 60 Hz step.
    return cmd;
}

// 宿主即使没有显式调用 Close，C++ 对象离开作用域时也会执行同样的释放步骤。
BfShellCoreBridge::~BfShellCoreBridge() { Close(); }

bool BfShellCoreBridge::Load(const std::filesystem::path& source,
                             const std::filesystem::path& shadow, Library& library) {
    // Windows 加载中的 DLL 可能被锁定。每次加载先复制到新的临时文件，程序继续运行时仍可重新构建原文件。
    // Never overwrite a loaded DLL, or the original build output.
    if (!CopyFileW(source.c_str(), shadow.c_str(), TRUE)) return false;
    // The core may be built with a different C++ toolchain. Its CRT remains
    // private; explicit dependency directories are searched without PATH/CWD.
    const auto parent = source.parent_path();
    const auto source_cookie = AddDllDirectory(parent.c_str());
    wchar_t dependency_dir[32768]{};
    const DWORD directory_len = GetEnvironmentVariableW(L"BF_CORE_DEPENDENCY_DIR",
        dependency_dir, static_cast<DWORD>(std::size(dependency_dir)));
    const auto dependency_cookie = directory_len && directory_len < std::size(dependency_dir)
        ? AddDllDirectory(dependency_dir) : nullptr;
    HMODULE module = LoadLibraryExW(shadow.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (dependency_cookie) RemoveDllDirectory(dependency_cookie);
    if (source_cookie) RemoveDllDirectory(source_cookie);
    if (!module) {
        DeleteFileW(shadow.c_str());
        return false;
    }
    library.module = module;
    auto& api = library.api;
#define BF_BIND(field, name) Bind(module, #name, api.field)
    const bool complete =
        BF_BIND(create, sim_client_create) &&
        BF_BIND(create_with_map, sim_client_create_with_map) &&
        BF_BIND(destroy, sim_client_destroy) &&
        BF_BIND(ingest, sim_client_ingest_snapshot) &&
        BF_BIND(tick, sim_client_tick_and_interpolate) &&
        BF_BIND(set_render_options, sim_client_set_render_options) &&
        BF_BIND(get_map_crc64, sim_client_get_map_crc64) &&
        BF_BIND(serialize_size, sim_client_serialize_size) &&
        BF_BIND(serialize_memory, sim_client_serialize_memory) &&
        BF_BIND(deserialize_memory, sim_client_deserialize_memory) &&
        BF_BIND(connect_udp, sim_client_connect_udp) &&
        BF_BIND(attach_network, sim_client_attach_network) &&
        BF_BIND(network_state, sim_client_network_state) &&
        BF_BIND(local_slot, sim_client_local_slot);
    BF_BIND(start_local_match, sim_client_start_local_match);
    BF_BIND(get_ui_extras, sim_client_get_ui_extras);
    BF_BIND(reset_local_match, sim_client_reset_local_match);
    // 只尝试查询这五个入口，不把它们计入必需函数。旧的测试 DLL 仍可照常运行。
    BF_BIND(load_weapons, sim_client_load_weapons);
    BF_BIND(get_weapon_count, sim_client_get_weapon_count);
    BF_BIND(get_weapon_info, sim_client_get_weapon_info);
    BF_BIND(get_weapons_crc64, sim_client_get_weapons_crc64);
    BF_BIND(get_map_info, sim_client_get_map_info);
    const bool tactical_ingest = BF_BIND(ingest_tactical, sim_client_ingest_tactical_snapshot);
    const bool tactical_hud = BF_BIND(get_match_hud, sim_client_get_match_hud);
#undef BF_BIND
    // 必需的函数缺一不可。战术快照与 HUD 查询作为配对扩展，要么都能找到，要么都缺省；开始本地对局另行检查。
    // Both extension symbols must be present together, or both absent.
    if (!complete || tactical_ingest != tactical_hud) Unload(library, shadow);
    return complete && tactical_ingest == tactical_hud;
}

// 释放 Windows 对模块的引用后才删除影子副本，再清空函数表，防止下一次调用跳到已卸载的代码。
void BfShellCoreBridge::Unload(Library& library, const std::filesystem::path& shadow) noexcept {
    if (library.module) {
        FreeLibrary(static_cast<HMODULE>(library.module));
        if (!shadow.empty()) DeleteFileW(shadow.c_str());
    }
    library = {};
}

// SimClientRuntime 是不透明句柄：内存布局由 DLL 决定，宿主只保存指针并调用配套的 create、destroy 等接口。
SimClientRuntime* BfShellCoreBridge::Create(const BfCoreApi& api, uint8_t slot) const noexcept {
    // 在创建实例时声明希望使用 UE 坐标（左手、Z 轴向上、厘米）。核心按该约定返回渲染视图，显示层可直接使用。
    return map_.empty() ? api.create(slot, SIM_COORD_LH_ZUP_CENTIMETERS)
        : api.create_with_map(slot, SIM_COORD_LH_ZUP_CENTIMETERS, map_.data(), map_.size());
}

// 每一代加载生成不同文件名，新旧模块可以在状态核验期间同时存在。generation 只在成功换代后推进。
std::filesystem::path BfShellCoreBridge::NextShadow(uint64_t generation) const {
    return shadow_dir_ / (L"bf_core_ue_gen" + std::to_wstring(generation) + L".dll");
}

// 打开时桥接对象会复制地图字节，日后重载无需再向调用者索取原数组。地址为空时，长度也必须为零。
bool BfShellCoreBridge::Open(const std::filesystem::path& dll,
                             const std::filesystem::path& shadow_directory,
                             uint8_t local_slot, const void* map, size_t map_size,
                             const std::filesystem::path& map_path) {
    if (IsOpen() || local_slot >= SIM_MAX_PLAYERS || ((map == nullptr) != (map_size == 0)))
        return false;
    std::error_code ec;
    source_ = std::filesystem::absolute(dll, ec);
    if (ec) return false;
    // 旧图直接放在内容目录，新图多一层 maps。两种图共用根目录的动作包和装备包。
    if (!map_path.empty()) {
        cooked_dir_ = std::filesystem::absolute(map_path, ec).parent_path();
        if (ec) return false;
        if (cooked_dir_.filename() == "maps") cooked_dir_ = cooked_dir_.parent_path();
    } else {
        // 只传地图字节的旧调用方仍从 DLL 旁查找。开发时 DLL 也可能在仓库的 build 目录。
        cooked_dir_ = source_.parent_path() / "cooked_sim_data";
        if (!std::filesystem::exists(cooked_dir_, ec))
            cooked_dir_ = source_.parent_path().parent_path() / "cooked_sim_data";
        if (ec) return false;
    }
    // Per-owner subdirectory avoids conflicts with other processes and PIE worlds.
    shadow_dir_ = std::filesystem::absolute(shadow_directory, ec);
    if (ec) return false;
    static volatile LONG sequence = 0;
    shadow_dir_ /= std::to_wstring(GetCurrentProcessId()) + L"_" +
                   std::to_wstring(GetTickCount64()) + L"_" +
                   std::to_wstring(InterlockedIncrement(&sequence));
    std::filesystem::create_directories(shadow_dir_, ec);
    if (ec) return false;
    if (map_size) {
        const auto* first = static_cast<const uint8_t*>(map);
        map_.assign(first, first + map_size);
    }
    local_slot_ = local_slot;
    shadow_path_ = NextShadow(1);
    if (!Load(source_, shadow_path_, library_)) { Close(); return false; }
    runtime_ = Create(library_.api, local_slot_);
    if (!runtime_) { Close(); return false; }
    generation_ = 1;
    return true;
}

void BfShellCoreBridge::Close() noexcept {
    // 先用这代 DLL 自己的函数销毁实例，再卸载 DLL。顺序颠倒后，指针所指的函数可能已不存在。
    if (runtime_) library_.api.destroy(runtime_);
    runtime_ = nullptr;
    Unload(library_, shadow_path_);
    if (!shadow_dir_.empty()) RemoveDirectoryW(shadow_dir_.c_str());
    shadow_path_.clear();
    shadow_dir_.clear();
    source_.clear();
    cooked_dir_.clear();
    map_.clear();
    weapons_size_ = 0;
    hooks_ = {};
    generation_ = 0;
    last_reload_ms_ = 0.f;
    local_match_ = attached_ = standalone_udp_ = false;
}

// 网络有两条路径。宿主可以提供收包和发输入的回调并保持自己的会话，也可让 DLL 自己打开 UDP 套接字；这里限制二者互斥。
bool BfShellCoreBridge::AttachNetwork(const SimClientNetHooks& hooks) noexcept {
    if (!IsOpen() || local_match_ || standalone_udp_ || attached_ || !hooks.poll || !hooks.send_input) return false;
    hooks_ = hooks;
    attached_ = library_.api.attach_network(runtime_, &hooks_);
    return attached_;
}

// 这条接口由 DLL 自己持有网络连接，返回值表示连接请求能否启动。成功后桥接会拒绝热重载，以免卸载模块时丢掉套接字状态。
bool BfShellCoreBridge::ConnectUdp(const char* host, uint16_t port, uint64_t token) noexcept {
    if (!IsOpen() || local_match_ || attached_ || standalone_udp_ || !host) return false;
    standalone_udp_ = library_.api.connect_udp(runtime_, host, port, token);
    return standalone_udp_;
}

// 核心先校验内容，成功后才覆盖缓存。误传坏文件时，下一次重载仍能用上次成功的版本。
bool BfShellCoreBridge::LoadWeapons(const void* data, size_t size) {
    if (!IsOpen() || !library_.api.load_weapons || !data || !size || size > weapons_.size() ||
        !library_.api.load_weapons(runtime_, data, size)) return false;
    std::memcpy(weapons_.data(), data, size);
    weapons_size_ = size;
    return true;
}

// 没有缓存就沿用核心自带的目录。已经有缓存时，新实例必须能读懂同一份内容。
bool BfShellCoreBridge::ApplyCachedWeapons(const BfCoreApi& api, SimClientRuntime* runtime) const noexcept {
    return !weapons_size_ || (api.load_weapons && api.load_weapons(runtime, weapons_.data(), weapons_size_));
}

uint32_t BfShellCoreBridge::WeaponCount() const noexcept {
    return IsOpen() && library_.api.get_weapon_count ? library_.api.get_weapon_count(runtime_) : 0;
}

bool BfShellCoreBridge::GetWeaponInfo(uint8_t id, SimWeaponInfo& out) const noexcept {
    out = {};
    return IsOpen() && library_.api.get_weapon_info && library_.api.get_weapon_info(runtime_, id, &out);
}

uint64_t BfShellCoreBridge::WeaponsCrc64() const noexcept {
    return IsOpen() && library_.api.get_weapons_crc64 ? library_.api.get_weapons_crc64(runtime_) : 0;
}

bool BfShellCoreBridge::GetMapInfo(SimMapInfo& out) const noexcept {
    out = {};
    return IsOpen() && library_.api.get_map_info && library_.api.get_map_info(runtime_, &out);
}

// 启动本地对局前备齐资源。此模式与已连接的网络会话互斥，不产生网络往返时延。
bool BfShellCoreBridge::StartLocalMatch() {
    if (!IsOpen() || !library_.api.start_local_match || map_.empty() || attached_ || standalone_udp_ || local_match_) return false;
    std::ifstream file(cooked_dir_ / "bf_tactical.simanim", std::ios::binary);
    if (!file) return false;
    std::vector<char> anim{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    // 优先使用调用方已选定的包。旧内容可缺少 SWEP，但现有文件损坏时不能悄悄换成别的目录。
    if (weapons_size_) {
        if (!ApplyCachedWeapons(library_.api, runtime_)) return false;
    } else if (library_.api.load_weapons) {
        const auto path = cooked_dir_ / "weapons.simwep";
        std::error_code ec;
        if (std::filesystem::exists(path, ec)) {
            const auto size = std::filesystem::file_size(path, ec);
            if (ec || !size || size > weapons_.size()) return false;
            std::ifstream pack(path, std::ios::binary);
            decltype(weapons_) bytes{};
            if (!pack.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)) ||
                !LoadWeapons(bytes.data(), static_cast<size_t>(size))) return false;
        }
        if (ec) return false;
    }
    local_match_ = library_.api.start_local_match(runtime_, map_.data(), map_.size(), anim.data(), anim.size());
    return local_match_;
}

// 只有实例已打开且核心导出相应扩展函数时才请求重置，返回值沿用该函数的执行结果；旧版 DLL 缺少入口时返回 false。
bool BfShellCoreBridge::ResetLocalMatch() noexcept {
    return IsOpen() && library_.api.reset_local_match && library_.api.reset_local_match(runtime_);
}

// 先向核心查询本次快照所需的字节数，再调整宿主缓冲区并请 DLL 填充。调用者持有这份副本，可跨 DLL 换代保存。
bool BfShellCoreBridge::Serialize(std::vector<uint8_t>& bytes) const {
    if (!IsOpen()) return false;
    const size_t size = library_.api.serialize_size(runtime_);
    if (!size) return false;
    bytes.resize(size);
    return library_.api.serialize_memory(runtime_, bytes.data(), bytes.size());
}

bool BfShellCoreBridge::Reload() {
    // 此实现允许宿主回调会话随热重载继续，DLL 自带套接字和本地对局都不支持迁移，遇到它们时直接返回失败。
    if (!IsOpen() || standalone_udp_ || local_match_) return false;
    const auto started = std::chrono::steady_clock::now();
    std::vector<uint8_t> saved, restored;
    if (!Serialize(saved)) return false;
    const uint8_t slot = library_.api.local_slot(runtime_);
    if (slot >= SIM_MAX_PLAYERS) return false;
    auto next_path = NextShadow(generation_ + 1);
    Library next{};
    if (!Load(source_, next_path, next)) return false;
    // 新旧实例会短暂并存。把旧状态读进候选实例，再序列化一次并逐字节核对；失败只清理候选实例，成功才替换旧实例。
    SimClientRuntime* candidate = Create(next.api, slot);
    // 恢复进度后核心就不允许换装备包了，所以必须先装包，再还原旧实例的模拟进度。
    bool ok = candidate && ApplyCachedWeapons(next.api, candidate) &&
              next.api.deserialize_memory(candidate, saved.data(), saved.size());
    if (ok) {
        const auto size = next.api.serialize_size(candidate);
        restored.resize(size);
        ok = size == saved.size() &&
            next.api.serialize_memory(candidate, restored.data(), size) && restored == saved;
    }
    if (ok && attached_) ok = next.api.attach_network(candidate, &hooks_);
    if (!ok) {
        if (candidate) next.api.destroy(candidate);
        Unload(next, next_path);
        return false; // The previous runtime and its state remain usable.
    }
    // Commit only after the new generation has proven byte-identical. No
    // function pointer or view from the old DLL escapes this owner.
    library_.api.destroy(runtime_);
    Unload(library_, shadow_path_);
    library_ = next;
    runtime_ = candidate;
    shadow_path_ = std::move(next_path);
    local_slot_ = slot;
    ++generation_;
    last_reload_ms_ = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - started).count();
    return true;
}

// Batcher 在这里负责把一帧的数据收齐，整理成 UE 可直接读取的 BfFrame。
// “零堆分配”指这条逐帧路径反复填写已有的定长数组，用计数标出有效部分，不临时申请或扩容容器。
// 打开地图和热重载需要另存字节，它们在帧外执行，和这里的分配统计分开。
bool BfRenderFrameBatcher::Render(BfShellCoreBridge& core, const SimWorldSnapshot* snapshot,
                                  float render_dt, const SimInputCmd* input) noexcept {
    frame_.ffi_calls = 0;
    if (!core.IsOpen()) return false;
    // 快照、输入和时间是三种不同的数据。先交入可能为空的外部快照，再传入从上帧起经过的秒数及当前按键，取得核心拥有的视图。
    core.library_.api.ingest(core.runtime_, snapshot);
    ++frame_.ffi_calls;
    const SimRenderView* view = core.library_.api.tick(core.runtime_, render_dt, input);
    ++frame_.ffi_calls;
    if (!view || !Assemble(*view)) return false;
    // 显示一帧通常包含 ingest 与 tick 两次跨 DLL 调用。已开始对局且提供 HUD 扩展时，再单独读取记分、弹药等字段。
    frame_.has_hud = false;
    if ((core.local_match_ || core.attached_ || core.standalone_udp_) && core.library_.api.get_match_hud) {
        frame_.has_hud = core.library_.api.get_match_hud(core.runtime_, &frame_.hud);
        ++frame_.ffi_calls;
    }
    frame_.rollback_count = view->rollback_count;
    frame_.last_ack_tick = view->last_ack_tick;
    frame_.last_replayed_ticks = view->last_replayed_ticks;
    frame_.rtt_ms = core.local_match_ ? 0.f : -1.f;
    frame_.last_reload_ms = core.last_reload_ms_;
    frame_.has_ui_extras = false;
    SimLocalUiExtras extras{};
    if (core.library_.api.get_ui_extras) {
        frame_.has_ui_extras = core.library_.api.get_ui_extras(core.runtime_, &extras);
        ++frame_.ffi_calls;
    }
    // 有些版本不提供扩展，已提供的函数也可能偶尔失败。这两种情况下都要清掉上帧的提示。
    frame_.ui_extras = frame_.has_ui_extras ? extras : SimLocalUiExtras{};
    if (frame_.has_ui_extras) frame_.rtt_ms = extras.rtt_ms;
    ++frame_.render_sequence;
    return true;
}

bool BfRenderFrameBatcher::Assemble(const SimRenderView& view) noexcept {
    // 跨 DLL 的视图由计数和数组指针组成。计数为零时相应指针可以为空；计数非零时先检查必需的指针和容量，才开始按下标读取。
    if (view.active_player_count > SIM_MAX_PLAYERS ||
        view.active_projectile_count > SIM_MAX_PROJECTILES ||
        view.building_count > SIM_MAX_BUILDINGS ||
        view.destruction_diff_count > SIM_MAX_BUILDINGS ||
        view.fx_event_count > SIM_MAX_FX_EVENTS ||
        (view.active_player_count && (!view.player_slot_ids || !view.player_positions ||
            !view.player_quaternions || !view.player_anim_ids || !view.player_stances ||
            !view.player_health)) ||
        (view.active_projectile_count && (!view.projectile_positions || !view.projectile_prev_pos)) ||
        (view.building_count && !view.building_alive_masks) ||
        (view.destruction_diff_count && !view.destruction_diffs) ||
        (view.fx_event_count && !view.fx_events)) return false;

    // 例如上一帧可见槽位 7、本帧该玩家已退出。每帧先恢复为默认的零缩放，再填本帧活跃项，才能让 7 号的旧模型从画面中消失。
    frame_.soldiers.fill({});
    frame_.stance.fill(0);
    frame_.health.fill(0);
    frame_.anim_id.fill(0);
    frame_.tracers.fill({});
    frame_.player_count = view.active_player_count;
    frame_.projectile_count = view.active_projectile_count;
    frame_.building_count = view.building_count;
    // 核心把活跃玩家紧密排在一起，同一玩家在数组中的序号可能变化。通过 player_slot_ids 还原为稳定的玩家槽，再用位掩码拒绝重复槽号。
    uint64_t seen = 0;
    for (uint32_t i = 0; i < view.active_player_count; ++i) {
        const auto slot = view.player_slot_ids[i];
        if (slot >= SIM_MAX_PLAYERS || (seen & (uint64_t{1} << slot))) return false;
        seen |= uint64_t{1} << slot;
        auto& t = frame_.soldiers[slot];
        // 例如索引 i=1 的槽号是 7，就把位置数组中第 3、4、5 个下标的 XYZ 写入 soldiers[7]。旋转有四个分量，偏移相应为 4*i。
        std::copy_n(view.player_positions + i * 3, 3, t.position.begin());
        std::copy_n(view.player_quaternions + i * 4, 4, t.rotation.begin());
        t.scale = {1, 1, 1};
        frame_.stance[slot] = view.player_stances[i];
        frame_.anim_id[slot] = view.player_anim_ids[i];
        frame_.health[slot] = view.player_health[i];
    }
    for (uint32_t i = 0; i < view.active_projectile_count; ++i) {
        auto& tracer = frame_.tracers[i];
        std::copy_n(view.projectile_positions + i * 3, 3, tracer.head.begin());
        std::copy_n(view.projectile_prev_pos + i * 3, 3, tracer.tail.begin());
        const float dx = tracer.head[0] - tracer.tail[0];
        const float dy = tracer.head[1] - tracer.tail[1];
        const float dz = tracer.head[2] - tracer.tail[2];
        // 把上一位置与当前位置连成一段：中点决定弹迹摆放，方向决定旋转，距离决定长度；两点重合时保持隐藏。
        const float length = std::sqrt(dx * dx + dy * dy + dz * dz);
        auto& t = tracer.transform;
        for (size_t axis = 0; axis < 3; ++axis)
            t.position[axis] = (tracer.head[axis] + tracer.tail[axis]) * 0.5f;
        // A unit-centimeter mesh along +X: rotate its axis to tail->head.
        if (length > 0.00001f && std::isfinite(length)) {
            const float x = dx / length;
            // 模型原先沿 +X 放置。若目标方向几乎沿 -X，专门取绕 Z 轴半圈的旋转；此时下面通用公式的分母接近零。
            if (x < -0.999999f) t.rotation = {0, 0, 1, 0};
            else {
                const float w = std::sqrt((1 + x) * 0.5f);
                t.rotation = {0, -dz / (length * 2 * w), dy / (length * 2 * w), w};
            }
            t.scale = {length, 1, 1};
        }
    }

    frame_.debris_count = 0;
    std::array<uint64_t, SIM_MAX_BUILDINGS> emitted{};
    for (uint32_t i = 0; i < view.destruction_diff_count; ++i) {
        const auto& diff = view.destruction_diffs[i];
        const auto building = diff.building_id;
        if (building >= SIM_MAX_BUILDINGS) return false;
        const uint64_t before = known_buildings_[building]
            ? frame_.alive_masks[building] : diff.prev_alive_mask;
        // 一个比特对应一块墙。对比此前与此刻的存活位，仅为本帧新倒塌且未发过事件的部分创建碎片提示，最后再用核心的存活表校正可见性。
        const uint64_t collapsed = before & diff.prev_alive_mask & ~diff.new_alive_mask &
                                   diff.collapsed_piece_mask & ~emitted[building];
        for (uint8_t piece = 0; piece < 64; ++piece) {
            if (collapsed & (uint64_t{1} << piece))
                frame_.debris[frame_.debris_count++] = {building, piece};
        }
        emitted[building] |= collapsed;
        frame_.alive_masks[building] = diff.new_alive_mask;
        known_buildings_[building] = true;
    }
    // debris 是只播放一次的变化事件，而 wall_visible 描述现在应看到哪些块。即使后续校正让墙重新出现，画面也能依据最终位图恢复它。
    // Final core masks are authoritative, including corrections/resurrections.
    for (uint32_t b = 0; b < SIM_MAX_BUILDINGS; ++b) {
        if (b < view.building_count) {
            frame_.alive_masks[b] = view.building_alive_masks[b];
            known_buildings_[b] = true;
        } else if (!known_buildings_[b]) frame_.alive_masks[b] = 0;
        for (uint32_t p = 0; p < 64; ++p)
            frame_.wall_visible[b * 64 + p] =
                static_cast<uint8_t>((frame_.alive_masks[b] >> p) & 1);
    }
    frame_.fx_count = view.fx_event_count;
    for (uint32_t i = 0; i < view.fx_event_count; ++i) {
        frame_.fx[i] = view.fx_events[i];
        frame_.fx_damage[i] = view.fx_damage ? view.fx_damage[i] : 0;
        frame_.fx_rewind_ticks[i] = view.fx_rewind_ticks ? view.fx_rewind_ticks[i] : 0;
    }
    // tick 是模拟走过的步数。自己的动作可以先在本地预测，其他人的位置则在已有快照间插值。
    // 所以这两个步号可能不同，也不能把任一个当作画面帧数 render_sequence 来用。
    frame_.local_pred_tick = view.local_pred_tick;
    frame_.remote_interp_tick = view.remote_interp_tick;
    frame_.remote_interp_alpha = view.remote_interp_alpha;
    std::copy_n(view.camera_pos, 3, frame_.camera_position.begin());
    return true;
}

} // namespace bf::shell
