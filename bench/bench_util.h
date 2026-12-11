#pragma once
// 两个基准共用的测量工具：单调时钟、进程 CPU 时间、对数直方图与 CPU 闭环调速器。
// 直方图与调速器必须两边实现完全一致，否则 SHM 与 socket 的对比不是同一把尺子。
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <ctime>

namespace acceptance_bench {

/** @brief 单调时钟纳秒时间戳 */
inline uint64_t NowNs() noexcept
{
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

/** @brief 本进程已消耗的 CPU 时间（user + sys，纳秒） */
inline uint64_t CpuTimeNs() noexcept
{
    timespec ts{};
    ::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

/** @brief 本线程已消耗的 CPU 时间（纳秒），用于把"某一个线程"的利用率压到目标区间 */
inline uint64_t ThreadCpuTimeNs() noexcept
{
    timespec ts{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

/** @brief 睡够 ns 纳秒；被信号打断则继续睡完剩余部分 */
inline void SleepNs(uint64_t ns) noexcept
{
    if (!ns)
        return;
    timespec req{static_cast<time_t>(ns / 1000000000ULL), static_cast<long>(ns % 1000000000ULL)};
    while (::clock_nanosleep(CLOCK_MONOTONIC, 0, &req, &req) == EINTR && (req.tv_sec || req.tv_nsec))
    {
    }
}

/** @brief 确定性 1/64 抽样：对序号做一次哈希，不消耗随机数也不必逐条判断 */
inline bool Sampled(uint64_t sequence) noexcept
{
    uint64_t x = sequence + 0x9e3779b97f4a7c15ULL;
    x          = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x          = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return (x ^ (x >> 31)) % 64 == 0;
}

/** @brief 对数直方图：每个二进制量级分 64 桶，记录时延分布 */
struct histogram
{
    std::array<uint64_t, 4096> bins{};
    uint64_t samples = 0;

    void add(uint64_t value) noexcept
    {
        if (!value)
            value = 1;
        const unsigned exponent = 63 - __builtin_clzll(value);
        const uint64_t base     = uint64_t(1) << exponent;
        ++bins[exponent * 64 + (value - base) * 64 / base];
        ++samples;
    }
    /** @brief 按桶中点求均值：桶宽是该量级的 1/64，相对误差 < 1.6% */
    double mean() const noexcept
    {
        if (!samples)
            return 0.0;
        double total = 0.0;
        for (unsigned i = 0; i < bins.size(); ++i)
        {
            if (!bins[i])
                continue;
            const auto base = static_cast<double>(uint64_t(1) << (i / 64));
            total += static_cast<double>(bins[i]) * (base * (1.0 + (static_cast<double>(i % 64) + 0.5) / 64.0));
        }
        return total / static_cast<double>(samples);
    }
    uint64_t percentile(double p) const noexcept
    {
        const auto rank      = static_cast<uint64_t>(std::ceil(samples * p));
        uint64_t accumulated = 0;
        for (unsigned i = 0; i < bins.size(); ++i)
            if ((accumulated += bins[i]) >= rank && rank)
            {
                const uint64_t base = uint64_t(1) << (i / 64);
                return base + ((i % 64 + 1) * base + 63) / 64;
            }
        return 0;
    }
};

/**
 * @brief CPU 闭环调速器：把本进程的 CPU 利用率压进 [lo, hi]，连续若干个窗口都落在
 *        区间内即视为收敛。
 *
 * 控制律：窗口内测得"每批 CPU 成本" c，要让利用率达到目标 u，每批应占用的墙钟时间
 * 就是 c/u。实际每批只用了 c 左右，差额累加成"欠下的空闲时间"（赤字）。
 *
 * 赤字必须攒够再一次性睡掉：本机是非实时系统，nanosleep(8us) 实际会被调度器唤醒
 * 延迟放大到约 60us，按批睡会让利用率在 0.83 与 0.30 之间来回震荡而不收敛。
 */
class CpuGovernor
{
 public:
    /** @param per_thread  true 时按本线程的 CPU 时间调速（而不是整个进程） */
    CpuGovernor(double lo, double hi, bool per_thread = false) noexcept
        : lo_(lo), hi_(hi), per_thread_(per_thread), window_cpu_(Cpu(per_thread)), last_wall_(window_wall_)
    {
    }

    /** @brief 每完成一批调用一次，返回本批之后应睡眠的纳秒数（通常为 0） */
    uint64_t OnBatch() noexcept
    {
        const uint64_t wall = NowNs();
        const int64_t spent = static_cast<int64_t>(wall - last_wall_);
        last_wall_          = wall;
        // 赤字累计：本批配额减去实际墙钟。允许为负（记作"信用"）——若钳在 0，
        // 偶尔一批耗时偏长就会丢掉已累积的配额，长期看系统性少睡，利用率停在区间上方。
        debt_ += static_cast<int64_t>(period_) - spent;
        if (debt_ < -static_cast<int64_t>(kMaxCreditNs))
            debt_ = -static_cast<int64_t>(kMaxCreditNs);
        ++batches_;

        if (wall - window_wall_ >= kWindowNs)
        {
            const uint64_t cpu = Cpu(per_thread_);
            const double d_wall  = static_cast<double>(wall - window_wall_);
            const double d_cpu   = static_cast<double>(cpu - window_cpu_);
            const double per_batch_cpu = d_cpu / static_cast<double>(batches_);
            util_ = d_wall > 0.0 ? d_cpu / d_wall : 0.0;
            period_ = per_batch_cpu / ((lo_ + hi_) * 0.5);
            stable_ = (util_ >= lo_ && util_ <= hi_) ? stable_ + 1 : 0;
            // 调速器只能降速：若从未需要睡眠而利用率仍低于下限（时间花在等对端而非 CPU 上），
            // 再等也不会收敛，记录下来并放行，由调用方按实测值报告。
            below_ = (util_ < lo_ && debt_ < 0) ? below_ + 1 : 0;
            ++windows_;
            window_wall_ = wall;
            window_cpu_  = cpu;
            batches_     = 0;
        }
        if (debt_ < static_cast<int64_t>(kMinSleepNs))
            return 0;
        // 不在这里清零：睡掉的墙钟会出现在下一批的 spent 里，由它把赤字冲销掉。
        // 若此处也清零，等于同一笔空闲被扣两次，长期看系统性少睡。
        const auto idle = static_cast<uint64_t>(debt_);
        return idle > kMaxSleepNs ? kMaxSleepNs : idle;
    }

    /** @brief 可以开始计时：已稳定落在区间内，或已确认调不动（按实测值报告） */
    bool converged() const noexcept { return stable_ >= kStableWindows || windows_ >= kMaxWindows; }
    /** @brief 没能稳定落进区间；此时 cpu_pct 是实测值而非目标值 */
    bool unsettled() const noexcept { return stable_ < kStableWindows && windows_ >= kMaxWindows; }
    /** @brief 全速运转也达不到目标下限（瓶颈在对端而非 CPU） */
    bool below_target() const noexcept { return below_ >= kBelowWindows; }
    double util() const noexcept { return util_; }
    /** @brief 当前每批应占用的墙钟时间（纳秒） */
    uint64_t period_ns() const noexcept { return static_cast<uint64_t>(period_); }

 private:
    static constexpr uint64_t kWindowNs      = 200000000ULL;  // 200 ms 统计窗口
    static constexpr uint64_t kMinSleepNs    = 1000000ULL;    // 赤字攒够 1 ms 再睡
    static constexpr uint64_t kMaxSleepNs    = 200000000ULL;  // 单次最多睡 200 ms
    static constexpr uint64_t kMaxCreditNs   = 20000000ULL;   // 信用上限 20 ms，避免长期不睡
    static constexpr unsigned kStableWindows = 3;             // 连续 3 个窗口达标才算收敛
    static constexpr unsigned kBelowWindows  = 5;             // 连续 5 个窗口低于下限即判定到不了
    static constexpr unsigned kMaxWindows    = 25;            // 25 个窗口（5 s）仍未稳定就按实测值放行

    double lo_;
    double hi_;
    static uint64_t Cpu(bool per_thread) noexcept
    {
        return per_thread ? ThreadCpuTimeNs() : CpuTimeNs();
    }

    bool per_thread_;
    uint64_t window_wall_ = NowNs();
    uint64_t window_cpu_;
    uint64_t last_wall_   = window_wall_;
    uint64_t batches_     = 0;
    double period_        = 0.0;  // 每批应占用的墙钟时间（ns），首个窗口内为 0 即全速
    int64_t debt_         = 0;
    double util_          = 0.0;
    unsigned stable_      = 0;
    unsigned below_       = 0;
    unsigned windows_     = 0;
};

}  // namespace acceptance_bench
