#include "core_dll_hot_reloader.hpp"
#include "dedi_tick_scheduler.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <malloc.h>
#else
#include <dlfcn.h>
#include <time.h>
#endif

namespace {

thread_local bool count_allocations = false;
thread_local std::size_t allocations = 0;

// 测试可只在被测区间打开分配计数。下面替换普通和对齐版本的 new/delete，避免只统计其中一种而漏报临时堆分配。
void TrackAllocation() noexcept {
    if (count_allocations) {
        ++allocations;
    }
}

// 测试程序替换了对齐版 new，因此也要提供配套释放逻辑；Windows 与 POSIX 获取对齐内存所用的释放函数不同。
void FreeAligned(void* pointer) noexcept {
#ifdef _WIN32
    _aligned_free(pointer);
#else
    std::free(pointer);
#endif
}

} // namespace

// 计数完成后用 malloc 实际提供存储，失败仍按 C++ new 的约定抛出异常。数组版本复用此入口，避免双重计数。
void* operator new(std::size_t size) {
    TrackAllocation();
    if (void* pointer = std::malloc(std::max(size, std::size_t{1}))) {
        return pointer;
    }
    throw std::bad_alloc{};
}

// 数组申请按整块内存计数，以便测出每帧新建缓冲区，而不会按数组元素个数重复计数。
void* operator new[](std::size_t size) { return ::operator new(size); }

// 对齐版 new 同样先记分配次数，再用符合目标平台要求的对齐分配接口。测调度循环时，普通与特殊对齐的临时分配都能被发现。
void* operator new(std::size_t size, std::align_val_t alignment) {
    TrackAllocation();
    const auto align = static_cast<std::size_t>(alignment);
    size = std::max(size, std::size_t{1});
#ifdef _WIN32
    if (void* pointer = _aligned_malloc(size, align)) {
        return pointer;
    }
#else
    void* pointer = nullptr;
    if (posix_memalign(&pointer, align, size) == 0) {
        return pointer;
    }
#endif
    throw std::bad_alloc{};
}

// 整个数组的起始地址须满足传入的对齐要求，这条路径也纳入测试的分配计数。
void* operator new[](std::size_t size, std::align_val_t alignment) {
    return ::operator new(size, alignment);
}

// 普通对象来自 malloc 路径，析构完成后由这个入口释放其底层存储。
void operator delete(void* pointer) noexcept { std::free(pointer); }
// 普通数组在元素析构后整块交给 free，与本测试的数组分配方式配对。
void operator delete[](void* pointer) noexcept { std::free(pointer); }
// 编译器有时把对象大小一并传给 delete；malloc 记录了块大小，这里无需再次使用参数。
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
// 兼容编译器提供数组大小的释放形式，底层仍一次归还整块内存。
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }
// 释放特殊对齐对象时调用与其分配方式匹配的回收函数。
void operator delete(void* pointer, std::align_val_t) noexcept { FreeAligned(pointer); }
// 处理有额外对齐要求的数组释放，把整块存储交还给配套的对齐分配器。
void operator delete[](void* pointer, std::align_val_t) noexcept { FreeAligned(pointer); }
// 兼容同时传入对象大小与对齐值的 delete，仍通过对齐释放入口找回原分配块。
void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept { FreeAligned(pointer); }
// 编译器若在释放对齐数组时传来大小，也走与其申请路径配对的释放函数。
void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept { FreeAligned(pointer); }

namespace {

using namespace bf::net;
using namespace std::chrono_literals;
using Clock = DediTickScheduler::Clock;
using Milliseconds = std::chrono::duration<double, std::milli>;
namespace fs = std::filesystem;

// 断言失败时以给定消息抛出异常，测试入口据此报告具体失败项，后续依赖该条件的步骤不会继续。
void Check(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

// 查询当前线程实际占用处理器的时间。与一批帧从开始到结束的墙钟耗时分开测，才知道等待节拍是否真的让出了处理器。
Milliseconds ThreadCpuTime() {
#ifdef _WIN32
    FILETIME created{}, exited{}, kernel{}, user{};
    Check(GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user) != 0,
          "cannot read Windows thread CPU time");
    const auto ticks = [](FILETIME time) {
        return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    return Milliseconds((ticks(kernel) + ticks(user)) / 10000.0);
#else
    timespec cpu{};
    Check(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu) == 0, "cannot read thread CPU time");
    return Milliseconds(cpu.tv_sec * 1000.0 + cpu.tv_nsec / 1000000.0);
#endif
}

// 用实际经过的时间检查调度节奏，并测量等待时线程使用的 CPU 时间。两种指标分开看才能知道是否一直在忙等。
void TestScheduler() {
    std::array<Clock::time_point, 180> frames{};
    std::size_t frame_count = 0;
    DediTickScheduler scheduler;
    const auto start = Clock::now();
    const auto cpu_start = ThreadCpuTime();
    allocations = 0;
    count_allocations = true;
    // 回调把每次实际运行的时刻写进预分配数组；在这一段开启分配计数，可以检测等待、执行回调和生成报告期间有没有临时申请堆内存。
    while (frame_count < frames.size()) {
        scheduler.RunNextBatch([&] {
            if (frame_count < frames.size()) {
                frames[frame_count] = Clock::now();
            }
            ++frame_count;
        });
    }
    const auto budget = scheduler.GetBudgetReport();
    count_allocations = false;
    const auto cpu = ThreadCpuTime() - cpu_start;

    const double duration = Milliseconds(frames.back() - start).count();
    const double interval = Milliseconds(frames.back() - frames.front()).count() / (frames.size() - 1);
    const double target = Milliseconds(DediTickScheduler::kPeriod).count();
    double mean_abs_error = 0;
    double worst_error = 0;
    // 逐对比较相邻回调与理想周期，取绝对值后再做平均。如果只比较总时长，一个过早的回调可能掩盖下一个过晚的回调。
    for (std::size_t i = 1; i < frames.size(); ++i) {
        const double error = std::abs(Milliseconds(frames[i] - frames[i - 1]).count() - target);
        mean_abs_error += error;
        worst_error = std::max(worst_error, error);
    }
    mean_abs_error /= frames.size() - 1;
    std::printf("scheduler: %zu frames in %.3f ms; mean %.6f ms; mean absolute error %.6f ms;"
                " worst %.6f ms; C++ allocations %zu; thread CPU %.1f%%; overruns %llu\n",
                frame_count, duration, interval, mean_abs_error, worst_error, allocations,
                100.0 * cpu.count() / duration, static_cast<unsigned long long>(scheduler.OverrunCount()));
    std::printf("audit callback: avg %.3f us; p99 %.3f us; max %.3f us\n",
                budget.avg_us, budget.p99_us, budget.max_us);
    Check(frame_count == frames.size() && budget.sample_count == frames.size(), "expected 180 samples");
    Check(mean_abs_error < 0.3, "mean absolute 60 Hz interval error must be below 0.3 ms");
    Check(allocations == 0, "scheduler loop or audit allocated on the C++ heap");

    // 人为停顿 150 毫秒制造积压。断言先检查本批最多补四步，再检查下一批恢复一步，验证积压不会持续拖慢后续循环。
    std::this_thread::sleep_for(150ms);
    Check(scheduler.RunNextBatch([] {}) == 4, "clamp must return at most four due ticks");
    Check(scheduler.OverrunCount() == 1, "clamp must record one overrun");
    Check(scheduler.WaitForNextBatch() == 1, "scheduler must resume on the new phase");
}

// 用预先给定的耗时样本验算平均数、P99 和最大值，再验证输入参数的各种失败不会留下只更新一半的配置。
void TestBudgetAndOptions() {
    DediTickScheduler scheduler;
    Check(scheduler.GetBudgetReport().health == TickBudgetHealth::NoSamples, "empty budget classification");
    scheduler.RecordWork(8000us);
    Check(scheduler.GetBudgetReport().health == TickBudgetHealth::OverBudget, "over-budget classification");
    for (std::size_t i = 0; i < DediTickScheduler::kBudgetWindow - 1; ++i) {
        scheduler.RecordWork(3500us);
    }
    const auto budget = scheduler.GetBudgetReport();
    Check(budget.sample_count == DediTickScheduler::kBudgetWindow &&
          budget.avg_us > 3500 && budget.avg_us < 3505 &&
          budget.p99_us == 3500 && budget.max_us == 8000 &&
          budget.health == TickBudgetHealth::NearLimit, "rolling average, p99, peak and health");
    scheduler.RecordWork(3000us);
    Check(scheduler.GetBudgetReport().max_us == 3500, "ring must evict its oldest value");
    for (std::size_t i = 0; i < DediTickScheduler::kBudgetWindow; ++i) {
        scheduler.RecordWork(3000us);
    }
    Check(scheduler.GetBudgetReport().health == TickBudgetHealth::Healthy, "healthy classification");

    DediServerOptions options;
    const char* good[] = {"dedi", "--port", "32000", "--bots=64", "--max-ticks", "180",
                          "--fake-rtt", "22.5", "--fake-loss=3.25"};
    Check(ParseDediServerOptions(static_cast<int>(std::size(good)), good, options).error == DediOptionError::None,
          "valid server arguments");
    Check(options.port == 32000 && options.bots == 64 && options.max_ticks == 180 &&
          options.fake_rtt_ms == 22.5f && options.fake_loss_percent == 3.25f, "server option values");
    const char* invalid[] = {"dedi", "--port=1234", "--fake-loss=nan"};
    Check(ParseDediServerOptions(3, invalid, options).error == DediOptionError::InvalidValue &&
          options.port == 32000, "invalid server value and atomic output");
    const char* missing[] = {"dedi", "--bots", "--port=32000"};
    Check(ParseDediServerOptions(3, missing, options).error == DediOptionError::MissingValue,
          "missing server value");
    const char* unknown[] = {"dedi", "--bogus"};
    Check(ParseDediServerOptions(2, unknown, options).error == DediOptionError::UnknownOption,
          "unknown server option");

    // 先核对模式本身给出的默认值，再把自定义值放在模式的前后，确保参数次序不会影响结果。
    const char* blitz[] = {"dedi", "--mode=conquest_blitz"};
    Check(ParseDediServerOptions(2, blitz, options).error == DediOptionError::None &&
          options.mode_id == "conquest_blitz" && options.tickets == 100 &&
          options.respawn_ticks == 120 && options.idle_timeout_sec == 0, "快速征服默认值错误");
    const char* rules[] = {"dedi", "--tickets", "2000", "--friendly-fire=false", "--respawn-ticks=89",
                           "--mode", "conquest_hardcore", "--redeploy-ticks", "72", "--squad-size=5",
                           "--bleed-interval=30", "--idle-timeout-sec", "10"};
    Check(ParseDediServerOptions(int(std::size(rules)), rules, options).error == DediOptionError::None &&
          options.tickets == 2000 && options.respawn_ticks == 89 && options.redeploy_ticks == 72 &&
          options.bleed_interval_ticks == 30 && !options.friendly_fire && options.squad_size == 5 &&
          options.idle_timeout_sec == 10, "显式规则应覆盖模式默认值");
    // 任何一项出错，调用者之前的配置都应保持原样。
    for (const char* arg : {"--tickets=2001", "--respawn-ticks=65536", "--redeploy-ticks=0",
                            "--bleed-interval=0", "--squad-size=65", "--friendly-fire=2", "--idle-timeout-sec=-1"}) {
        const char* bad[] = {"dedi", "--tickets=10", arg};
        Check(ParseDediServerOptions(3, bad, options).error == DediOptionError::InvalidValue &&
              options.tickets == 2000, "非法规则不应覆盖原配置");
    }
    for (const char* value : {"true", "1", "false", "0"}) {
        const char* friendly[] = {"dedi", "--friendly-fire", value};
        Check(ParseDediServerOptions(3, friendly, options).error == DediOptionError::None &&
              options.friendly_fire == (*value == 't' || *value == '1'), "友伤开关解析错误");
    }
}

// 为一次热载验收创建隔离目录。测试只覆盖临时副本，避免碰到正在使用的原始编译产物。
struct TestDirectory {
    // 在指定根目录下以时间计数命名并创建一次测试专用目录，供不同 DLL 副本和符号文件使用，创建失败会中止用例。
    explicit TestDirectory(const fs::path& root)
        : path(fs::absolute(root) / ("track_d_test_" + std::to_string(Clock::now().time_since_epoch().count()))) {
        Check(fs::create_directory(path), "could not create isolated DLL fixture directory");
    }

    // 析构时递归清理本用例的临时目录，即使清理失败也通过 error_code 接收错误，避免析构抛异常。
    ~TestDirectory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }

    fs::path path;
};

// 将 DLL 路径的扩展名换为 .pdb，得到测试需要并排复制或检查的调试符号文件路径。
fs::path PdbPath(fs::path image) {
    return image.replace_extension(".pdb");
}

// 把指定测试版本覆盖到热重载器监视的原路径，同时准备对应调试符号。之后由加载器自行复制到新的活动文件。
void InstallMock(const fs::path& dll, const fs::path& pdb, const fs::path& original) {
    Check(fs::copy_file(dll, original, fs::copy_options::overwrite_existing),
          "could not overwrite original module");
    if (!pdb.empty()) {
        Check(fs::copy_file(pdb, PdbPath(original), fs::copy_options::overwrite_existing),
              "could not overwrite original PDB");
    }
}

// 通过测试库的版本探针辨别正在运行的库。仅凭新文件已写到磁盘，不能说明上下文真的切换到了新代码。
std::uint32_t BuildId(const CoreDllHotReloader& core) {
    using ReadId = std::uint32_t (*)();
#ifdef _WIN32
    const auto handle = GetModuleHandleW(core.ShadowPath().c_str());
    Check(handle != nullptr, "Windows shadow image must already be loaded");
    const auto read = reinterpret_cast<ReadId>(GetProcAddress(handle, "mock_bf_core_build_id"));
#else
    const auto handle = dlopen(core.ShadowPath().c_str(), RTLD_NOW | RTLD_NOLOAD);
    Check(handle != nullptr, "ELF shadow image must already be loaded");
    const auto read = reinterpret_cast<ReadId>(dlsym(handle, "mock_bf_core_build_id"));
    dlclose(handle); // 只归还本次查询增加的引用，加载器仍持有自己的引用。
#endif
    Check(read != nullptr, "mock build ID is missing");
    return read();
}

// 先查询当前上下文序列化所需长度，再取得完整字节串；两个实例状态是否相同就能通过字节比较来断言。
std::vector<std::byte> State(const CoreDllHotReloader& core) {
    const auto& api = core.Api();
    std::vector<std::byte> bytes(api.serialize_size(core.Context()));
    Check(!bytes.empty() && api.serialize_memory(core.Context(), bytes.data(), bytes.size()),
          "could not serialize test state");
    return bytes;
}

// 给指定测试帧构造可重复的快照与输入，经过同一套 C 接口投递和推进。两个版本从相同状态出发时，应得出相同的后续历史。
void Step(CoreDllHotReloader& core, std::uint32_t frame) {
    SimWorldSnapshot snapshot{};
    snapshot.server_tick = frame;
    snapshot.ack_client_tick_for_receiver = frame - 1;
    snapshot.building_count = 1;
    snapshot.building_alive_masks[0] = UINT64_MAX >> (frame % 64);
    core.Api().ingest_snapshot(core.Context(), &snapshot);

    SimInputCmd input{};
    input.move_forward_q7 = static_cast<std::int8_t>(frame % 127);
    input.button_mask = frame % 29 == 0 ? SIM_BTN_JUMP : 0;
    const auto* view = core.Api().tick_and_interpolate(core.Context(), 1.0f / 60.0f, &input);
    Check(view && view->local_pred_tick == frame && view->remote_interp_tick == frame,
          "prediction and interpolation frame continuity");
}

#ifdef TRACK_D_REAL_CORE
// 简化库只能验证旧版兼容性。这里逐项检查真实库的 26 个入口，再调用其中几个核对返回的数据。
void CheckRealApi(const CoreDllHotReloader& core) {
    const auto& a = core.Api();
    Check(a.create && a.create_with_map && a.destroy && a.ingest_snapshot && a.tick_and_interpolate &&
          a.set_render_options && a.get_map_crc64 && a.serialize_size && a.serialize_memory &&
          a.deserialize_memory && a.load_animation && a.get_match_hud && a.ingest_tactical &&
          a.attach_network && a.attach_tactical_network && a.connect_udp && a.local_slot &&
          a.network_state && a.load_weapons && a.get_weapon_count && a.get_weapon_info &&
          a.get_weapons_crc64 && a.get_map_info && a.get_ui_extras && a.start_local_match &&
          a.reset_local_match, "真实核心应绑定全部 26 个入口");
    SimMapInfo map{};
    SimLocalUiExtras extras{};
    SimWeaponInfo info{};
    const auto count = a.get_weapon_count(core.Context());
    Check(a.get_map_info(core.Context(), &map) && map.crc64 == a.get_map_crc64(core.Context()) &&
          a.get_ui_extras(core.Context(), &extras) && count > 0 && count <= SIM_MAX_WEAPONS &&
          a.get_weapon_info(core.Context(), std::uint8_t(count - 1), &info) && info.id == count - 1,
          "无法通过新绑定的入口查询地图、界面或装备");
}

// 两种宿主都要保留装备包：一种在创建加载器时传入，另一种在打开核心之后传入。
void TestRealCore() {
    std::ifstream file(TRACK_D_WEAPONS, std::ios::binary | std::ios::ate);
    Check(file && file.tellg() > 0, "无法读取测试装备包");
    std::vector<std::byte> bytes(static_cast<std::size_t>(file.tellg()));
    file.seekg(0);
    Check(bool(file.read(reinterpret_cast<char*>(bytes.data()), bytes.size())), "测试装备包读取不完整");
    for (bool after_open : {false, true}) {
        auto source = bytes;
        CoreClientConfig config{};
        if (!after_open) config.weapons = source;
        CoreDllHotReloader core(TRACK_D_REAL_CORE, config);
        Check(core.Open() && (!after_open || core.LoadWeapons(source)), "真实核心加载装备包失败");
        CheckRealApi(core);
        const auto crc = core.Api().get_weapons_crc64(core.Context());
        const auto count = core.Api().get_weapon_count(core.Context());
        // 故意覆盖调用者的数组并提交坏包，检测加载器是否误用借来的地址或覆盖了有效缓存。
        std::fill(source.begin(), source.end(), std::byte{});
        Check(crc != 0 && !core.LoadWeapons(source), "坏包不应替换已经加载的装备目录");
        SimInputCmd input{};
        const auto* view = core.Api().tick_and_interpolate(core.Context(), 1.0f / 60.0f, &input);
        Check(view && view->local_pred_tick == 1, "未能推进真实核心的预测步号");
        Check(core.ReloadNow(), "真实核心热重载失败");
        CheckRealApi(core);
        view = core.Api().tick_and_interpolate(core.Context(), 0, nullptr);
        Check(view && view->local_pred_tick == 1 && core.Api().get_weapons_crc64(core.Context()) == crc &&
              core.Api().get_weapon_count(core.Context()) == count, "热重载丢失了原装备目录或步号");
    }
    std::printf("真实核心 26 个入口、装备缓存和预测进度检查通过\n");
}
#endif

// 用两个可替换的测试库验证状态能跨版本恢复，也覆盖替换失败后的处理。对照 core_dll_hot_reloader.cpp 可跟踪哪个对象负责重新创建上下文。
void TestHotReload(const fs::path& build_root, const fs::path& first, const fs::path& second,
                   const fs::path& first_pdb, const fs::path& second_pdb) {
    const TestDirectory dir(build_root);
    auto original = dir.path / "bf_core";
    original += first.extension();
    InstallMock(first, first_pdb, original);

    const std::array map{std::byte{0xBF}, std::byte{0x50}};
    const CoreClientConfig config{3, SIM_COORD_LH_ZUP_CENTIMETERS, map};
    // 从同一个 DLL 建两个实例，两者使用相同测试输入。只给其中一个热替换，另一个持续运行，供后面逐帧对照。
    CoreDllHotReloader reloaded(original, config);
    CoreDllHotReloader control(original, config);
    Check(reloaded.Open() && control.Open(), "open both shadow-loaded contexts");
    // 老版本没有装备接口，照常打开；若宿主明确请求加载装备包，必须返回失败。
    Check(!reloaded.Api().load_weapons && !reloaded.LoadWeapons(map), "旧测试库应能在缺少扩展入口时启动");
    const auto initial_shadow = reloaded.ShadowPath();
    Check(initial_shadow != control.ShadowPath() && initial_shadow != original,
          "simultaneous contexts need distinct shadow files");
    Check(BuildId(reloaded) == 1 && BuildId(control) == 1, "initial build ID");
    Check(first_pdb.empty() || fs::file_size(PdbPath(initial_shadow)) == fs::file_size(first_pdb),
          "first PDB shadow copy");
    Check(reloaded.ReloadIfChanged() == CoreReloadResult::NoChange, "unchanged module should stay loaded");
    reloaded.Api().set_render_options(reloaded.Context(), true, true);
    control.Api().set_render_options(control.Context(), true, true);

    for (std::uint32_t frame = 1; frame <= 120; ++frame) {
        Step(reloaded, frame);
        Step(control, frame);
    }
    const auto before = State(reloaded);
    Check(before == State(control), "identical pre-reload states");
    const auto* before_view = reloaded.Api().tick_and_interpolate(reloaded.Context(), 0, nullptr);
    const float before_x = before_view->player_positions[0];

    InstallMock(second, second_pdb, original);
    const auto start = Clock::now();
    const bool ok = reloaded.ReloadNow();
    const auto reload_ms = Milliseconds(Clock::now() - start).count();
    std::printf("hot reload: %.3f ms; original overwritten while both v1 contexts were live;"
                " state bytes %zu\n", reload_ms, before.size());
    Check(ok, "could not hot reload build 2");
    Check(BuildId(reloaded) == 2 && BuildId(control) == 1, "v2 is live while control stays on v1");
    Check(!fs::exists(initial_shadow) && !fs::exists(PdbPath(initial_shadow)),
          "retired shadow files must be deleted");
    Check(second_pdb.empty() || fs::file_size(PdbPath(reloaded.ShadowPath())) == fs::file_size(second_pdb),
          "second PDB shadow copy");
    // 比较切换瞬间的全部持久字节，再从新实例重新取得渲染视图核对步号和位置。接下来 120 步继续比较，可发现第一帧看不出来的历史数据丢失。
    Check(State(reloaded) == before, "all bytes must match immediately after restore");
    const auto* after_view = reloaded.Api().tick_and_interpolate(reloaded.Context(), 0, nullptr);
    Check(after_view->local_pred_tick == 120 && after_view->remote_interp_tick == 120 &&
          after_view->player_positions[0] == before_x, "frame numbers and position must survive reload");

    for (std::uint32_t frame = 121; frame <= 240; ++frame) {
        Step(reloaded, frame);
        Step(control, frame);
        Check(State(reloaded) == State(control), "state mismatch with uninterrupted control");
    }
    std::printf("continuity: frame 120 restore and frames 121-240 match the uninterrupted run byte-for-byte\n");

    // 将原始 DLL 故意换成无效文件。这次应报告新版加载失败，但仍能从原活动副本恢复到第 2 版及其状态，所以恢复错误码应为空。
    const auto checkpoint = State(reloaded);
    {
        std::ofstream broken(original, std::ios::binary | std::ios::trunc);
        broken << "invalid module";
        Check(broken.good(), "could not write invalid replacement for recovery test");
    }
    Check(!reloaded.ReloadNow() && reloaded.LastError() == CoreDllError::LoadFailed &&
          reloaded.LastRecoveryError() == CoreDllError::None && reloaded.IsLoaded() &&
          BuildId(reloaded) == 2 && State(reloaded) == checkpoint,
          "failed replacement must recover the old generation and its state");

    const auto previous_stamp = fs::last_write_time(original);
    InstallMock(first, first_pdb, original);
    fs::last_write_time(original, previous_stamp + 2s);
    Check(reloaded.ReloadIfChanged() == CoreReloadResult::Reloaded &&
          BuildId(reloaded) == 1 && State(reloaded) == checkpoint &&
          reloaded.ReloadIfChanged() == CoreReloadResult::NoChange, "timestamp-driven reload and unchanged poll");

    // 源 DLL 有效也可能无法替换。这个实例只给检查点留一个字节，保存阶段就应失败，当前核心仍须保持可用。
    CoreDllHotReloader small_buffer(original, config, 1);
    Check(small_buffer.Open() && !small_buffer.ReloadNow() &&
          small_buffer.LastError() == CoreDllError::StateTooLarge && small_buffer.IsLoaded(),
          "an undersized checkpoint buffer must keep the live context");
    std::printf("recovery: invalid replacement rolled back; timestamp polling and buffer guard passed\n");
    Check(reload_ms < 15, "hot reload transaction must be below 15 ms");
}

} // namespace

// 直接运行和 CTest 使用相同的检查。显式路径优先，无参数时可用环境变量把临时副本放在本机 SSD。
int main(int argc, char** argv) {
    try {
        Check(argc == 1 || argc == 4 || argc == 6,
              "expected no arguments or build root, two module paths and optionally two PDB paths");
        TestBudgetAndOptions();
        TestScheduler();
        if (argc == 1) {
            const auto* scratch = std::getenv("TRACK_D_TEST_SCRATCH_DIR");
            if (!scratch || !*scratch) scratch = TRACK_D_DEFAULT_SCRATCH_DIR;
#ifdef TRACK_D_PDB_V1
            TestHotReload(scratch, TRACK_D_MOCK_V1, TRACK_D_MOCK_V2, TRACK_D_PDB_V1, TRACK_D_PDB_V2);
#else
            TestHotReload(scratch, TRACK_D_MOCK_V1, TRACK_D_MOCK_V2, {}, {});
#endif
        } else {
            TestHotReload(argv[1], argv[2], argv[3], argc == 6 ? argv[4] : "", argc == 6 ? argv[5] : "");
        }
#ifdef TRACK_D_REAL_CORE
        TestRealCore();
#endif
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Track D FAIL: %s\n", error.what());
        return EXIT_FAILURE;
    }
}
