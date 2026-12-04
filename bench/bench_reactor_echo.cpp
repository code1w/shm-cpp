// readiness 模型的 1KiB 随机 batch 回显基准（客户端）。
//
// 用法：./bench_reactor_echo PATH BUSY BATCH_MAX SECONDS SEED [BATCH_MIN]
//   BUSY=1 时客户端持续轮询，不进入 poll 等待。
//
// 与被替换的 bench_async_echo 同负载、同口径：1KiB 消息、随机 batch、
// 每条消息记录发出到收到自身回声的时间，输出同一份 JSON 字段。
#include <shm_ipc/connection.hpp>
#include <shm_ipc/reactor.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "controlled_message.hpp"
#include "random_batch.hpp"

using E = shm::ErrorCode;

namespace {
uint64_t now() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
bool sample(uint64_t sequence) noexcept
{
    uint64_t x = sequence + 0x9e3779b97f4a7c15ULL;
    x          = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x          = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return (x ^ (x >> 31)) % 64 == 0;
}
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

struct benchmark
{
    shm::Reactor reactor;
    shm::Connection peer;
    BenchmarkMessage outgoing{}, incoming{};
    acceptance_bench::RandomBatch batches;
    std::array<uint64_t, 256> timestamps{};
    std::array<shm::MessageView, 256> views{};  // 复用，避免每次收割都初始化
    histogram latency;
    uint64_t sent = 0, received = 0, target = 0, measured = 0, start = 0, end = 0, phase_end = 0;
    uint64_t batch_count = 0, batch_messages = 0, prefix_count = 0, prefix_hash = 14695981039346656037ULL;
    uint64_t seed;
    double seconds;
    bool busy = false, measuring = false, completed = false, failed = false;
    benchmark(unsigned high, double duration, uint64_t initial_seed, bool spin, unsigned low = 1) noexcept
        : batches(low, high, initial_seed), seed(initial_seed), seconds(duration), busy(spin)
    {
        std::memset(outgoing.payload, 42, sizeof(outgoing.payload));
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
            outgoing.sequence = sent;
            if (measuring && sample(sent))
                timestamps[sent % timestamps.size()] = now();
            const auto ec = peer.TrySend(outgoing);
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
    void receive() noexcept
    {
        std::size_t count = 0;
        const auto ec     = peer.TryReceiveBatch(views.data(), views.size(), &count);
        if (ec != E::kOk && ec != E::kWouldBlock)
        {
            fail(ec);
            return;
        }
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto arrival = now();
            BenchmarkMessage message;
            if (shm::PodMessageCodec<BenchmarkMessage>{}.Decode(views[i].bytes, message) != E::kOk)
            {
                fail(E::kProtocol);
                return;
            }
            if (message.sequence != received)
            {
                fail(E::kProtocol);
                return;
            }
            if (measuring)
            {
                ++measured;
                if (sample(received))
                    latency.add(arrival - timestamps[received % timestamps.size()]);
            }
            ++received;
        }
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
                progress = progress || sent == target;
            }
            receive();
            progress = progress || peer.ReadableBytes() > 0;
            if (received >= target && sent >= target)
            {
                const auto time = now();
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

    benchmark bench(high, seconds, seed, busy, low);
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
    std::printf("{\"rpc_s\":%.3f,\"messages\":%llu,\"seconds\":%f,\"p50_ns\":%llu,\"p99_ns\":%llu,\"samples\":%llu,"
                "\"batch_mean\":%f,\"prefix_count\":%llu,\"prefix_hash\":%llu}\n",
                bench.measured / elapsed, static_cast<unsigned long long>(bench.measured), elapsed,
                static_cast<unsigned long long>(bench.latency.percentile(0.5)),
                static_cast<unsigned long long>(bench.latency.percentile(0.99)),
                static_cast<unsigned long long>(bench.latency.samples),
                bench.batch_count ? static_cast<double>(bench.batch_messages) / bench.batch_count : 0.0,
                static_cast<unsigned long long>(bench.prefix_count),
                static_cast<unsigned long long>(bench.prefix_hash));
    return 0;
}
