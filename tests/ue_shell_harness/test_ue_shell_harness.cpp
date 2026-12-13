#include "BfShellCoreBridge.h"
#include "BfGadgetInput.h"
#include <Windows.h>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <malloc.h>
#include <new>

// 这个程序在 UE 之外单独检查“从核心取数据、整理成画面”的流程。检查失败时打印帧号、源码行号和条件。
// Release 构建里普通 assert 可能被关闭，下面的 CHECK 在这个配置下依然会执行。
static int active_frame = -1;
#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "FAIL frame=%d line=%d: %s\n", active_frame, __LINE__, #expr); \
    std::exit(1); } } while (false)

// Override the executable's ordinary and aligned C++ allocation paths.
// Shadow loading, runtime creation and byte migration are outside the guard.
// 只计当前测试线程经本程序 C++ 分配入口申请的内存。加载动态库、创建实例与迁移数据不在逐帧统计窗口内。
static thread_local bool count_allocations = false;
static thread_local size_t allocations = 0;
// 供测试的普通和对齐 new 共用。只有测量标志开启时增加计数，零字节请求也会分配至少一字节以得到有效指针。
static void* Allocate(size_t size, size_t alignment = 0) {
    if (count_allocations) ++allocations;
    void* p = alignment ? _aligned_malloc(size ? size : 1, alignment) : std::malloc(size ? size : 1);
    if (!p) std::abort();
    return p;
}
// 把测试程序的普通对象申请导向 Allocate，由测量开关决定是否增加本线程计数。
void* operator new(size_t n) { return Allocate(n); }
// 数组也通过 Allocate，才能发现桥接器在渲染循环中新建数组导致的堆分配。
void* operator new[](size_t n) { return Allocate(n); }
// 转交对齐要求给 Allocate，后者在 Windows 用 _aligned_malloc 分配该对象的内存。
void* operator new(size_t n, std::align_val_t a) { return Allocate(n, static_cast<size_t>(a)); }
// 将数组的总字节数和对齐边界一同交给测试分配器，数组形式也进入计数。
void* operator new[](size_t n, std::align_val_t a) { return Allocate(n, static_cast<size_t>(a)); }
// 普通对象的原始块由 malloc 取得，释放时交给 std::free。
void operator delete(void* p) noexcept { std::free(p); }
// 普通数组共享 malloc 存储方案，完成元素析构后在此归还整块内存。
void operator delete[](void* p) noexcept { std::free(p); }
// 接受编译器提供的对象大小；std::free 仅需地址，所以无需保存或核算大小。
void operator delete(void* p, size_t) noexcept { std::free(p); }
// 接受带大小的普通数组释放请求，与不传大小的版本使用相同的释放方式。
void operator delete[](void* p, size_t) noexcept { std::free(p); }
// 过度对齐的对象由 _aligned_malloc 申请，要配对 _aligned_free。
void operator delete(void* p, std::align_val_t) noexcept { _aligned_free(p); }
// 即使是数组，只要采用对齐分配，也要选择对齐版本的释放函数。
void operator delete[](void* p, std::align_val_t) noexcept { _aligned_free(p); }
// 调用者同时传入大小与对齐值时仍需按对齐块处理，两个额外参数不参与释放。
void operator delete(void* p, size_t, std::align_val_t) noexcept { _aligned_free(p); }
// 提供带大小的对齐数组释放入口，避免过度对齐数组落到错误的内存释放路径。
void operator delete[](void* p, size_t, std::align_val_t) noexcept { _aligned_free(p); }

extern "C" int bf_abi_c99_check(void);
using namespace bf::shell;

// 144 Hz 画面之间可能没有新的 60 Hz 模拟步。测试轻按、长按、切人和暂停，不修改真实对局。
static void CheckGadgetInput() {
    FBfGadgetInput input;
    allocations = 0;
    count_allocations = true;
    const auto tap = input.Sample(10, 0, 2, true, false, true);
    CHECK(tap.bSend && tap.bPlay);
    const auto repeat = input.Sample(10, 0, 2, true, false, false);
    CHECK(repeat.bSend && !repeat.bPlay);
    CHECK(!input.Sample(11, 0, 2, true, false, false).bSend);
    CHECK(input.RemainingTicks(11, 0) == 719 && input.RemainingTicks(11, 1) == 0);
    CHECK(!input.Sample(729, 0, 2, true, true, true).bPlay);
    CHECK(!input.Sample(730, 0, 2, true, true, false).bPlay);
    CHECK(!input.Sample(731, 0, 2, true, false, false).bSend);
    CHECK(input.Sample(732, 0, 2, true, true, true).bPlay);
    CHECK(!input.Sample(732, 0, 2, false, false, false).bSend);
    for (int id : {0, 1, 3}) {
        const int slot = id + 1;
        CHECK(input.Sample(UINT32_MAX, slot, id, true, false, true).bPlay);
        CHECK(input.RemainingTicks(0, slot) == 899 && input.RemainingTicks(899, slot) == 0);
    }
    count_allocations = false;
    CHECK(allocations == 0);
}

template <typename T>
static T TestSymbol(HMODULE module, const char* name) {
    // 按导出名从当前 DLL 中找到入口，并转为与 C 签名一致的函数指针。于是测试可在运行时选择替身或真实核心。
    T fn{};
    auto address = GetProcAddress(module, name);
    CHECK(address && sizeof(fn) == sizeof(address));
    std::memcpy(&fn, &address, sizeof(fn));
    return fn;
}

// 两数都必须有限且绝对误差严格小于容差才算相近，用于检查坐标和变换的浮点结果。
static bool Near(float a, float b, float epsilon = 0.01f) {
    return std::isfinite(a) && std::isfinite(b) && std::abs(a - b) < epsilon;
}

// 文件只在测试准备时读一次，避免把读盘用的临时内存算进桥接层。
static std::vector<char> ReadCookedFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    CHECK(file);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// 用一个有 64 人和 256 条投射物轨迹的已知场景压满显示数据；故意倒排角色列表，以检查桥接器是否按槽号找到正确角色。
static SimWorldSnapshot MakeSnapshot() {
    SimWorldSnapshot snapshot{};
    snapshot.server_tick = 1;
    snapshot.player_count = SIM_MAX_PLAYERS;
    // Reverse the compact input order to exercise stable slot addressing.
    for (uint32_t i = 0; i < SIM_MAX_PLAYERS; ++i) {
        auto& p = snapshot.players[i];
        const auto slot = SIM_MAX_PLAYERS - 1 - i;
        p.slot_id = static_cast<uint8_t>(slot);
        p.active = 1; p.health = 100; p.ground_status = 1;
        p.pos[0] = 2.0f + static_cast<float>(slot) * 0.125f;
        p.pos[1] = 1.0f;
        p.pos[2] = 3.0f + static_cast<float>(slot) * 0.25f;
        p.yaw_q16 = static_cast<uint16_t>(slot * 1024);
        p.anim_id = static_cast<uint8_t>(slot % 3);
        p.stance = static_cast<uint8_t>(slot % 2);
    }
    snapshot.building_count = SIM_MAX_BUILDINGS;
    snapshot.building_alive_masks[0] = 0xfff;
    for (uint32_t b = 1; b < SIM_MAX_BUILDINGS; ++b)
        snapshot.building_alive_masks[b] = UINT64_MAX;
    snapshot.projectile_count = SIM_MAX_PROJECTILES;
    for (uint32_t i = 0; i < SIM_MAX_PROJECTILES; ++i) {
        auto& p = snapshot.projectiles[i];
        p.pos[0] = p.prev_pos[0] = 2.0f;
        p.pos[1] = p.prev_pos[1] = 1.0f;
        p.pos[2] = 3.0f + static_cast<float>(i) * 0.125f;
        p.prev_pos[2] = p.pos[2] - 0.5f;
    }
    return snapshot;
}

int wmain(int argc, wchar_t* argv[]) {
    CHECK(bf_abi_c99_check());
    const auto exe_directory = std::filesystem::absolute(argv[0]).parent_path();
    auto dll = exe_directory / L"bf_core_test.dll";
    bool mock = argc == 1;
    bool expect_mock_extras = false;
    for (int i = 1; i < argc; ++i) {
        if (std::wcscmp(argv[i], L"--dll-path") == 0 && i + 1 < argc) dll = argv[++i];
        else if (std::wcscmp(argv[i], L"--mock") == 0) mock = true;
        else if (std::wcscmp(argv[i], L"--ui-extras") == 0) expect_mock_extras = true;
        else { std::fprintf(stderr, "usage: test_ue_shell_harness [--dll-path PATH] [--mock] [--ui-extras]\n"); return 2; }
    }
#ifdef BF_TEST_DEPENDENCY_DIR
    // Only the host harness supplies a detected toolchain directory. The
    // production bridge accepts an explicit configured directory instead.
    if (!mock && !GetEnvironmentVariableW(L"BF_CORE_DEPENDENCY_DIR", nullptr, 0))
        CHECK(SetEnvironmentVariableW(L"BF_CORE_DEPENDENCY_DIR", BF_TEST_DEPENDENCY_DIR));
#endif
    const auto input = BfInputQuantizer::Quantize(90, -90, 1.25f, -0.5f, SIM_BTN_JUMP | SIM_BTN_CROUCH);
    CHECK(input.yaw_q16 == 16384 && input.pitch_q16 == 49152);
    CHECK(input.move_forward_q7 == 127 && input.move_right_q7 == -63);
    CHECK(input.button_mask == (SIM_BTN_JUMP | SIM_BTN_CROUCH));
    // 部署指令会用到最高位。逐一试遍地点和装备，确保过桥时没有截掉高位，也没有把两种编号混在一起。
    for (uint16_t point = 0; point <= 7; ++point) {
        for (uint16_t weapon = 0; weapon <= 3; ++weapon) {
            constexpr uint16_t flags = SIM_BTN_MANUAL_DEPLOY | SIM_BTN_DEPLOY_CONFIRM | SIM_BTN_SELECT_WEAPON;
            const auto buttons = uint16_t(flags | (point << SIM_BTN_SPAWN_POINT_SHIFT) | (weapon << 9));
            const auto cmd = BfInputQuantizer::Quantize(0, 0, 0, 0, buttons);
            CHECK((cmd.button_mask & flags) == flags);
            CHECK(((cmd.button_mask & SIM_BTN_SPAWN_POINT_MASK) >> SIM_BTN_SPAWN_POINT_SHIFT) == point);
            CHECK(((cmd.button_mask & SIM_BTN_WEAPON_MASK) >> 9) == weapon);
        }
    }
    // 单独切换装备时，出生点的三位改存装备高位。滚轮跨过第四项时必须保留这些位。
    for (uint16_t id = 0; id < 32; ++id) {
        const auto buttons = uint16_t(SIM_BTN_SELECT_WEAPON | ((id & 3) << 9) |
                                      ((id >> 2) << SIM_BTN_WEAPON_HIGH_SHIFT));
        const auto mask = BfInputQuantizer::Quantize(0, 0, 0, 0, buttons).button_mask;
        CHECK((mask & SIM_BTN_SELECT_WEAPON) && !(mask & SIM_BTN_DEPLOY_CONFIRM));
        CHECK((((mask & SIM_BTN_WEAPON_MASK) >> 9) |
               (((mask & SIM_BTN_WEAPON_HIGH_MASK) >> SIM_BTN_WEAPON_HIGH_SHIFT) << 2)) == id);
    }
    CHECK(BfInputQuantizer::Quantize(360, -360, -2, 0, 0).move_forward_q7 == -127);
    CHECK(BfInputQuantizer::Quantize(360, -360, 0, 0, 0).yaw_q16 == 0);
    CHECK(BfInputQuantizer::Quantize(std::numeric_limits<float>::infinity(), 0,
        std::numeric_limits<float>::quiet_NaN(), 0, 0).move_forward_q7 == 0);

    BfShellCoreBridge bridge;
    const auto shadow_directory = exe_directory / L"m4_shadows" / dll.stem();
    CHECK(bridge.Open(dll, shadow_directory));
    CHECK(bridge.Generation() == 1 && std::filesystem::exists(bridge.ShadowPath()));
    const auto first_shadow = bridge.ShadowPath();
    BfRenderFrameBatcher batcher;
    auto snapshot = MakeSnapshot();
    snapshot.map_crc64 = bridge.MapCrc64();
    const auto cooked = std::filesystem::absolute(dll).parent_path().parent_path() / "cooked_sim_data";
    SimWeaponInfo weapon_info{};
    SimMapInfo map_info{};
    uint64_t weapons_crc = 0;
    uint32_t weapon_count = 0;
    if (mock) {
        // 两个旧版替身都不导出新函数。每个入口都应安全返回，不能解引用空指针。
        CHECK(!bridge.LoadWeapons(&snapshot, 1));
        CHECK(bridge.WeaponCount() == 0 && bridge.WeaponsCrc64() == 0);
        CHECK(!bridge.GetWeaponInfo(0, weapon_info) && !bridge.GetMapInfo(map_info));
    }
    if (!mock) {
        const auto pack = ReadCookedFile(cooked / "weapons.simwep");
        // 在第一步模拟前加载并查询。单独计数，不增加下面 144 Hz 渲染循环里的跨库调用。
        allocations = 0;
        count_allocations = true;
        CHECK(bridge.LoadWeapons(pack.data(), pack.size()));
        weapon_count = bridge.WeaponCount();
        weapons_crc = bridge.WeaponsCrc64();
        CHECK(weapon_count >= 4 && weapons_crc != 0);
        CHECK(bridge.GetWeaponInfo(0, weapon_info) && weapon_info.ammo == 30);
        CHECK(!bridge.GetWeaponInfo(static_cast<uint8_t>(weapon_count), weapon_info));
        CHECK(bridge.GetMapInfo(map_info) && map_info.crc64 == snapshot.map_crc64);
        count_allocations = false;
        CHECK(allocations == 0);
        // 故意少传一个字节，确认坏包不会顶替稍后热重载要用的缓存。
        CHECK(!bridge.LoadWeapons(pack.data(), pack.size() - 1));
        CHECK(bridge.WeaponsCrc64() == weapons_crc);
        CHECK(batcher.Render(bridge, nullptr, 0, nullptr));
        std::printf("Real map building count=%u\n", batcher.Frame().building_count);
        snapshot.building_count = batcher.Frame().building_count;
        // Real snapshots emitted by the server use ascending slot order.
        for (uint32_t i = 0; i < SIM_MAX_PLAYERS/2; ++i)
            std::swap(snapshot.players[i], snapshot.players[SIM_MAX_PLAYERS - 1 - i]);
    }
    std::printf("Core map CRC64: %016llx\n", static_cast<unsigned long long>(snapshot.map_crc64));
    constexpr float dt = 1.0f / 144.0f;
    uint32_t total_debris = 0, total_calls = 0, fx_types_seen = 0;
    bool fx_injected = false;
    std::array<float, 3> before_reload{};
    const auto neutral = BfInputQuantizer::Quantize(0, 0, 0, 0, 0);
    uint32_t last_server_tick = 0;
    // A separate RH/meters reference is used only during setup, not in the
    // measured render loop. This verifies the local predicted slot as well as
    // the 63 remote slots without making assumptions about core physics.
    HMODULE loaded = GetModuleHandleW(bridge.ShadowPath().c_str());
    CHECK(loaded);
    const bool exports_extras = GetProcAddress(loaded, "sim_client_get_ui_extras") != nullptr;
    if (mock) CHECK(exports_extras == expect_mock_extras);
    // FFI 指程序跨接口调用核心。每帧送入快照、取回视图各一次，有可选的 UI 扩展时再多查询一次。
    const uint32_t expected_calls = exports_extras ? 3u : 2u;
    auto create_reference = TestSymbol<decltype(&sim_client_create)>(loaded, "sim_client_create");
    auto destroy_reference = TestSymbol<decltype(&sim_client_destroy)>(loaded, "sim_client_destroy");
    auto ingest_reference = TestSymbol<decltype(&sim_client_ingest_snapshot)>(loaded, "sim_client_ingest_snapshot");
    auto tick_reference = TestSymbol<decltype(&sim_client_tick_and_interpolate)>(loaded, "sim_client_tick_and_interpolate");
    // 用第二个实例接收同样的输入，要求它输出以米为单位的原始坐标。
    // 下面逐项与桥接器的厘米坐标比较，这样无需在测试里再写一遍角色运动算法。
    SimClientRuntime* reference = create_reference(0, SIM_COORD_RH_YUP_METERS);
    CHECK(reference);
    if (!mock) {
        ingest_reference(reference, nullptr);
        CHECK(tick_reference(reference, 0, nullptr));
    }
    const SimRenderView* reference_view = nullptr;
    // Fill the real core's remote interpolation history before measuring the
    // 1000-frame steady-state interval (the first network snapshot is delayed).
    // 每次给渲染端 1/144 秒，快照按 60 Hz 更新时间。先把插值所需的历史补齐，再用稳定阶段检查坐标转换、事件与分配次数。
    constexpr int warmup_frames = 48;
    for (int i = 0; i < warmup_frames; ++i) {
        snapshot.server_tick = 1 + static_cast<uint32_t>(i * 60 / 144);
        const bool fresh = snapshot.server_tick != last_server_tick;
        if (fresh) last_server_tick = snapshot.server_tick;
        CHECK(batcher.Render(bridge, fresh ? &snapshot : nullptr, dt, &neutral));
        ingest_reference(reference, fresh ? &snapshot : nullptr);
        reference_view = tick_reference(reference, dt, &neutral);
        CHECK(reference_view);
    }
    CHECK(reference_view && reference_view->active_player_count == SIM_MAX_PLAYERS);
    for (uint32_t j = 0; j < SIM_MAX_PLAYERS; ++j) {
        const uint8_t slot = reference_view->player_slot_ids[j];
        CHECK(slot < SIM_MAX_PLAYERS);
        const float* p = reference_view->player_positions + j * 3;
        const auto& t = batcher.Frame().soldiers[slot];
        CHECK(Near(t.position[0], p[2] * 100));
        CHECK(Near(t.position[1], p[0] * 100));
        CHECK(Near(t.position[2], p[1] * 100));
    }
    destroy_reference(reference);
    std::printf("Warmed view: players=%u projectiles=%u mask0=%llx\n",
        batcher.Frame().player_count, batcher.Frame().projectile_count,
        static_cast<unsigned long long>(batcher.Frame().alive_masks[0]));
    uint64_t previous_mask = batcher.Frame().alive_masks[0];
    uint64_t previous_sequence = batcher.Frame().render_sequence;
    // 循环计数是 144 Hz 的画面帧。折算的 60 Hz 服务端步号变化时才提交新快照，其余帧也要能继续显示。
    for (int i = 1; i <= 1000; ++i) {
        active_frame = i;
        const uint32_t server_tick = 1 + static_cast<uint32_t>((warmup_frames + i - 1) * 60 / 144);
        snapshot.server_tick = server_tick;
        if (i >= 240) snapshot.building_alive_masks[0] = 0;
        const bool fresh = server_tick != last_server_tick;
        if (fresh) last_server_tick = server_tick;
        snapshot.fx_event_count = 0;
        if (i >= 100 && fresh && !fx_injected) {
            fx_injected = true;
            // 命中和击杀可以在同一帧出现。两条事件都要带着正确的目标和命中部位到达画面层。
            constexpr uint8_t types[] = {SIM_FX_MUZZLE_FLASH, SIM_FX_IMPACT_PLAYER,
                                          SIM_FX_BUILDING_BREAK, SIM_FX_PLAYER_KILL};
            snapshot.fx_event_count = static_cast<uint32_t>(std::size(types));
            for (uint32_t j = 0; j < snapshot.fx_event_count; ++j) {
                auto& event = snapshot.fx_events[j].event;
                event.fx_type = types[j];
                const bool player = types[j] == SIM_FX_IMPACT_PLAYER || types[j] == SIM_FX_PLAYER_KILL;
                event.hit_zone = player ? 1 : 0;
                event.shooter_slot = 2;
                event.target_slot = player ? 3 : UINT8_MAX;
                snapshot.fx_events[j].damage = j == 1 ? 68 : 0;
                snapshot.fx_events[j].rewind_ticks = j == 1 ? 6 : 0;
                event.pos[0] = 2; event.pos[1] = 1; event.pos[2] = 3;
            }
        }
        allocations = 0;
        // 只圈住本次桥接和帧整理，避免把构造测试数据与后续断言的分配误算为渲染开销。
        count_allocations = true;
        const bool rendered = batcher.Render(bridge, fresh ? &snapshot : nullptr, dt, &neutral);
        count_allocations = false;
        CHECK(rendered);
        // “零堆分配”要求每一帧都为零。哪怕 1,000 帧里只触发了一次数组扩容，也会在当帧报错。
        CHECK(allocations == 0);
        const auto& frame = batcher.Frame();
        CHECK(frame.render_sequence == ++previous_sequence);
        CHECK(frame.ffi_calls == expected_calls);
        if (mock) CHECK(frame.has_ui_extras == (expect_mock_extras && frame.local_pred_tick % 17 != 0));
        // 即使上帧有数据，本帧查询失败也应清空提示。-1 表示延迟未知，不能把它当成 0 毫秒。
        if (frame.has_ui_extras) {
            CHECK(exports_extras && frame.rtt_ms == frame.ui_extras.rtt_ms);
            if (mock) {
                const auto& ui = frame.ui_extras;
                CHECK(ui.respawn_ticks == 120 && ui.slide_ticks == 3 && ui.slide_cooldown == 48);
                CHECK(ui.vault_ticks == 5 && ui.fire_cooldown == 7 && ui.can_vault_hint == 1);
                CHECK(ui.squad_next_slot == 4 && ui.rtt_ms == 107.5f && ui.rx_kbps == 16.f);
                CHECK(ui.tx_kbps == 8.f && ui.dropped_packets == 2);
            }
        } else {
            CHECK(frame.rtt_ms == -1.f && frame.ui_extras.respawn_ticks == 0);
            CHECK(frame.ui_extras.rtt_ms == 0.f && frame.ui_extras.dropped_packets == 0);
        }
        total_calls += frame.ffi_calls;
        if (i == 1) std::printf("Initial view: players=%u projectiles=%u mask0=%llx\n",
            frame.player_count, frame.projectile_count,
            static_cast<unsigned long long>(frame.alive_masks[0]));
        CHECK(frame.player_count == SIM_MAX_PLAYERS);
        for (uint32_t slot = 0; slot < SIM_MAX_PLAYERS; ++slot) {
            const auto& soldier = frame.soldiers[slot];
            CHECK(soldier.scale[0] == 1);
            float norm = 0;
            for (float q : soldier.rotation) norm += q * q;
            CHECK(std::abs(std::sqrt(norm) - 1) < 1e-5f);
            // The real core owns the locally predicted position. Remote slots
            // must map the stationary fixture exactly once interpolation settles.
            if (slot != 0 || mock) {
                CHECK(Near(soldier.position[0], 300 + slot * 25.0f));
                CHECK(Near(soldier.position[1], 200 + slot * 12.5f));
                CHECK(Near(soldier.position[2], 100));
            }
            for (float value : soldier.position) CHECK(std::isfinite(value));
        }
        CHECK(frame.projectile_count == SIM_MAX_PROJECTILES);
        for (const auto& tracer : frame.tracers) {
            CHECK(Near(tracer.head[0] - tracer.tail[0], 50));
            CHECK(Near(tracer.transform.scale[0], 50));
            CHECK(Near(tracer.transform.position[0], (tracer.head[0] + tracer.tail[0]) * 0.5f));
        }
        if (i < 240) CHECK(frame.alive_masks[0] == 0xfff);
        if (i > 260) CHECK(frame.alive_masks[0] == 0);
        for (uint32_t b = 0; b < SIM_MAX_BUILDINGS; ++b)
            for (uint32_t p = 0; p < 64; ++p)
                CHECK(frame.wall_visible[b * 64 + p] == ((frame.alive_masks[b] >> p) & 1));
        if (mock) for (uint32_t b = 1; b < SIM_MAX_BUILDINGS; ++b)
            CHECK(frame.alive_masks[b] == UINT64_MAX);
        // 用“上次还存在、这次已消失”的位数核对碎片数。快照重复到达时，相同的墙不应再次触发破坏事件。
        CHECK(frame.debris_count == static_cast<uint32_t>(std::popcount(previous_mask & ~frame.alive_masks[0])));
        previous_mask = frame.alive_masks[0];
        for (uint32_t fx = 0; fx < frame.fx_count; ++fx) {
            const auto& event = frame.fx[fx];
            if (event.fx_type == SIM_FX_MUZZLE_FLASH || event.fx_type == SIM_FX_IMPACT_PLAYER ||
                event.fx_type == SIM_FX_BUILDING_BREAK || event.fx_type == SIM_FX_PLAYER_KILL) {
                CHECK(Near(event.pos[0], 300) && Near(event.pos[1], 200) && Near(event.pos[2], 100));
                const bool impact = event.fx_type == SIM_FX_IMPACT_PLAYER;
                if (impact || event.fx_type == SIM_FX_PLAYER_KILL)
                    CHECK(event.hit_zone == 1 && event.shooter_slot == 2 && event.target_slot == 3);
                const bool has_damage = impact && (!mock || expect_mock_extras);
                CHECK(frame.fx_damage[fx] == (has_damage ? 68 : 0));
                CHECK(frame.fx_rewind_ticks[fx] == (has_damage ? 6 : 0));
                fx_types_seen |= 1u << event.fx_type;
            }
        }
        if (frame.debris_count) {
            CHECK(frame.debris_count == 12);
            for (uint32_t p = 0; p < 12; ++p) {
                CHECK(frame.debris[p].building_id == 0);
                CHECK(frame.debris[p].piece_id == p);
            }
        }
        total_debris += frame.debris_count;
        // 中途重载一次，要求迁移前后的状态字节一致，旧的 DLL 影子副本已清理，并在下一帧检查角色位置连续。
        if (i == 500) {
            CHECK(total_debris == 12);
            before_reload = frame.soldiers[0].position;
            std::vector<uint8_t> before, after;
            CHECK(bridge.Serialize(before));
            CHECK(bridge.Reload());
            CHECK(bridge.Generation() == 2 && bridge.ShadowPath() != first_shadow);
            CHECK(!std::filesystem::exists(first_shadow));
            CHECK(bridge.Serialize(after) && before == after);
            // 状态字节本身不包含装备包，要单独确认换代后两项内容仍与开局一致。
            CHECK(bridge.WeaponCount() == weapon_count && bridge.WeaponsCrc64() == weapons_crc);
            if (!mock) CHECK(bridge.GetMapInfo(map_info) && map_info.crc64 == snapshot.map_crc64);
            std::printf("Frame 500: hot reload migrated %zu identical state bytes\n", before.size());
        }
        if (i == 501) {
            CHECK(std::isfinite(frame.last_reload_ms) && frame.last_reload_ms > 0.f);
            for (uint32_t a = 0; a < 3; ++a)
                CHECK(Near(frame.soldiers[0].position[a], before_reload[a], 0.1f));
        }
    }
    CHECK(total_calls == 1000 * expected_calls && total_debris == 12);
    CheckGadgetInput();
    CHECK(fx_types_seen == ((1u << SIM_FX_MUZZLE_FLASH) | (1u << SIM_FX_IMPACT_PLAYER) |
                            (1u << SIM_FX_BUILDING_BREAK) | (1u << SIM_FX_PLAYER_KILL)));
    const auto final_shadow = bridge.ShadowPath();
    if (mock) {
        CHECK(bridge.ResetLocalMatch() == expect_mock_extras);
        if (expect_mock_extras) {
            CHECK(batcher.Render(bridge, nullptr, 0, nullptr));
            CHECK(batcher.Frame().local_pred_tick == 0 && batcher.Frame().player_count == 0);
        }
    }
    bridge.Close();
    CHECK(!bridge.ResetLocalMatch());
    CHECK(!std::filesystem::exists(final_shadow));
    if (!mock) {
        // 复用已经关闭的桥接器，这次只交地图。动作包和装备包都应从 maps 的上一级找到。
        const auto path = cooked / "maps" / "proving_ground.simmap";
        const auto map = ReadCookedFile(path);
        CHECK(bridge.Open(dll, shadow_directory, 0, map.data(), map.size(), path));
        CHECK(bridge.StartLocalMatch());
        CHECK(bridge.WeaponCount() == weapon_count && bridge.WeaponsCrc64() == weapons_crc);
        CHECK(bridge.GetWeaponInfo(4, weapon_info) && weapon_info.id == 4 && weapon_info.ammo == 60);
        CHECK(bridge.GetMapInfo(map_info) && map_info.format_version == 2);
        CHECK(map_info.crc64 == bridge.MapCrc64() && map_info.flag_count == 3 && map_info.building_count == 2);
        // 占点横幅按地图给出的半径触发，每个实际存在的旗点都要有可用的半径。
        CHECK(map_info.flag_count <= SIM_MAX_FLAGS);
        for (uint32_t index = 0; index < map_info.flag_count; ++index)
            CHECK(std::isfinite(map_info.flag_radii[index]) && map_info.flag_radii[index] > 0.f);
        CHECK(bridge.ResetLocalMatch() && bridge.WeaponsCrc64() == weapons_crc);
        bridge.Close();
    }
    std::printf("PASS: 1000 frames @ 144 Hz, %u FFI calls, zero bridge heap allocations, "
                "%u debris events, 64 soldiers, 256 tracers, 1024 wall bits\n", total_calls, total_debris);
    return 0;
}
