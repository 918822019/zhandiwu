#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ratio>
#include <string_view>

namespace bf::net {

// 阅读顺序：启动时解析命令行 → 每轮等待到期的模拟步 → 逐步执行物理与网络回调 → 按需查看耗时报告。
// 服务器的一步叫 tick。每秒 60 步，每步在游戏里推进 1/60 秒，与客户端每秒显示多少帧无关。
// 调度器只决定何时做、做几步。即使机器晚醒，模拟每一步的时间长度也不变。

// 根据 P99 评估工作耗时。没有样本时先不评级，3 毫秒以内正常，超过 4 毫秒为超预算。
enum class TickBudgetHealth { NoSamples, Healthy, NearLimit, OverBudget };

// 只统计实际工作耗时，单位为微秒，不含等待。举例说，把 100 步从快到慢排好，
// 第 99 步的耗时就是 P99。它能提示经常出现的慢步，单次最慢值则看 max_us。
struct TickBudgetReport {
    std::size_t sample_count = 0; // 当前窗口中的有效样本数，最多 kBudgetWindow 个。
    double avg_us = 0;            // 平均每步用时。
    double p99_us = 0;
    double max_us = 0;
    TickBudgetHealth health = TickBudgetHealth::NoSamples;
};

class DediTickScheduler {
public:
    // 单调时钟用于衡量时间差。用分数描述周期，避免把每一步取整成 16 毫秒后越跑越快。
    using Clock = std::chrono::steady_clock;
    using TickPeriod = std::chrono::duration<std::int64_t, std::ratio<1, 60>>;
    static constexpr TickPeriod kPeriod{1};
    static constexpr unsigned kMaxCatchUpTicks = 4; // 防止一次长停顿后一直忙于补步。
    static constexpr std::size_t kBudgetWindow = 1024;
    // 下面是单步工作预算。它小于约 16667 微秒的完整周期，给其他开销留出余量。
    static constexpr double kBudgetTargetUs = 3000;
    static constexpr double kBudgetLimitUs = 4000;

    DediTickScheduler() noexcept;
    ~DediTickScheduler();
    DediTickScheduler(const DediTickScheduler&) = delete;
    DediTickScheduler& operator=(const DediTickScheduler&) = delete;

    // 手动驱动时调用此函数，第一步在构造后一个周期到期。返回几步就连续做几步，再等下一批。
    unsigned WaitForNextBatch() noexcept;

    // 也可以直接传入“做一步”的回调。这里已经负责等待和逐步计时，调用方无需再等一次。
    template<class Work>
    unsigned RunNextBatch(Work&& physics_and_network) {
        const unsigned count = WaitForNextBatch();
        for (unsigned tick = 0; tick < count; ++tick) {
            const auto start = Clock::now();
            physics_and_network();
            RecordWork(Clock::now() - start);
        }
        return count;
    }

    // 手动驱动时每步记录一次。生成报告时才复制并排序样本，正常推进时只写一个格子。
    void RecordWork(Clock::duration duration) noexcept;
    [[nodiscard]] TickBudgetReport GetBudgetReport() const noexcept;
    // 仅当至少五步到期、只补四步时，才计一次超限。恰好四步到期不计。
    [[nodiscard]] std::uint64_t OverrunCount() const noexcept { return overrun_count_; }

private:
    // 从同一起点 epoch_ 算出下一步的截止时刻，先休眠，临近截止时再反复看钟。
    Clock::time_point Deadline(std::int64_t tick) const noexcept;
    void WaitUntil(Clock::time_point deadline) noexcept;

    // Windows 计时器和精度请求由构造函数准备、析构函数释放。
    void* coarse_timer_ = nullptr;
    bool timer_period_requested_ = false;
    Clock::time_point epoch_;
    std::int64_t next_tick_ = 1;
    std::uint64_t overrun_count_ = 0;
    // 环形缓冲区像首尾相接的格子。write_index_ 指向下次写入位置，写满后覆盖最旧的样本。
    std::array<double, kBudgetWindow> work_us_{};
    std::size_t write_index_ = 0;
    std::size_t sample_count_ = 0;
};

// 专用服务器启动配置。string_view 借用命令行或环境变量里的文本，使用期间要保留原文。
struct DediServerOptions {
    std::uint16_t port = 27015;
    unsigned bots = 0;
    std::uint64_t max_ticks = 0; // 0 表示持续运行，直到进程被停止。
    float fake_rtt_ms = 0;       // 模拟往返延迟，单位毫秒。
    float fake_loss_percent = 0; // 模拟丢包率，范围 0 到 100。
    bool loopback_only = false;  // 只允许本机回环连接。
    unsigned tickets = 200;      // 对局初始票数。
    std::string_view spawn_preset;
    std::string_view map, anim, match_id, report_url, report_token, roster_json;
    std::string_view map_name;
    // 一秒固定走 60 步。没有指定模式和小队大小的旧房间仍允许一个队长带七个机器人。
    std::string_view mode_id = "conquest_standard";
    std::uint16_t respawn_ticks = 180, redeploy_ticks = 60, bleed_interval_ticks = 60;
    bool friendly_fire = false;
    std::uint8_t squad_size = 8;
    unsigned idle_timeout_sec = 0; // 连续无人在线的秒数，0 表示不因空房退服。
};

enum class DediOptionError { None, UnknownOption, MissingValue, InvalidValue };

struct DediOptionResult {
    DediOptionError error = DediOptionError::None;
    std::string_view option; // 失败时指向出错的选项名，便于提示用户。
};

// 支持 --port 27015 和 --port=27015 两种写法。全部参数通过校验后才更新 out。
[[nodiscard]] DediOptionResult ParseDediServerOptions(
    int argc, const char* const* argv, DediServerOptions& out) noexcept;

} // namespace bf::net
