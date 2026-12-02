/**
 * @file bench_codec.cpp
 * @brief Codec 编解码基准测试
 *
 * 测试维度：
 * 1. Encode + Decode 内存往返（纯 CPU，不涉及 ring）
 * 2. Send + FrameReader 跨进程（经 RingChannel，含通知）
 * 3. Send vs 裸 TryWrite 开销对比（量化 codec 层 overhead）
 *
 * 使用 fork() + socketpair()，写端计时，读端忙轮询消费。
 */

#include <shm_ipc/codec.hpp>
#include <shm_ipc/frame_reader.hpp>
#include <shm_ipc/ring_channel.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace {

/// 阻止编译器优化掉对 val 的读写
template <typename T>
inline void DoNotOptimize(const T& val)
{
    asm volatile("" : : "r,m"(val) : "memory");
}

using Channel = shm::DefaultRingChannel;

/// 握手失败直接退出（fork 子进程/父进程均适用）
Channel CreateChannelOrExit(int fd, shm::ChannelRole role)
{
    Channel ch;
    const shm::ErrorCode ec = Channel::CreateRingChannel(fd, role, &ch);
    if (ec != shm::ErrorCode::kOk)
    {
        std::fprintf(stderr, "CreateRingChannel failed: %s\n", shm::ErrorCodeName(ec));
        std::_Exit(1);
    }
    return ch;
}

uint64_t NowNs()
{
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

// ---------------------------------------------------------------------------
// 测试参数
// ---------------------------------------------------------------------------

struct TestCase
{
    uint32_t payload_size;  ///< payload 字节数
    int rounds;             ///< 测试轮次
};

/// 跨进程 ring 测试用例（不含大消息，受 eventfd 系统调用瓶颈限制）
constexpr std::array<TestCase, 4> kTests = {{
    {64, 500000},
    {256, 500000},
    {1024, 200000},
    {4096, 50000},
}};

/// 纯内存 Encode/Decode 测试用例（含大消息）
constexpr std::array<TestCase, 5> kMemTests = {{
    {64, 500000},
    {256, 500000},
    {1024, 200000},
    {4096, 100000},
    {65536, 20000},
}};

constexpr int kRepeat = 3;    ///< 每组重复取最小值
constexpr int kWarmup = 500;  ///< 预热轮次

// ---------------------------------------------------------------------------
// 测试 1：纯内存 Encode/Decode（不涉及 ring，单进程）
// ---------------------------------------------------------------------------

void BenchMemory()
{
    std::printf("=== Bench 1: Encode/Decode in-memory ===\n\n");
    std::printf("%12s %10s %12s %12s\n", "payload", "rounds", "Encode(ns)", "Decode(ns)");

    for (auto& tc : kMemTests)
    {
        const uint32_t frame_size = shm::kMsgHeaderSize + tc.payload_size;
        auto buf                  = std::make_unique<char[]>(frame_size);
        auto payload              = std::make_unique<char[]>(tc.payload_size);
        std::memset(payload.get(), 'P', tc.payload_size);

        // --- Encode ---
        double best_enc = 1e18;
        for (int rep = 0; rep < kRepeat; ++rep)
        {
            const uint64_t t0 = NowNs();
            for (int i = 0; i < tc.rounds; ++i)
            {
                auto n = shm::Encode(payload.get(), tc.payload_size, buf.get(), frame_size, static_cast<uint32_t>(i));
                DoNotOptimize(n);
            }
            const double avg = static_cast<double>(NowNs() - t0) / tc.rounds;
            best_enc         = std::min(best_enc, avg);
        }

        // --- Decode ---
        shm::Encode(payload.get(), tc.payload_size, buf.get(), frame_size, 0);

        double best_dec = 1e18;
        for (int rep = 0; rep < kRepeat; ++rep)
        {
            const void* out_payload = nullptr;
            uint32_t out_len        = 0;
            uint32_t out_seq        = 0;

            const uint64_t t0 = NowNs();
            for (int i = 0; i < tc.rounds; ++i)
            {
                const bool ok = shm::Decode(buf.get(), frame_size, &out_payload, &out_len, &out_seq);
                DoNotOptimize(ok);
                DoNotOptimize(out_len);
            }
            const double avg = static_cast<double>(NowNs() - t0) / tc.rounds;
            best_dec         = std::min(best_dec, avg);
        }

        std::printf("%12u %10d %12.1f %12.1f\n", tc.payload_size, tc.rounds, best_enc, best_dec);
    }
    std::printf("\n");
}

// ---------------------------------------------------------------------------
// 测试 2 & 3：跨进程 Send + FrameReader（经 ring）与裸 TryWrite 基线
// ---------------------------------------------------------------------------

/// 读端控制命令
struct ReadCmd
{
    int32_t count;     ///< 待消费帧数（0 = 退出）
    uint32_t msg_len;  ///< 0 = 用 FrameReader 拆帧, >0 = 裸 ReadExact
};

// --- 读端 ---

void RunReader(int socket_fd, int ctrl_fd)
{
    auto ch      = CreateChannelOrExit(socket_fd, shm::ChannelRole::kServer);
    auto raw_buf = std::make_unique<char[]>(Channel::kMaxWriteSize);

    shm::FrameReader<> reader;

    for (;;)
    {
        ReadCmd cmd{};
        if (::read(ctrl_fd, &cmd, sizeof(cmd)) != sizeof(cmd))
        {
            break;
        }
        if (cmd.count <= 0)
        {
            break;
        }

        if (cmd.msg_len > 0)
        {
            // 裸 ReadExact 模式
            for (int32_t i = 0; i < cmd.count; ++i)
            {
                while (ch.ReadExact(raw_buf.get(), cmd.msg_len) != 0)
                {
                    ;
                }
            }
        }
        else
        {
            // FrameReader 拆帧模式
            int32_t received     = 0;
            const void* payload  = nullptr;
            uint32_t payload_len = 0;
            while (received < cmd.count)
            {
                if (reader.TryRecv(ch, &payload, &payload_len) == 0)
                {
                    ++received;
                }
            }
        }

        char ack = 1;
        (void)::write(ctrl_fd, &ack, 1);
    }

    ::close(ctrl_fd);
    ::close(socket_fd);
    std::_Exit(0);
}

// --- 写端辅助 ---

void RequestRead(int ctrl_fd, int32_t count, uint32_t msg_len)
{
    ReadCmd cmd{count, msg_len};
    (void)::write(ctrl_fd, &cmd, sizeof(cmd));
}

void WaitReadDone(int ctrl_fd)
{
    char ack = 0;
    (void)::read(ctrl_fd, &ack, 1);
}

// --- 写端 ---

struct RingResult
{
    uint32_t payload_size;
    int rounds;
    double send_ns;  ///< Send 每次 ns
    double raw_ns;   ///< 裸 TryWrite 每次 ns（基线）
};

void RunWriter(int socket_fd, int ctrl_fd)
{
    auto ch        = CreateChannelOrExit(socket_fd, shm::ChannelRole::kClient);
    auto payload   = std::make_unique<char[]>(Channel::kMaxWriteSize);
    auto raw_frame = std::make_unique<char[]>(Channel::kMaxWriteSize);
    std::memset(payload.get(), 'W', Channel::kMaxWriteSize);
    std::memset(raw_frame.get(), 'W', Channel::kMaxWriteSize);

    std::vector<RingResult> results;

    std::fprintf(stderr, "running %zu codec ring benchmarks, %d repeats ...\n", kTests.size(), kRepeat);

    for (auto& tc : kTests)
    {
        const uint32_t frame_size = shm::kMsgHeaderSize + tc.payload_size;

        // ---- 裸 TryWrite 基线（与帧等长的裸字节，不走 codec） ----
        double best_raw = 1e18;
        for (int rep = 0; rep < kRepeat; ++rep)
        {
            // 预热
            RequestRead(ctrl_fd, kWarmup, frame_size);
            for (int i = 0; i < kWarmup; ++i)
            {
                while (ch.TryWrite(raw_frame.get(), frame_size) != 0)
                {
                    ;
                }
            }
            WaitReadDone(ctrl_fd);

            // 正式
            RequestRead(ctrl_fd, tc.rounds, frame_size);
            const uint64_t t0 = NowNs();
            for (int i = 0; i < tc.rounds; ++i)
            {
                while (ch.TryWrite(raw_frame.get(), frame_size) != 0)
                {
                    ;
                }
            }
            const uint64_t elapsed = NowNs() - t0;
            WaitReadDone(ctrl_fd);
            best_raw = std::min(best_raw, static_cast<double>(elapsed) / tc.rounds);
        }

        // ---- Send（FrameReader 拆帧） ----
        double best_send = 1e18;
        for (int rep = 0; rep < kRepeat; ++rep)
        {
            // 预热
            RequestRead(ctrl_fd, kWarmup, 0);
            for (int i = 0; i < kWarmup; ++i)
            {
                while (shm::Send(ch, payload.get(), tc.payload_size, static_cast<uint32_t>(i)) != 0)
                {
                    ;
                }
            }
            WaitReadDone(ctrl_fd);

            // 正式
            RequestRead(ctrl_fd, tc.rounds, 0);
            const uint64_t t0 = NowNs();
            for (int i = 0; i < tc.rounds; ++i)
            {
                while (shm::Send(ch, payload.get(), tc.payload_size, static_cast<uint32_t>(i)) != 0)
                {
                    ;
                }
            }
            const uint64_t elapsed = NowNs() - t0;
            WaitReadDone(ctrl_fd);
            best_send = std::min(best_send, static_cast<double>(elapsed) / tc.rounds);
        }

        results.push_back({tc.payload_size, tc.rounds, best_send, best_raw});

        std::fprintf(stderr, "  payload=%5uB  raw=%7.0f ns  Send=%7.0f ns\n", tc.payload_size, best_raw, best_send);
    }

    // 通知读端退出
    ReadCmd quit{0, 0};
    (void)::write(ctrl_fd, &quit, sizeof(quit));

    // ---- 输出报告 ----

    std::printf("=== Bench 2 & 3: Send + FrameReader cross-process vs raw TryWrite ===\n\n");

    // 表 1：绝对延迟
    std::printf("### 每次操作平均延迟\n\n");
    std::printf("%12s %10s %12s %12s %14s\n", "payload", "rounds", "raw(ns)", "Send(ns)", "overhead(ns)");

    for (auto& r : results)
    {
        std::printf("%12u %10d %12.0f %12.0f %14.0f\n", r.payload_size, r.rounds, r.raw_ns, r.send_ns,
                    r.send_ns - r.raw_ns);
    }

    // 表 2：吞吐量
    std::printf("\n### 吞吐量\n\n");
    std::printf("%12s %14s %14s\n", "payload", "raw(MB/s)", "Send(MB/s)");

    for (auto& r : results)
    {
        const uint32_t total_bytes = shm::kMsgHeaderSize + r.payload_size;
        const double raw_mbs       = static_cast<double>(total_bytes) / r.raw_ns * 1e9 / (1024.0 * 1024.0);
        const double send_mbs      = static_cast<double>(total_bytes) / r.send_ns * 1e9 / (1024.0 * 1024.0);
        std::printf("%12u %14.0f %14.0f\n", r.payload_size, raw_mbs, send_mbs);
    }

    // 表 3：codec 开销占比
    std::printf("\n### Codec 开销占比（Send vs 裸 TryWrite）\n\n");
    std::printf("%12s %14s %14s %14s\n", "payload", "raw(ns)", "Send(ns)", "overhead%%");

    for (auto& r : results)
    {
        const double pct = (r.send_ns - r.raw_ns) / r.raw_ns * 100.0;
        std::printf("%12u %14.0f %14.0f %13.1f%%\n", r.payload_size, r.raw_ns, r.send_ns, pct);
    }

    std::printf("\n");

    ::close(ctrl_fd);
    ::close(socket_fd);
}

}  // anonymous namespace

int main()
{
    // 先跑纯内存测试（单进程）
    BenchMemory();

    // 再跑跨进程 ring 测试
    int sv[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
    {
        std::perror("socketpair");
        return 1;
    }

    int ctrl[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, ctrl) < 0)
    {
        std::perror("socketpair(ctrl)");
        return 1;
    }

    const pid_t pid = ::fork();
    if (pid < 0)
    {
        std::perror("fork");
        return 1;
    }

    if (pid == 0)
    {
        ::close(sv[0]);
        ::close(ctrl[0]);
        RunReader(sv[1], ctrl[1]);
    }
    else
    {
        ::close(sv[1]);
        ::close(ctrl[1]);
        RunWriter(sv[0], ctrl[0]);
        ::waitpid(pid, nullptr, 0);
    }

    return 0;
}
