/**
 * @file bench_socket.cpp
 * @brief Unix socket 回声基准测试
 *
 * 使用 fork() + socketpair()：子进程为服务端（回声），
 * 父进程为客户端（测量 RTT）。
 *
 * 两种用法：
 *   ./bench_socket [CLIENT_CPU] [SERVER_CPU] [MSG_SIZE [ROUNDS]]
 *     串行 ping-pong（一次一条、等回声再发下一条），与历史数据同口径。
 *     缺省跑内置的 13 档包长；指定 MSG_SIZE 时只跑这一档。
 *   ./bench_socket CLIENT_CPU SERVER_CPU MSG_SIZE BATCH SECONDS CPU_LO CPU_HI
 *     批量 + CPU 闭环调速：每轮往返发 BATCH 条独立帧、等服务端逐帧回声齐再发下一批，
 *     并自动调节发送节奏把本进程 CPU 压进 [CPU_LO, CPU_HI]% 后再开始计时。
 *     与 bench_reactor_echo 的批量模式同口径，输出同一组 JSON 字段。
 */

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <poll.h>
#include <vector>

#include <sys/socket.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bench_util.h"

namespace {

/**
 * @brief 将当前进程绑定到指定 CPU（与 SHM 基准的 taskset 绑核方式对等）
 * @param cpu  CPU 编号；失败时打印 errno 并以退出码 1 结束进程
 */
void PinToCpu(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (::sched_setaffinity(0, sizeof(set), &set) != 0)
    {
        std::perror("sched_setaffinity");
        std::_Exit(1);
    }
}

/**
 * @brief 完整写入 len 字节，处理短写
 * @param fd  目标文件描述符
 * @param buf 数据缓冲区
 * @param len 写入字节数
 */
void WriteAll(int fd, const void* buf, std::size_t len)
{
    auto* p = static_cast<const char*>(buf);
    while (len > 0)
    {
        auto n = ::write(fd, p, len);
        if (n <= 0)
        {
            std::_Exit(1);
        }
        p += n;
        len -= static_cast<std::size_t>(n);
    }
}

/**
 * @brief 完整读取 len 字节，处理短读
 * @param fd  源文件描述符
 * @param buf 输出缓冲区
 * @param len 读取字节数
 */
void ReadAll(int fd, void* buf, std::size_t len)
{
    auto* p = static_cast<char*>(buf);
    while (len > 0)
    {
        auto n = ::read(fd, p, len);
        if (n <= 0)
        {
            std::_Exit(1);
        }
        p += n;
        len -= static_cast<std::size_t>(n);
    }
}

/** @brief 返回单调时钟的纳秒时间戳 */
uint64_t NowNs()
{
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

/** @brief 单个测试用例 */
struct TestCase
{
    std::size_t msg_size;  ///< 消息大小（字节）
    int rounds;            ///< 测试轮次
};

constexpr std::array<TestCase, 13> kTests = {{
    {64, 100000},
    {128, 100000},
    {256, 100000},
    {512, 75000},
    {1024, 50000},
    {2048, 50000},
    {4096, 50000},
    {8192, 20000},
    {16384, 20000},
    {32768, 10000},
    {65536, 10000},
    {262144, 7000},
    {524288, 5000},
}};

constexpr int kWarmup = 1000;  ///< 预热轮次

/**
 * @brief 批量模式的服务端：逐帧回显（读一帧、写一帧，不合并），收到 EOF 结束
 *
 * 逐帧回显是本基准的关键口径：客户端一批发来的 b 条帧必须以 b 条独立回声返回，
 * 否则测的是"一次大块读写"而不是批量语义。
 * @param fd        socket 文件描述符
 * @param msg_size  单帧字节数
 * @param seconds   客户端测量阶段时长；服务端按同样长度的尾部窗口统计 CPU，
 *                  与客户端的测量阶段对齐（整段平均会被调速阶段拉偏）
 */
void RunServerBatch(int fd, std::size_t msg_size, double seconds)
{
    auto buf            = std::make_unique<char[]>(msg_size);
    const uint64_t wall0 = acceptance_bench::NowNs();
    uint64_t frames      = 0;
    // 每 100 ms 记一个 (墙钟, CPU) 快照，用于取尾部窗口；128 个足够 12.8 s。
    std::array<std::pair<uint64_t, uint64_t>, 128> snaps{};
    std::size_t snap_count = 0, snap_next = 0;
    uint64_t next_snap = wall0 + 100000000ULL;
    for (;;)
    {
        std::size_t got = 0;
        while (got < msg_size)
        {
            const auto n = ::read(fd, buf.get() + got, msg_size - got);
            if (n == 0)  // 客户端关闭：输出自身 CPU 后退出
            {
                const auto wall_now = acceptance_bench::NowNs();
                const auto cpu_now  = acceptance_bench::CpuTimeNs();
                // 找最接近"seconds 之前"的快照，算尾部窗口的利用率
                uint64_t from_wall = wall0, from_cpu = 0;
                const auto want = wall_now > static_cast<uint64_t>(seconds * 1e9)
                                      ? wall_now - static_cast<uint64_t>(seconds * 1e9)
                                      : wall0;
                for (std::size_t i = 0; i < snap_count; ++i)
                {
                    const auto& s = snaps[i];
                    if (s.first <= want && s.first >= from_wall)
                    {
                        from_wall = s.first;
                        from_cpu  = s.second;
                    }
                }
                const double window = static_cast<double>(wall_now - from_wall) / 1e9;
                std::printf("{\"role\":\"server\",\"frames\":%llu,\"seconds\":%.3f,\"cpu_pct\":%.1f}\n",
                            static_cast<unsigned long long>(frames), window,
                            window > 0.0 ? static_cast<double>(cpu_now - from_cpu) / 1e9 / window * 100.0 : 0.0);
                std::fflush(stdout);
                ::close(fd);
                std::_Exit(0);
            }
            if (n < 0)
            {
                if (errno == EINTR)
                    continue;
                std::_Exit(1);
            }
            got += static_cast<std::size_t>(n);
        }
        WriteAll(fd, buf.get(), msg_size);
        ++frames;
        const auto wall = acceptance_bench::NowNs();
        if (wall >= next_snap)
        {
            snaps[snap_next] = {wall, acceptance_bench::CpuTimeNs()};
            snap_next        = (snap_next + 1) % snaps.size();
            if (snap_count < snaps.size())
                ++snap_count;
            next_snap = wall + 100000000ULL;
        }
    }
}

/**
 * @brief 批量模式的客户端：每轮发 batch 条独立帧，等服务端逐帧回声齐再发下一批
 *
 * 两个方向都用非阻塞 + poll 交错推进。本机内核把 socket 缓冲区硬封在约 208 KiB
 * （SO_SNDBUF 设不上去），batch × msg_size 很容易超过它；若"先写满整批再开始读"，
 * 客户端会因服务端回声填满本端接收队列而卡在 write 上，同时服务端也卡在 write 上。
 * @param fd        socket 文件描述符
 * @param msg_size  单帧字节数
 * @param batch     每轮往返的帧数
 * @param seconds   测量阶段时长
 * @param cpu_lo    目标 CPU 利用率下限（0–1）
 * @param cpu_hi    目标 CPU 利用率上限（0–1）
 */
void RunClientBatch(int fd, std::size_t msg_size, int batch, double seconds, double cpu_lo, double cpu_hi)
{
    auto send_buf = std::make_unique<char[]>(msg_size);
    auto recv_buf = std::make_unique<char[]>(msg_size);
    std::memset(send_buf.get(), 'A', msg_size);
    auto timestamps = std::make_unique<uint64_t[]>(static_cast<std::size_t>(batch));
    const auto count = static_cast<std::size_t>(batch);

    if (::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK) < 0)
    {
        std::perror("fcntl");
        std::_Exit(1);
    }

    acceptance_bench::CpuGovernor governor(cpu_lo, cpu_hi);
    acceptance_bench::histogram latency;
    uint64_t frames = 0;

    // 一轮批量往返：发 batch 帧、收 batch 条回声。
    const auto round_trip = [&](bool measuring) {
        std::size_t sent = 0, received = 0, send_fill = 0, recv_fill = 0;
        const uint64_t base = frames;  // 全局帧序号基准，抽样与 SHM 侧同口径
        while (received < count)
        {
            pollfd p{fd, static_cast<short>(POLLIN | (sent < count ? POLLOUT : 0)), 0};
            if (::poll(&p, 1, -1) < 0)
            {
                if (errno == EINTR)
                    continue;
                std::_Exit(1);
            }
            if (p.revents & (POLLERR | POLLNVAL))
                std::_Exit(1);
            if ((p.revents & POLLOUT) && sent < count)
            {
                const auto n = ::send(fd, send_buf.get() + send_fill, msg_size - send_fill, 0);
                if (n < 0)
                {
                    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                        std::_Exit(1);
                }
                else
                {
                    send_fill += static_cast<std::size_t>(n);
                    if (send_fill == msg_size)
                    {
                        send_fill = 0;
                        if (measuring && acceptance_bench::Sampled(base + sent))
                            timestamps[sent] = acceptance_bench::NowNs();
                        ++sent;
                    }
                }
            }
            if (p.revents & POLLIN)
            {
                for (;;)
                {
                    const auto n = ::recv(fd, recv_buf.get() + recv_fill, msg_size - recv_fill, 0);
                    if (n == 0)
                        std::_Exit(1);  // 对端提前关闭
                    if (n < 0)
                    {
                        if (errno == EINTR)
                            continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK)
                            break;
                        std::_Exit(1);
                    }
                    recv_fill += static_cast<std::size_t>(n);
                    if (recv_fill == msg_size)
                    {
                        recv_fill = 0;
                        const auto arrival = acceptance_bench::NowNs();
                        if (measuring && acceptance_bench::Sampled(base + received))
                            latency.add(arrival - timestamps[received]);
                        ++received;
                        if (received == count)
                            break;
                    }
                }
            }
        }
    };

    // 调速阶段：先让 CPU 收敛进目标区间，再开始计时。
    bool measuring    = false;
    uint64_t deadline = acceptance_bench::NowNs() + 1000000000ULL;  // 至少预热 1 s
    uint64_t start = 0, end = 0, cpu0 = 0;
    for (;;)
    {
        round_trip(measuring);
        const uint64_t idle = governor.OnBatch();
        const uint64_t now  = acceptance_bench::NowNs();
        if (measuring)
            frames += static_cast<uint64_t>(batch);
        if (now >= deadline)
        {
            if (measuring)
            {
                end = now;
                break;
            }
            if (governor.converged())
            {
                measuring = true;
                start     = now;
                cpu0      = acceptance_bench::CpuTimeNs();
                deadline  = now + static_cast<uint64_t>(seconds * 1e9);
            }
            else
            {
                deadline = now + 100000000ULL;  // 未收敛，100 ms 后再查
            }
        }
        acceptance_bench::SleepNs(idle);
    }

    const auto elapsed = static_cast<double>(end - start) / 1e9;
    const auto cpu_pct = static_cast<double>(acceptance_bench::CpuTimeNs() - cpu0) / 1e9 / elapsed * 100.0;
    std::printf("{\"role\":\"client\",\"rpc_s\":%.3f,\"messages\":%llu,\"seconds\":%f,\"mean_ns\":%.1f,"
                "\"p50_ns\":%llu,\"p99_ns\":%llu,\"samples\":%llu,\"batch\":%d,\"cpu_pct\":%.1f,"
                "\"below_target\":%d,\"unsettled\":%d,\"period_ns\":%llu,\"payload_bytes\":%zu}\n",
                frames / elapsed, static_cast<unsigned long long>(frames), elapsed, latency.mean(),
                static_cast<unsigned long long>(latency.percentile(0.5)),
                static_cast<unsigned long long>(latency.percentile(0.99)),
                static_cast<unsigned long long>(latency.samples), batch, cpu_pct,
                governor.below_target() ? 1 : 0, governor.unsettled() ? 1 : 0,
                static_cast<unsigned long long>(governor.period_ns()), msg_size);
    ::close(fd);  // 关闭后服务端读到 EOF，输出它自己的 CPU
}

/**
 * @brief 服务端运行逻辑：接收后原样回写
 * @param fd           socket 文件描述符
 * @param single_size  非 0 时只跑这一档包长
 * @param single_rounds 单档模式的轮次
 */
void RunServer(int fd, std::size_t single_size, int single_rounds)
{
    auto buf = std::make_unique<char[]>(single_size > 524288 ? single_size : 524288);

    const std::size_t count = single_size ? 1 : kTests.size();
    for (std::size_t t = 0; t < count; ++t)
    {
        const TestCase tc = single_size ? TestCase{single_size, single_rounds} : kTests[t];
        const int total   = kWarmup + tc.rounds;
        for (int i = 0; i < total; ++i)
        {
            ReadAll(fd, buf.get(), tc.msg_size);
            WriteAll(fd, buf.get(), tc.msg_size);
        }
    }
    ::close(fd);
    std::_Exit(0);
}

/**
 * @brief 客户端运行逻辑：发送消息并等待回声，统计 RTT
 * @param fd           socket 文件描述符
 * @param single_size  非 0 时只跑这一档包长
 * @param single_rounds 单档模式的轮次
 */
void RunClient(int fd, std::size_t single_size, int single_rounds)
{
    const std::size_t buffer_size = single_size > 524288 ? single_size : 524288;
    auto send_buf                  = std::make_unique<char[]>(buffer_size);
    auto recv_buf                  = std::make_unique<char[]>(buffer_size);
    std::memset(send_buf.get(), 'A', buffer_size);

    std::printf("=== Unix Socket Echo Benchmark ===\n");
    std::printf("%10s %10s %12s %14s %16s\n", "msg_size", "rounds", "total_us", "avg_rtt_ns", "throughput_MB/s");

    const std::size_t count = single_size ? 1 : kTests.size();
    for (std::size_t t = 0; t < count; ++t)
    {
        const TestCase tc = single_size ? TestCase{single_size, single_rounds} : kTests[t];
        // 预热
        for (int i = 0; i < kWarmup; ++i)
        {
            WriteAll(fd, send_buf.get(), tc.msg_size);
            ReadAll(fd, recv_buf.get(), tc.msg_size);
        }

        // 正式测试
        const uint64_t t0 = NowNs();
        for (int i = 0; i < tc.rounds; ++i)
        {
            WriteAll(fd, send_buf.get(), tc.msg_size);
            ReadAll(fd, recv_buf.get(), tc.msg_size);
        }
        const uint64_t elapsed_ns = NowNs() - t0;

        const double total_us   = static_cast<double>(elapsed_ns) / 1000.0;
        const double avg_rtt_ns = static_cast<double>(elapsed_ns) / tc.rounds;
        // 每轮传输 msg_size * 2（发送 + 回声）
        const double throughput = static_cast<double>(tc.msg_size) * 2.0 * tc.rounds /
                                  (static_cast<double>(elapsed_ns) / 1e9) / (1024.0 * 1024.0);

        std::printf("%10zu %10d %12.0f %14.0f %16.2f\n", tc.msg_size, tc.rounds, total_us, avg_rtt_ns, throughput);
    }

    ::close(fd);
}

}  // anonymous namespace

int main(int argc, char** argv)
{
    // 批量 + 调速模式：CLIENT_CPU SERVER_CPU MSG_SIZE BATCH SECONDS CPU_LO CPU_HI
    if (argc >= 8)
    {
        const int client_cpu = std::atoi(argv[1]);
        const int server_cpu = std::atoi(argv[2]);
        const auto msg_size  = std::strtoull(argv[3], nullptr, 10);
        const int batch      = std::atoi(argv[4]);
        const auto seconds   = std::atof(argv[5]);
        const auto cpu_lo    = std::atof(argv[6]) / 100.0;
        const auto cpu_hi    = std::atof(argv[7]) / 100.0;
        if (!msg_size || batch < 1 || seconds <= 0.0 || cpu_lo <= 0.0 || cpu_hi <= cpu_lo)
        {
            std::fprintf(stderr, "usage: %s CLIENT_CPU SERVER_CPU MSG_SIZE BATCH SECONDS CPU_LO CPU_HI\n", argv[0]);
            return 1;
        }

        int sv[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
        {
            std::perror("socketpair");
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
            PinToCpu(server_cpu);
            RunServerBatch(sv[1], msg_size, seconds);
        }
        ::close(sv[1]);
        PinToCpu(client_cpu);
        RunClientBatch(sv[0], msg_size, batch, seconds, cpu_lo, cpu_hi);
        ::waitpid(pid, nullptr, 0);
        return 0;
    }

    // 可选参数：bench_socket [CLIENT_CPU] [SERVER_CPU] [MSG_SIZE [ROUNDS]]，CPU 缺省不绑核
    const int client_cpu   = argc > 1 ? std::atoi(argv[1]) : -1;
    const int server_cpu   = argc > 2 ? std::atoi(argv[2]) : -1;
    const auto single_size = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 0;
    const int single_rounds = argc > 4 ? std::atoi(argv[4]) : 10000;

    int sv[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
    {
        std::perror("socketpair");
        return 1;
    }

    // 为较大消息扩大 socket 缓冲区
    int buf_size = 1024 * 1024;
    ::setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &buf_size, sizeof(buf_size));
    ::setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &buf_size, sizeof(buf_size));
    ::setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &buf_size, sizeof(buf_size));
    ::setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &buf_size, sizeof(buf_size));

    const pid_t pid = ::fork();
    if (pid < 0)
    {
        std::perror("fork");
        return 1;
    }

    if (pid == 0)
    {
        // 子进程 = 服务端
        ::close(sv[0]);
        if (server_cpu >= 0)
        {
            PinToCpu(server_cpu);
        }
        RunServer(sv[1], single_size, single_rounds);
    }
    else
    {
        // 父进程 = 客户端
        ::close(sv[1]);
        if (client_cpu >= 0)
        {
            PinToCpu(client_cpu);
        }
        RunClient(sv[0], single_size, single_rounds);
        ::waitpid(pid, nullptr, 0);
    }

    return 0;
}
