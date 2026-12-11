// readiness 模型的 1KiB 随机 batch 回显基准（客户端）。
//
// 用法：./bench_reactor_echo PATH BUSY BATCH_MAX SECONDS SEED [BATCH_MIN] [PAYLOAD_BYTES]
//   BUSY=1 时客户端持续轮询，不进入 poll 等待。
//   PAYLOAD_BYTES>0 时改为发送该长度的原始负载（前 8 字节放序号，回显时校验），
//   用于按包长扫描；缺省为带类型标签的 1028 字节 EchoMessage。
//
// 负载与口径：1KiB 消息、随机 batch、
// 每条消息记录发出到收到自身回声的时间，输出同一份 JSON 字段。
#include <shm_ipc/connection.h>
#include <shm_ipc/reactor.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "bench_util.h"
#include "controlled_message.h"
#include "random_batch.h"

using E = shm::ErrorCode;

namespace {
uint64_t now() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
struct benchmark
{
    shm::Reactor reactor;
    shm::Connection peer;
    BenchmarkMessage outgoing{}, incoming{};
    acceptance_bench::RandomBatch batches;
    // 采样时间戳按最大 batch 分配：环形缓冲小于在途帧数时，尚未回声的采样会被
    // 覆盖，测出来的 RTT 不可信。batch 现在可以开得比单次收割上限大得多。
    std::vector<uint64_t> timestamps;
    std::array<shm::MessageView, 256> views{};  // 复用，避免每次收割都初始化
    acceptance_bench::histogram latency;
    uint64_t sent = 0, received = 0, target = 0, measured = 0, start = 0, end = 0, phase_end = 0;
    uint64_t batch_count = 0, batch_messages = 0, prefix_count = 0, prefix_hash = 14695981039346656037ULL;
    uint64_t seed;
    double seconds;
    uint64_t measure_cpu0 = 0;  // 测量阶段起点的进程 CPU 时间
    acceptance_bench::CpuGovernor* governor = nullptr;
    bool busy = false, measuring = false, completed = false, failed = false;
    std::unique_ptr<char[]> payload;  // 原始负载模式（payload_bytes>0）的发送缓冲区
    uint32_t payload_bytes = 0;
    benchmark(unsigned high, double duration, uint64_t initial_seed, bool spin, unsigned low = 1,
              uint32_t raw_bytes = 0) noexcept
        : batches(low, high, initial_seed), seed(initial_seed), seconds(duration), busy(spin)
    {
        timestamps.assign(high, 0);
        std::memset(outgoing.payload, 42, sizeof(outgoing.payload));
        if (raw_bytes)
        {
            payload_bytes = raw_bytes;
            payload.reset(new char[raw_bytes]());
            std::memset(payload.get(), 42, raw_bytes);
        }
    }
    void fail(E ec) noexcept
    {
        std::fprintf(stderr, "benchmark: %s\n", shm::ErrorCodeName(ec));
        failed = true;
        peer.Close();
    }
    void next_batch() noexcept
    {
        const auto amount = batches.Next();
        target            = sent + amount;
        if (measuring)
        {
            ++batch_count;
            batch_messages += amount;
            if (prefix_count < 256)
            {
                prefix_hash = (prefix_hash ^ amount) * 1099511628211ULL;
                ++prefix_count;
            }
        }
    }
    // 尽力把 [sent, target) 发出去；环满时返回 kWouldBlock 由外层等待。
    void send() noexcept
    {
        while (sent < target)
        {
            if (measuring && acceptance_bench::Sampled(sent))
                timestamps[sent % timestamps.size()] = now();  // 在途帧数 <= high，取模即精确索引
            E ec;
            if (payload_bytes)
            {
                std::memcpy(payload.get(), &sent, sizeof(sent));  // 序号放在负载前 8 字节
                ec = peer.TrySend(shm::ConstBuffer{payload.get(), payload_bytes});
            }
            else
            {
                outgoing.sequence = sent;
                ec                = peer.TrySend(outgoing);
            }
            if (ec == E::kOk)
            {
                ++sent;
                continue;
            }
            if (ec != E::kWouldBlock)
            {
                fail(ec);
                return;
            }
            return;  // 等接收端排空后继续
        }
    }
    std::size_t receive() noexcept
    {
        std::size_t count = 0;
        const auto ec     = peer.TryReceiveBatch(views.data(), views.size(), &count);
        if (ec != E::kOk && ec != E::kWouldBlock)
        {
            fail(ec);
            return 0;
        }
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto arrival = now();
            if (payload_bytes)
            {
                uint64_t sequence = 0;
                std::memcpy(&sequence, views[i].bytes.data, sizeof(sequence));
                if (views[i].bytes.size != payload_bytes || sequence != received)
                {
                    fail(E::kProtocol);
                    return 0;
                }
            }
            else
            {
                BenchmarkMessage message;
                if (shm::PodMessageCodec<BenchmarkMessage>{}.Decode(views[i].bytes, message) != E::kOk ||
                    message.sequence != received)
                {
                    fail(E::kProtocol);
                    return 0;
                }
            }
            if (measuring)
            {
                ++measured;
                if (acceptance_bench::Sampled(received))
                    latency.add(arrival - timestamps[received % timestamps.size()]);
            }
            ++received;
        }
        return count;
    }
    void run() noexcept
    {
        phase_end = now() + 1000000000ULL;  // 1s 预热
        for (;;)
        {
            bool progress = false;
            if (sent < target)
            {
                send();
                if (failed)
                    return;  // 发送侧已经终止，别再进下面的 Wait
                progress = progress || sent == target;
            }
            receive();
            // 连接已终止时必须立刻退出：Close() 已把所有 Channel 注销，
            // 再往下走到 Reactor::Wait(-1) 会因没有待等待的 fd 而永久睡眠。
            if (failed)
                return;
            progress = progress || peer.ReadableBytes() > 0;
            if (received >= target && sent >= target)
            {
                const auto time = now();
                if (governor)
                {
                    // 调速阶段：先让 CPU 收敛进目标区间，再开始计时。
                    const uint64_t idle = governor->OnBatch();
                    if (time >= phase_end)
                    {
                        if (measuring)
                        {
                            end       = time;
                            completed = true;
                            break;
                        }
                        if (governor->converged())
                        {
                            measuring = true;
                            start     = time;
                            phase_end = time + uint64_t(seconds * 1e9);
                            measure_cpu0 = acceptance_bench::CpuTimeNs();
                            batches.Reset(seed);
                        }
                        else
                        {
                            phase_end = time + 100000000ULL;  // 未收敛，100 ms 后再查
                        }
                    }
                    acceptance_bench::SleepNs(idle);
                    next_batch();
                    continue;
                }
                if (time >= phase_end)
                {
                    if (measuring)
                    {
                        end       = time;
                        completed = true;
                        break;
                    }
                    measuring = true;
                    start     = time;
                    phase_end = time + uint64_t(seconds * 1e9);
                    batches.Reset(seed);
                }
                next_batch();
                continue;
            }
            // busy 模式纯自旋：快路径只读共享内存，不产生系统调用。
            if (busy)
                continue;
            // 环里还有没收割完的数据就别睡（TryReceiveBatch 装满数组返回时若环已空
            // 会自行声明等待，见 connection.h）。
            if (peer.ReadableBytes() > 0)
                continue;
            if (reactor.Wait(-1) != E::kOk)
            {
                fail(E::kSystem);
                return;
            }
        }
    }
};
}  // namespace

int main(int argc, char** argv)
{
    const char* path     = argc > 1 ? argv[1] : "/tmp/shm-bench.socket";
    const bool busy      = argc > 2 && std::atoi(argv[2]) == 1;
    const unsigned high  = argc > 3 ? static_cast<unsigned>(std::atoi(argv[3])) : 64;
    const double seconds = argc > 4 ? std::atof(argv[4]) : 10.0;
    const uint64_t seed  = argc > 5 ? std::strtoull(argv[5], nullptr, 10) : 1;
    const unsigned low   = argc > 6 ? static_cast<unsigned>(std::atoi(argv[6])) : 1;
    const auto raw_bytes = argc > 7 ? static_cast<uint32_t>(std::strtoul(argv[7], nullptr, 10)) : 0u;
    // CPU_LO / CPU_HI（百分比）：给出时启用闭环调速，把本进程 CPU 压进该区间后再计时。
    const bool governed = argc > 9;
    acceptance_bench::CpuGovernor governor(governed ? std::atof(argv[8]) / 100.0 : 0.0,
                                           governed ? std::atof(argv[9]) / 100.0 : 1.0);

    benchmark bench(high, seconds, seed, busy, low, raw_bytes);
    bench.governor = governed ? &governor : nullptr;
    const auto ec = bench.peer.Connect(shm::Endpoint(path));
    if (ec != E::kOk)
    {
        std::fprintf(stderr, "connect: %s\n", shm::ErrorCodeName(ec));
        return 1;
    }
    bench.peer.Attach(bench.reactor);
    // 握手由 Reactor 驱动，完成后再开始测量。
    for (int i = 0; i < 2000 && !bench.peer.HandshakeDone(); ++i)
    {
        const auto progressed = bench.peer.Progress();
        if (progressed != E::kOk && progressed != E::kNotInitialized)
        {
            std::fprintf(stderr, "handshake: %s\n", shm::ErrorCodeName(progressed));
            return 1;
        }
        (void)bench.reactor.Wait(1);
    }
    if (!bench.peer.HandshakeDone())
    {
        std::fprintf(stderr, "handshake did not complete\n");
        return 1;
    }
    if (busy)
        bench.peer.SetBusyPolling(true);
    bench.next_batch();
    bench.run();
    if (bench.failed || !bench.completed)
        return 1;
    const auto elapsed = static_cast<double>(bench.end - bench.start) / 1e9;
    const auto cpu_pct = bench.governor
                             ? static_cast<double>(acceptance_bench::CpuTimeNs() - bench.measure_cpu0) / 1e9 /
                                   elapsed * 100.0
                             : -1.0;
    std::printf("{\"rpc_s\":%.3f,\"messages\":%llu,\"seconds\":%f,\"mean_ns\":%.1f,\"p50_ns\":%llu,\"p99_ns\":%llu,"
                "\"samples\":%llu,\"batch_mean\":%f,\"cpu_pct\":%.1f,\"below_target\":%d,\"unsettled\":%d,"
                "\"period_ns\":%llu,"
                "\"prefix_count\":%llu,\"prefix_hash\":%llu,\"payload_bytes\":%u}\n",
                bench.measured / elapsed, static_cast<unsigned long long>(bench.measured), elapsed,
                bench.latency.mean(),
                static_cast<unsigned long long>(bench.latency.percentile(0.5)),
                static_cast<unsigned long long>(bench.latency.percentile(0.99)),
                static_cast<unsigned long long>(bench.latency.samples),
                bench.batch_count ? static_cast<double>(bench.batch_messages) / bench.batch_count : 0.0,
                cpu_pct, bench.governor && bench.governor->below_target() ? 1 : 0,
                bench.governor && bench.governor->unsettled() ? 1 : 0,
                static_cast<unsigned long long>(bench.governor ? bench.governor->period_ns() : 0),
                static_cast<unsigned long long>(bench.prefix_count),
                static_cast<unsigned long long>(bench.prefix_hash),
                static_cast<unsigned>(bench.payload_bytes ? bench.payload_bytes : kBenchmarkEncodedBytes));
    return 0;
}
