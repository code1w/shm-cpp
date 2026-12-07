/**
 * @file bench_socket.cpp
 * @brief Unix socket 回声 ping-pong 基准测试
 *
 * 使用 fork() + socketpair()：子进程为服务端（回声），
 * 父进程为客户端（测量 RTT）。
 *
 * 用法：./bench_socket [CLIENT_CPU] [SERVER_CPU] [MSG_SIZE [ROUNDS]]
 *   缺省跑内置的 13 档包长；指定 MSG_SIZE 时只跑这一档（ROUNDS 缺省 10000），
 *   便于与 SHM 侧按同一组包长逐档对比。
 */

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include <sys/socket.h>
#include <sched.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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
