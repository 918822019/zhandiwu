#include "dedi_tick_scheduler.hpp"
#include "net_common.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <numeric>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#endif

#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
#include <immintrin.h>
#endif

namespace bf::net {
namespace {

constexpr auto kSpinTime = std::chrono::microseconds{1500};

// 在短暂忙等时提示处理器正在自旋，以降低紧循环的执行压力。何时停止仍由 WaitUntil 比较单调时钟决定。
void CpuRelax() noexcept {
#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

template<class Number>
// 用 from_chars 从字符串解析数字，并要求恰好读完整个字符串，后面多余的字符也会令本选项失败。
bool ParseNumber(std::string_view value, Number& out) noexcept {
    if (value.empty()) {
        return false;
    }
    const auto end = value.data() + value.size();
    const auto result = std::from_chars(value.data(), end, out);
    return result.ec == std::errc{} && result.ptr == end;
}

} // namespace

// 建立节拍所用的时间起点。Windows 额外准备高精度等待工具，若系统不支持，等待代码仍保留普通休眠的路径。
DediTickScheduler::DediTickScheduler() noexcept {
#ifdef _WIN32
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    coarse_timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!coarse_timer_) {
        timer_period_requested_ = timeBeginPeriod(1) == TIMERR_NOERROR;
    }
#endif
    epoch_ = Clock::now();
}

// 释放 Windows 计时器资源并撤销曾成功请求的时钟精度设置，以免进程在调度器退出后仍维持该设置。
DediTickScheduler::~DediTickScheduler() {
#ifdef _WIN32
    if (coarse_timer_) {
        CloseHandle(coarse_timer_);
    }
    if (timer_period_requested_) {
        timeEndPeriod(1);
    }
#endif
}

// 以同一时间起点加上 tick 次 1/60 秒求绝对截止时刻，避免把上一次晚醒的误差每步再加一次。
DediTickScheduler::Clock::time_point DediTickScheduler::Deadline(std::int64_t tick) const noexcept {
    return epoch_ + std::chrono::duration_cast<Clock::duration>(kPeriod * tick);
}

// 离截止时刻较远时让线程休眠，让出 CPU；最后一小段循环检查时间，以减轻操作系统唤醒精度对时间点的影响。
void DediTickScheduler::WaitUntil(Clock::time_point deadline) noexcept {
#ifdef _WIN32
    // 多路编译占满处理器时，定时器到点不等于线程已经得到执行机会。
    // 只在等待节拍期间把当前普通线程提高一档，离开前恢复，不改变进程或其他线程。
    const auto thread = GetCurrentThread();
    const bool raised = GetThreadPriority(thread) == THREAD_PRIORITY_NORMAL &&
                        SetThreadPriority(thread, THREAD_PRIORITY_ABOVE_NORMAL);
#endif
    const auto coarse_deadline = deadline - kSpinTime;
    const auto remaining = coarse_deadline - Clock::now();
    if (remaining > Clock::duration::zero()) {
#ifdef _WIN32
        using TimerUnits = std::chrono::duration<std::int64_t, std::ratio<1, 10000000>>;
        const auto units = std::chrono::duration_cast<TimerUnits>(remaining).count();
        if (coarse_timer_ && units > 0) {
            LARGE_INTEGER due_time{};
            due_time.QuadPart = -units;
            if (!SetWaitableTimer(coarse_timer_, &due_time, 0, nullptr, nullptr, FALSE) ||
                WaitForSingleObject(coarse_timer_, INFINITE) != WAIT_OBJECT_0) {
                std::this_thread::sleep_until(coarse_deadline);
            }
        } else if (!coarse_timer_) {
            // 向下取整，给最后一小段忙等留出时间。
            const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
            if (milliseconds.count() > 0) {
                Sleep(static_cast<DWORD>(milliseconds.count()));
            }
        }
#else
        std::this_thread::sleep_until(coarse_deadline);
#endif
    }
    while (Clock::now() < deadline) {
        CpuRelax();
    }
#ifdef _WIN32
    if (raised) SetThreadPriority(thread, THREAD_PRIORITY_NORMAL);
#endif
}

// 先等到下一步的截止时刻，再看醒来时已有几步到期。返回的是调用者应连续执行的固定步数；它本身不做物理或网络计算。
unsigned DediTickScheduler::WaitForNextBatch() noexcept {
    WaitUntil(Deadline(next_tick_));
    const auto now = Clock::now();
    // 如果落后太多，只补做四步，并重新设置后续调度的时间起点。这样一次停顿不会让服务器一直忙于偿还旧步数。
    if (now >= Deadline(next_tick_ + kMaxCatchUpTicks)) {
        ++overrun_count_;
        epoch_ = now;
        next_tick_ = 1;
        return kMaxCatchUpTicks;
    }

    unsigned due = 1;
    while (due < kMaxCatchUpTicks && now >= Deadline(next_tick_ + due)) {
        ++due;
    }
    next_tick_ += due;
    return due;
}

// 把调用者测得的工作时长转成微秒并写入固定环。只记录当前样本，不在每个模拟步内排序或扩容。
void DediTickScheduler::RecordWork(Clock::duration duration) noexcept {
    using Microseconds = std::chrono::duration<double, std::micro>;
    work_us_[write_index_] = Microseconds(duration).count();
    write_index_ = (write_index_ + 1) % kBudgetWindow;
    sample_count_ = std::min(sample_count_ + 1, kBudgetWindow);
}

// 复制并排序最近最多 1024 个工作耗时，按 P99 与 3000、4000 微秒的工作预算对照。这两个阈值衡量每步实际工作，60 Hz 的完整周期约是 16667 微秒。
TickBudgetReport DediTickScheduler::GetBudgetReport() const noexcept {
    TickBudgetReport report{};
    if (sample_count_ == 0) {
        return report;
    }

    std::array<double, kBudgetWindow> sorted;
    const auto end = sorted.begin() + sample_count_;
    std::copy_n(work_us_.begin(), sample_count_, sorted.begin());
    std::sort(sorted.begin(), end);

    report.sample_count = sample_count_;
    report.avg_us = std::accumulate(sorted.begin(), end, 0.0) / sample_count_;
    report.p99_us = sorted[(sample_count_ * 99 + 99) / 100 - 1];
    report.max_us = *(end - 1);
    if (report.p99_us <= kBudgetTargetUs) {
        report.health = TickBudgetHealth::Healthy;
    } else if (report.p99_us <= kBudgetLimitUs) {
        report.health = TickBudgetHealth::NearLimit;
    } else {
        report.health = TickBudgetHealth::OverBudget;
    }
    return report;
}

// 同时接受 --port 27015 和 --port=27015。先在局部选项上解析全部参数，遇到未知参数、缺值或越界就保留原输出，返回出错的是哪个选项。
DediOptionResult ParseDediServerOptions(
    int argc, const char* const* argv, DediServerOptions& out) noexcept {
    DediServerOptions parsed{};
    // 先记下哪些值明确给过，最后再填模式默认值。这样把 --mode 放到末尾也不会覆盖前面的选项。
    bool has_mode = false, has_tickets = false, has_respawn = false;
    bool has_bleed = false, has_friendly_fire = false, has_squad_size = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--loopback-only") { parsed.loopback_only = true; continue; }
        const auto equals = arg.find('=');
        const auto option = arg.substr(0, equals);
        if (option != "--port" && option != "--bots" && option != "--max-ticks" &&
            option != "--fake-rtt" && option != "--fake-loss" &&
            option != "--map" && option != "--anim" && option != "--match-id" &&
            option != "--report-url" && option != "--report-token" &&
            option != "--roster-json" && option != "--map-name" && option != "--tickets" && option != "--spawn-preset" &&
            option != "--mode" && option != "--respawn-ticks" && option != "--redeploy-ticks" &&
            option != "--bleed-interval" && option != "--friendly-fire" && option != "--squad-size" &&
            option != "--idle-timeout-sec") {
            return {DediOptionError::UnknownOption, option};
        }

        // 同时接受 --port=7777 和 --port 7777。若下一项以 -- 开头，就留给下一项解析，并将当前选项视为缺少值。
        std::string_view value;
        if (equals != std::string_view::npos) {
            value = arg.substr(equals + 1);
        } else if (i + 1 < argc && !std::string_view(argv[i + 1]).starts_with("--")) {
            value = argv[++i];
        }
        if (value.empty()) {
            return {DediOptionError::MissingValue, option};
        }

        bool valid;
        if (option == "--port") {
            valid = ParseNumber(value, parsed.port) && parsed.port != 0;
        } else if (option == "--bots") {
            valid = ParseNumber(value, parsed.bots) && parsed.bots <= kMaxPlayers;
        } else if (option == "--max-ticks") {
            valid = ParseNumber(value, parsed.max_ticks);
        } else if (option == "--mode") {
            // 平台可下发新模式及其具体规则。这里只检查标识的格式，不把模式限定在内置列表里。
            valid = value.size() <= 64 && value.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == value.npos;
            parsed.mode_id = value;
            has_mode = true;
        } else if (option == "--tickets") {
            valid = ParseNumber(value, parsed.tickets) && parsed.tickets >= 1 && parsed.tickets <= 2000;
            has_tickets = true;
        } else if (option == "--respawn-ticks") {
            valid = ParseNumber(value, parsed.respawn_ticks) && parsed.respawn_ticks != 0;
            has_respawn = true;
        } else if (option == "--redeploy-ticks") {
            valid = ParseNumber(value, parsed.redeploy_ticks) && parsed.redeploy_ticks != 0;
        } else if (option == "--bleed-interval") {
            valid = ParseNumber(value, parsed.bleed_interval_ticks) && parsed.bleed_interval_ticks != 0;
            has_bleed = true;
        } else if (option == "--friendly-fire") {
            parsed.friendly_fire = value == "1" || value == "true";
            valid = parsed.friendly_fire || value == "0" || value == "false";
            has_friendly_fire = true;
        } else if (option == "--squad-size") {
            valid = ParseNumber(value, parsed.squad_size) && parsed.squad_size >= 1 && parsed.squad_size <= kMaxPlayers;
            has_squad_size = true;
        } else if (option == "--idle-timeout-sec") {
            valid = ParseNumber(value, parsed.idle_timeout_sec);
        } else if (option == "--spawn-preset") { valid=value=="objectives"; parsed.spawn_preset=value;
        } else if (option == "--map") { parsed.map = value; valid = true;
        } else if (option == "--anim") { parsed.anim = value; valid = true;
        } else if (option == "--match-id") { parsed.match_id = value; valid = true;
        } else if (option == "--report-url") { parsed.report_url = value; valid = true;
        } else if (option == "--report-token") { parsed.report_token = value; valid = true;
        } else if (option == "--roster-json") { parsed.roster_json = value; valid = true;
        } else if (option == "--map-name") { parsed.map_name = value; valid = true;
        } else {
            // 两个弱网选项都是非负数，但 RTT 的单位是毫秒、允许到 300，丢包率的单位是百分比、最多 100；两者都拒绝非有限值。
            const bool rtt = option == "--fake-rtt";
            float& number = rtt ? parsed.fake_rtt_ms : parsed.fake_loss_percent;
            valid = ParseNumber(value, number) && std::isfinite(number) &&
                    number >= 0 && number <= (rtt ? 300 : 100);
        }
        if (!valid) {
            return {DediOptionError::InvalidValue, option};
        }
    }
    // 手动只指定模式时采用目录的内置规则。平台传来的具体数值或手动指定的数值总是优先。
    if (has_mode && !has_squad_size) parsed.squad_size = 4;
    if (parsed.mode_id == "conquest_blitz") {
        if (!has_tickets) parsed.tickets = 100;
        if (!has_respawn) parsed.respawn_ticks = 120;
    } else if (parsed.mode_id == "conquest_hardcore") {
        if (!has_tickets) parsed.tickets = 150;
        if (!has_bleed) parsed.bleed_interval_ticks = 45;
        if (!has_friendly_fire) parsed.friendly_fire = true;
    }
    // 到这里说明每个参数都通过校验，才整份替换调用方的配置。较早遇到未知选项或错误值时，旧配置不会被部分覆盖。
    out = parsed;
    return {};
}

} // namespace bf::net
