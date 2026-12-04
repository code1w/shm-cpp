#include <shm_ipc/async.hpp>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include "random_batch.hpp"
#include "controlled_message.hpp"

using bench_context    = shm::IoContext;
using bench_connection = shm::Connection;
using bench_timer      = shm::SteadyTimer;
using bench_endpoint   = shm::Endpoint;
using E                = shm::ErrorCode;
static uint64_t now() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
static bool sample(uint64_t sequence) noexcept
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
    bench_connection peer;
    bench_timer watchdog;
    BenchmarkMessage outgoing{}, incoming{};
    acceptance_bench::RandomBatch batches;
    std::array<uint64_t, 256> timestamps{};
    histogram latency;
    uint64_t sent = 0, received = 0, target = 0, measured = 0, start = 0, end = 0, phase_end = 0;
    uint64_t batch_count = 0, batch_messages = 0, prefix_count = 0, prefix_hash = 14695981039346656037ULL;
    uint64_t seed;
    double seconds;
    bool measuring = false, sending = false, completed = false, failed = false;
    benchmark(bench_context& context, unsigned high, double duration, uint64_t initial_seed, unsigned low = 1) noexcept
        : peer(context), watchdog(context), batches(low, high, initial_seed), seed(initial_seed), seconds(duration)
    {
        const auto ec = initialize_message(outgoing);
        if (ec != E::kOk)
            fail(ec);
    }
    void fail(E ec) noexcept
    {
        std::fprintf(stderr, "benchmark: %s\n", shm::ErrorCodeName(ec));
        failed = true;
        peer.Close();
        watchdog.Cancel();
    }
    void begin() noexcept
    {
        phase_end = now() + 1000000000ULL;
        watchdog.ExpiresAfter(std::chrono::duration<double>(seconds + 15));
        const auto ec = watchdog.AsyncWait([this](E result) noexcept {
            if (result == E::kOk)
                fail(E::kTimeout);
        });
        if (ec != E::kOk)
        {
            fail(ec);
            return;
        }
        receive();
        if (!failed)
            next_batch();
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
        send();
    }
    void send() noexcept
    {
        while (sent < target)
        {
            set_sequence(outgoing, sent);
            if (measuring && sample(sent))
                timestamps[sent % timestamps.size()] = now();
            const auto immediate = peer.TrySendMessage(BenchmarkCodec{}, outgoing);
            if (immediate == E::kOk)
            {
                ++sent;
                continue;
            }
            if (immediate != E::kWouldBlock)
            {
                fail(immediate);
                return;
            }
            break;
        }
        if (sent == target)
        {
            finish_batch();
            return;
        }
        set_sequence(outgoing, sent);
        if (measuring && sample(sent))
            timestamps[sent % timestamps.size()] = now();
        sending       = true;
        const auto ec = peer.AsyncSendMessage(BenchmarkCodec{}, outgoing, [this](E result, std::size_t) noexcept {
            sending = false;
            if (result != E::kOk)
            {
                fail(result);
                return;
            }
            if (sent < target)
                send();
            else
                finish_batch();
        });
        if (ec != E::kOk)
        {
            fail(ec);
            return;
        }
        ++sent;
    }
    void receive() noexcept
    {
        const auto ec = peer.StartReceive(BenchmarkCodec{}, incoming,
                                          [this](E result, const BenchmarkMessage& message) noexcept -> E {
                                              const auto arrival = now();
                                              if (failed || (completed && result == E::kCancelled))
                                                  return E::kOk;
                                              if (result != E::kOk)
                                              {
                                                  fail(result);
                                                  return E::kOk;
                                              }
                                              if (get_sequence(message) != received)
                                              {
                                                  fail(E::kProtocol);
                                                  return E::kProtocol;
                                              }
                                              if (sample(received) && !matching_payload(message, outgoing))
                                              {
                                                  fail(E::kProtocol);
                                                  return E::kProtocol;
                                              }
                                              if (measuring)
                                              {
                                                  ++measured;
                                                  if (sample(received))
                                                      latency.add(arrival - timestamps[received % timestamps.size()]);
                                              }
                                              ++received;
                                              if (received == target)
                                                  finish_batch();
                                              return E::kOk;
                                          });
        if (ec != E::kOk)
            fail(ec);
    }
    void finish_batch() noexcept
    {
        if (failed || sending || received != target || sent != target)
            return;
        const auto time = now();
        if (time >= phase_end)
        {
            if (measuring)
            {
                end       = time;
                completed = true;
                peer.Close();
                watchdog.Cancel();
                return;
            }
            measuring = true;
            start     = time;
            phase_end = time + uint64_t(seconds * 1e9);
            batches.Reset(seed);
        }
        next_batch();
    }
};

int main(int argc, char** argv)
{
    if (argc != 6 && argc != 7)
    {
        std::fprintf(stderr, "usage: bench_async_echo PATH BUSY BATCH_MAX SECONDS SEED [BATCH_MIN]\n");
        return 2;
    }
    const int high       = std::atoi(argv[3]);
    const double seconds = std::atof(argv[4]);
    const int low        = argc == 7 ? std::atoi(argv[6]) : 1;
    // 超过环容量的 batch 由背压分多次 flush；上限只用于拦截明显错误的输入
    if (low < 1 || low > high || high < 1 || high > (1 << 20) || !std::isfinite(seconds) || seconds <= 0)
        return 2;
    bench_context context;
    if (context.SetBusyPolling(std::atoi(argv[2]) != 0) != E::kOk)
        return 2;
    benchmark bench(context, high, seconds, std::strtoull(argv[5], nullptr, 10), low);
    if (bench.failed)
        return 1;
    const auto ec = bench.peer.AsyncConnect(bench_endpoint(argv[1]), [&](E result) noexcept {
        if (result == E::kOk)
            bench.begin();
        else
            bench.fail(result);
    });
    if (ec != E::kOk)
    {
        bench.fail(ec);
        return 1;
    }
    if (context.Run() != E::kOk || bench.failed || !bench.completed || bench.measured != bench.batch_messages)
        return 1;
    const double elapsed = double(bench.end - bench.start) / 1e9;
    std::printf(
        "{\"rpc_s\":%.3f,\"messages\":%llu,\"seconds\":%.9f,\"p50_ns\":%llu,\"p99_ns\":%llu,\"samples\":%llu,\"batch_mean\":%.6f,\"prefix_count\":%llu,\"prefix_hash\":%llu}\n",
        bench.measured / elapsed, (unsigned long long)bench.measured, elapsed,
        (unsigned long long)bench.latency.percentile(.5), (unsigned long long)bench.latency.percentile(.99),
        (unsigned long long)bench.latency.samples, double(bench.batch_messages) / bench.batch_count,
        (unsigned long long)bench.prefix_count, (unsigned long long)bench.prefix_hash);
}
