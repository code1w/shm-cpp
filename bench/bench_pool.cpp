/**
 * @file bench_pool.cpp
 * @brief 发送端「业务线程 → 无锁队列 → IO 线程 → Connection」的单向吞吐基准
 *
 * 这是两个真实进程之间的一条正式链路：
 *   - 接收进程（fork 出的子进程）用 Acceptor 监听一个 Unix socket 路径；
 *   - 发送进程（父进程）用 Connection::Connect 建立 1 或 2 条连接；
 *   - 两端都由 Reactor 驱动 Progress() 完成握手，经 SCM_RIGHTS 交换 memfd 与
 *     通知 eventfd，共享内存环由握手准备（与 src/reactor_echo_* 相同）；
 *   - 握手完成后发送端不再使用 Reactor：它只发送，而环协议没有“写空间就绪”
 *     通知，环满时 IO 线程只能重试 TrySendMessages；
 *   - 接收端每条连接的 IO 线程独占一个 Reactor，用 TryReceiveBatch 收割，环空时在
 *     Reactor::Wait 上睡眠，由对端发布消息时写通知 eventfd 唤醒，全程不开启
 *     busy 轮询。
 *
 * 只测发送单侧，四种发送路径（mode）：
 *   - 0 拷贝路径：业务线程为每条消息分配一个 Item（内含 payload 缓冲区），
 *     以 unique_ptr<Item> 入队；IO 线程批量出队后用 TrySendMessages 发送
 *     （真实帧头 + 发布 + 通知路径），Item 在消息写进环后析构释放缓冲区。
 *     ConcurrentQueue 本身无界，用全局在途消息数上限做背压。
 *   - 1 零拷贝队列：业务线程只创建携带逻辑字段的 Item（不填充 payload）并入队；
 *     IO 线程批量出队后逐条 ReserveSend，调用 Item::SerializeTo 直接把消息写进
 *     环内预留空间，再 CommitSendDeferred()，整批写完后 NotifyPeer() 统一唤醒一次。
 *     业务线程不写环，环操作、序列化与通知全部由 IO 线程承担。
 *     mode=1 且 IO 线程数=2 时，业务线程仍只有一个，但会建立 2 条连接，
 *     每个 IO 线程独占一条连接及其 4 MiB 写环；接收端同样每个连接一个 IO 线程。
 *     该模式用于验证“每核一条环”能否绕开单环 TLB 上限、按核扩展写带宽。
 *   - 2 Socket 逐条写：与 mode=1 共用业务线程、无锁队列和随机包长，数据面改为
 *     Unix socket；IO 线程把每条消息序列化到暂存缓冲区后调用一次 write()。
 *   - 3 Socket 批量写：与 mode=2 相同，但整批消息拼进一个暂存缓冲区后调用一次
 *     write()，用于对比“每条一次系统调用”与“每批一次系统调用”。
 *     mode=2/3 只支持 1 个 IO 线程和 1 条连接，接收端用 poll + 流式解析校验帧。
 * 接收端是正式但轻量的 sink：IO 线程在自己的 Reactor 上
 * eventfd 驱动地调用 Connection::TryReceiveBatch 收割，校验帧长与序号后丢弃，
 * 不参与计时；payload 不在返回后读取（原因见接收端注释）。
 *
 * 说明：备忘要求 SHM 基准一律 busy 轮询；本文件按需求改为接收端 eventfd
 * 模式（IO 线程 Reactor::Wait），因此吞吐与 busy 模式的历史数据不可直接比较。
 *
 * 用法：./bench_pool <写侧业务线程，固定1> <IO线程：1或2，mode=1> <包长> <batch> <秒>
 *                 <写业务基核> <写IO基核> <读IO基核> [核间距，忽略] [写侧业务耗时ns] [socket路径]
 *                 [业务线程CPU%目标，0=全速不限] [mode：0=拷贝 1=零拷贝队列 2=Socket逐条 3=Socket批量]
 *                 [随机包长范围 min-max，如 256-262144；给出时忽略第 3 个固定包长]
 *   固定 1 个业务线程；mode=1 时 IO 线程可 1 或 2，每个 IO 线程独占一条连接
 *   和一条 4 MiB 写环。包长是 payload 字节数，
 *   Connection 会另加 8 字节帧头；包长因此不能超过环的单次写入上限减 8。
 *   给定随机包长范围时，业务线程在范围内均匀随机生成每条消息的包长（固定种子，
 *   可复现），吞吐与流量按实际发送的字节数统计，而不是按条数乘固定包长估算。
 *   计时前有 200ms 预热；输出中的“接收端累计接收”包含预热与收尾阶段。
 *   计时窗口内同时统计发送端写通知 eventfd 的次数（/proc/self/io 的 syscw
 *   增量，窗口内发送端只有这一种 write 系统调用）与接收端被唤醒的次数。
 */

#include <shm_ipc/acceptor.h>
#include <shm_ipc/connection.h>
#include <shm_ipc/reactor.h>

#include <array>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <thread>
#include <vector>

#include <sched.h>
#include <csignal>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bench_util.h"
#include "concurrentqueue.h"

namespace {

using shm::Connection;
using shm::ErrorCode;
using shm::MessageView;

/// @brief 业务消息的 payload 头：发送端写进消息，作为真实消息内容的一部分
struct PayloadHeader
{
    uint64_t magic;
    uint64_t seq;
};
constexpr uint64_t kMagic         = 0x73686d706f6f6c31ULL;  // "shmpool1"
constexpr std::size_t kHeaderSize = sizeof(PayloadHeader);
constexpr uint64_t kRandomPayloadSeed = 0x9E3779B97F4A7C15ULL;  // 随机包长的固定种子

void FillPayload(char* dst, uint64_t seq, uint32_t len);

/// @brief 队列里传递的消息：零拷贝路径只带逻辑字段，由 SerializeTo 直接写环；
///        拷贝路径额外带 payload 缓冲区
struct Item
{
    /// @brief 零拷贝序列化：把消息直接写进指定的目标内存（环内预留空间）
    void SerializeTo(char* dst) const
    {
        FillPayload(dst, seq, len);
    }

    std::unique_ptr<char[]> data;  ///< 仅拷贝路径使用：业务线程已填充的 payload
    uint64_t seq                 = 0;  ///< 业务序号
    uint32_t len                 = 0;  ///< payload 字节数
};

/// @brief 接收端通过 ctrl socketpair 上报的结果
struct Report
{
    uint64_t received;
    uint64_t received_counted;  ///< 计时窗口内接收的消息数
    uint64_t wakeups;           ///< 计时窗口内 Reactor::Wait 被通知唤醒的次数
    uint32_t errors;
    uint32_t pad;
    double io_cpu_pct;   ///< 接收 IO 线程 0 的 CPU
    double io_cpu_pct2;  ///< 接收 IO 线程 1 的 CPU（单连接时为 0）
};

volatile uint64_t g_spin = 0;  ///< 空转计数器，防止耗时循环被优化掉

/// @brief 读取本进程累计 write 系统调用数（/proc/self/io 的 syscw）
///
/// 发送端在计时窗口内只有通知 eventfd 的 write 这一种写系统调用，因此 syscw
/// 增量就是"唤醒对端的次数"。socketpair 上的控制命令写入不计入窗口。
uint64_t ReadWriteSyscalls()
{
    std::FILE* file = std::fopen("/proc/self/io", "r");
    if (!file)
        return 0;
    char line[128];
    uint64_t value = 0;
    while (std::fgets(line, sizeof(line), file))
    {
        unsigned long long parsed = 0;
        if (std::sscanf(line, "syscw: %llu", &parsed) == 1)
        {
            value = parsed;
            break;
        }
    }
    std::fclose(file);
    return value;
}

void PinToCpu(int cpu)
{
    if (cpu < 0)
        return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (::sched_setaffinity(0, sizeof(set), &set) < 0)
        std::perror("sched_setaffinity");
}

uint64_t NowNs()
{
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

/** @brief 空转指定纳秒，模拟业务处理 / 序列化的 CPU 开销 */
void Burn(uint64_t ns)
{
    if (!ns)
        return;
    const uint64_t until = NowNs() + ns;
    while (NowNs() < until)
        ++g_spin;
}

/** @brief 写满 size 字节；socketpair 可能短写，EINTR 重试 */
bool WriteFull(int fd, const void* data, std::size_t size)
{
    const auto* p = static_cast<const char*>(data);
    while (size)
    {
        const auto n = ::write(fd, p, size);
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        p += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

/** @brief 读满 size 字节；对端关闭返回 false */
bool ReadFull(int fd, void* data, std::size_t size)
{
    auto* p = static_cast<char*>(data);
    while (size)
    {
        const auto n = ::read(fd, p, size);
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        p += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

/** @brief 推进一条连接的握手直到完成；失败返回 false */
bool PumpHandshake(Connection& peer, shm::Reactor& reactor, const char* who)
{
    for (int iter = 0; iter < 10000; ++iter)
    {
        if (peer.HandshakeDone())
            return true;
        const auto ec = peer.Progress();
        if (ec != ErrorCode::kOk && ec != ErrorCode::kNotInitialized)
        {
            std::fprintf(stderr, "%s handshake: %s\n", who, shm::ErrorCodeName(ec));
            return false;
        }
        (void)reactor.Wait(1);
    }
    std::fprintf(stderr, "%s handshake did not complete\n", who);
    return false;
}

/** @brief 把一条消息写进 payload 缓冲区：头 + 由序号决定的填充字节 */
void FillPayload(char* dst, uint64_t seq, uint32_t len)
{
    const int pattern = static_cast<int>(seq & 0x7f);
    if (len >= kHeaderSize)
    {
        const PayloadHeader header{kMagic, seq};
        std::memcpy(dst, &header, sizeof(header));
        std::memset(dst + sizeof(header), pattern, len - sizeof(header));
    }
    else
    {
        std::memset(dst, pattern, len);
    }
}

/// @brief 在 [lo, hi] 内生成均匀分布的包长（Lemire 乘法法，避免除法）
uint32_t NextPayload(uint64_t& state, uint32_t lo, uint32_t hi) noexcept
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    const uint64_t product = static_cast<uint64_t>(static_cast<uint32_t>(state >> 32)) * (hi - lo + 1);
    return lo + static_cast<uint32_t>(product >> 32);
}

// ---------------------------------------------------------------------------
// 接收进程：Acceptor 监听 → 握手 → 每个 IO 线程一个 Reactor，eventfd 模式收割
// ---------------------------------------------------------------------------

int RunReceiver(const char* path, int ctrl_fd, int cons_io_cpu, uint32_t payload_min, uint32_t payload_max, int nconn)
{
    ::alarm(30);  // 等待连接与握手的兜底，避免父进程异常退出后留下孤儿进程
    ::unlink(path);
    shm::Reactor handshake_reactor;  // 只用于 accept 与握手
    shm::Acceptor acceptor;
    auto ec = acceptor.Open(shm::Endpoint(path), 16);
    if (ec != ErrorCode::kOk)
    {
        std::fprintf(stderr, "receiver listen %s: %s\n", path, shm::ErrorCodeName(ec));
        return 1;
    }
    acceptor.Attach(handshake_reactor);
    const char listening = 1;
    if (!WriteFull(ctrl_fd, &listening, 1))
        return 1;

    std::array<Connection, 2> peers;
    for (int i = 0; i < nconn; ++i)
    {
        for (;;)
        {
            const auto accepted = acceptor.TryAccept(&peers[i]);
            if (accepted == ErrorCode::kWouldBlock)
            {
                if (handshake_reactor.Wait(-1) != ErrorCode::kOk)
                    return 1;
                continue;
            }
            if (accepted != ErrorCode::kOk)
            {
                std::fprintf(stderr, "receiver accept: %s\n", shm::ErrorCodeName(accepted));
                return 1;
            }
            break;
        }
        peers[i].Attach(handshake_reactor);
        if (!PumpHandshake(peers[i], handshake_reactor, "receiver"))
            return 1;
        // 从握手 Reactor 注销；IO 线程会把自己的连接挂到独占的 Reactor 上。
        // 不调用 SetBusyPolling：接收端保持 eventfd 通知模式，环空时在 Reactor::Wait 睡眠。
        peers[i].Detach();
    }

    // 停止唤醒 fd：IO 线程的 Reactor 监听它，主线程写一次即可唤醒。
    const int stop_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (stop_fd < 0)
    {
        std::perror("eventfd(stop)");
        return 1;
    }

    std::atomic<int> stop{0};
    std::atomic<uint32_t> errors{0};
    std::atomic<int> counting{0};          ///< 父进程通知进入计时窗口后置 1
    std::atomic<uint64_t> wakeups{0};      ///< 计时窗口内被通知事件唤醒的次数
    std::atomic<uint64_t> received_counted{0};
    std::array<uint64_t, 2> counts{};  ///< 每条连接的接收计数
    std::array<double, 2> io_cpu{};    ///< 每条连接的 IO 线程 CPU
    std::vector<std::thread> io_threads;
    for (int i = 0; i < nconn; ++i)
    {
        io_threads.emplace_back([&, i]() {
            PinToCpu(cons_io_cpu + 2 * i);
            shm::Reactor io_reactor;      // 每个连接的 IO 线程独占一个 Reactor
            peers[i].Attach(io_reactor);  // 注册对端通知 eventfd 与握手 socket（发现对端退出）
            shm::Channel stop_channel;
            stop_channel.SetFd(stop_fd);
            stop_channel.EnableReading();
            stop_channel.Attach(io_reactor);
            std::array<MessageView, 256> views{};
            uint32_t expected    = 0;
            const uint64_t cpu0  = acceptance_bench::ThreadCpuTimeNs();
            const uint64_t wall0 = NowNs();
            for (;;)
            {
                std::size_t n       = 0;
                const auto received = peers[i].TryReceiveBatch(views.data(), views.size(), &n);
                if (received == ErrorCode::kOk)
                {
                    // TryReceiveBatch 返回前已经 CommitRead：发送端可以立刻复用刚释放
                    // 的环空间。因此这里只校验提交前就解析进 MessageView 的帧头字段
                    // （长度与序号），不在返回后解引用 payload —— 借用视图只保证到
                    // 下一次 TryReceive 之前，payload 可能已被下一条消息覆盖。
                    for (std::size_t j = 0; j < n; ++j)
                    {
                        if (views[j].bytes.size < payload_min || views[j].bytes.size > payload_max ||
                            views[j].sequence != expected)
                            errors.fetch_add(1, std::memory_order_relaxed);
                        ++expected;
                    }
                    counts[i] += n;
                    if (counting.load(std::memory_order_relaxed))
                        received_counted.fetch_add(n, std::memory_order_relaxed);
                    continue;
                }
                if (received == ErrorCode::kWouldBlock)
                {
                    // 环空：睡眠等待对端写入通知 eventfd，不再 busy 轮询。
                    // Reactor::Wait 同时监听停止 fd 与对端 socket（发现对端退出）。
                    if (stop.load(std::memory_order_relaxed))
                        break;
                    if (io_reactor.Wait(-1) != ErrorCode::kOk)
                    {
                        errors.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                    if (stop_channel.ReadReady() || stop.load(std::memory_order_relaxed))
                        break;
                    if (counting.load(std::memory_order_relaxed))
                        wakeups.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                // 对端关闭或链路错误：记录后退出，不让整个进程卡死
                errors.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            // 必须在 io_reactor 析构前注销，否则连接里的 Channel 会留下悬空 Reactor 指针。
            peers[i].Detach();
            stop_channel.Detach();
            const double wall = static_cast<double>(NowNs() - wall0) / 1e9;
            io_cpu[i] =
                wall > 0.0 ? static_cast<double>(acceptance_bench::ThreadCpuTimeNs() - cpu0) / 1e9 / wall * 100.0 : 0.0;
            });
    }

    ::alarm(0);  // 连接与握手已完成，之后由父进程的 stop 命令结束
    const auto wake_and_join = [&]() {
        stop.store(1, std::memory_order_relaxed);
        const uint64_t one = 1;
        (void)::write(stop_fd, &one, sizeof(one));  // 唤醒阻塞在 Reactor::Wait 的 IO 线程
        for (auto& thread : io_threads)
            thread.join();
    };
    const char ready = 2;
    if (!WriteFull(ctrl_fd, &ready, 1))
    {
        wake_and_join();
        ::close(stop_fd);
        return 1;
    }

    char cmd             = 0;
    bool commanded       = false;
    for (;;)
    {
        // 父进程退出时读到 EOF，同样结束。cmd=2 表示进入计时窗口，开始统计唤醒次数。
        commanded = ReadFull(ctrl_fd, &cmd, 1);
        if (!commanded)
            break;
        if (cmd == 2)
        {
            counting.store(1, std::memory_order_relaxed);
            continue;
        }
        break;
    }
    wake_and_join();
    ::close(stop_fd);

    Report report{};
    report.received          = counts[0] + (nconn > 1 ? counts[1] : 0);
    report.received_counted  = received_counted.load(std::memory_order_relaxed);
    report.wakeups           = wakeups.load(std::memory_order_relaxed);
    report.errors            = errors.load(std::memory_order_relaxed);
    report.io_cpu_pct        = io_cpu[0];
    report.io_cpu_pct2       = nconn > 1 ? io_cpu[1] : 0.0;
    if (commanded)
        (void)WriteFull(ctrl_fd, &report, sizeof(report));
    acceptor.Close();
    return 0;
}

// ---------------------------------------------------------------------------
// 接收进程（Socket 数据面）：监听 → accept → poll 数据/控制 fd → 流式解析帧
// ---------------------------------------------------------------------------

int RunSocketReceiver(const char* path, int ctrl_fd, int cons_io_cpu, uint32_t payload_min, uint32_t payload_max)
{
    ::alarm(30);  // 等待连接的兜底
    ::unlink(path);
    shm::UniqueFd listen_fd;
    auto ec = shm::ListenUnixSocket(path, &listen_fd, 16);
    if (ec != ErrorCode::kOk)
    {
        std::fprintf(stderr, "receiver listen %s: %s\n", path, shm::ErrorCodeName(ec));
        return 1;
    }
    const char listening = 1;
    if (!WriteFull(ctrl_fd, &listening, 1))
        return 1;

    int data_fd = -1;
    for (;;)
    {
        data_fd = ::accept(listen_fd.Get(), nullptr, nullptr);
        if (data_fd >= 0)
            break;
        if (errno == EINTR)
            continue;
        std::perror("receiver accept");
        return 1;
    }
    int buffer_size = 4 << 20;  // 与 SHM 的 4 MiB 环对齐
    (void)::setsockopt(data_fd, SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size));
    ::alarm(0);
    PinToCpu(cons_io_cpu);
    const char ready = 2;
    if (!WriteFull(ctrl_fd, &ready, 1))
        return 1;

    std::vector<char> buf(4u << 20);
    std::size_t fill             = 0;
    uint64_t count               = 0;
    uint64_t received_counted    = 0;
    uint64_t errors              = 0;
    uint32_t expected            = 0;
    bool counting                = false;
    const uint64_t cpu0          = acceptance_bench::ThreadCpuTimeNs();
    const uint64_t wall0         = NowNs();
    for (;;)
    {
        std::size_t head = 0;
        while (fill - head >= sizeof(shm::MsgHeader))
        {
            shm::MsgHeader header{};
            std::memcpy(&header, buf.data() + head, sizeof(header));
            if (header.len < payload_min || header.len > payload_max)
            {
                ++errors;
                head = fill;
                break;
            }
            if (fill - head < sizeof(header) + header.len)
                break;
            if (header.seq != expected)
                ++errors;
            ++expected;
            ++count;
            if (counting)
                ++received_counted;
            head += sizeof(header) + header.len;
        }
        if (head)
        {
            std::memmove(buf.data(), buf.data() + head, fill - head);
            fill -= head;
        }
        if (buf.size() - fill < sizeof(shm::MsgHeader) + payload_max)
            buf.resize(buf.size() + sizeof(shm::MsgHeader) + payload_max);

        struct pollfd fds[2] = {{data_fd, POLLIN, 0}, {ctrl_fd, POLLIN, 0}};
        const int ready_n = ::poll(fds, 2, -1);
        if (ready_n < 0)
        {
            if (errno == EINTR)
                continue;
            ++errors;
            break;
        }
        if (fds[1].revents & (POLLIN | POLLHUP))
        {
            char cmd = 0;
            if (!ReadFull(ctrl_fd, &cmd, 1))
                break;
            if (cmd == 2)
            {
                counting = true;
                continue;
            }
            break;  // cmd=1：结束并上报
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR))
        {
            const auto n = ::read(data_fd, buf.data() + fill, buf.size() - fill);
            if (n < 0)
            {
                if (errno == EINTR)
                    continue;
                ++errors;
                break;
            }
            if (n == 0)
                break;
            fill += static_cast<std::size_t>(n);
        }
    }
    const double wall = static_cast<double>(NowNs() - wall0) / 1e9;
    Report report{};
    report.received         = count;
    report.received_counted = received_counted;
    report.wakeups          = 0;
    report.errors           = static_cast<uint32_t>(errors);
    report.io_cpu_pct = wall > 0.0 ? static_cast<double>(acceptance_bench::ThreadCpuTimeNs() - cpu0) / 1e9 / wall * 100.0
                                   : 0.0;
    report.io_cpu_pct2 = 0.0;
    (void)WriteFull(ctrl_fd, &report, sizeof(report));
    ::close(data_fd);
    return 0;
}

}  // namespace

int main(int argc, char** argv)
{
    const int prod_biz          = argc > 1 ? std::atoi(argv[1]) : 1;
    const int io_threads        = argc > 2 ? std::atoi(argv[2]) : 1;
    const std::size_t payload   = argc > 3 ? std::strtoul(argv[3], nullptr, 10) : 256 * 1024;
    const int batch             = argc > 4 ? std::atoi(argv[4]) : 16;
    const double seconds        = argc > 5 ? std::atof(argv[5]) : 3.0;
    const int prod_biz_cpu      = argc > 6 ? std::atoi(argv[6]) : 10;
    const int prod_io_cpu       = argc > 7 ? std::atoi(argv[7]) : 14;
    const int cons_io_cpu       = argc > 8 ? std::atoi(argv[8]) : 26;
    const uint64_t prod_work_ns = argc > 10 ? std::strtoull(argv[10], nullptr, 10) : 0;
    const double biz_cpu_target = argc > 12 ? std::atof(argv[12]) : 0.0;
    const int mode = argc > 13 ? std::atoi(argv[13]) : 0;  // 0=拷贝路径，1=零拷贝队列
    // 可选第 15 个参数：随机包长范围 "min-max"（如 256-262144）。给出时业务线程在
    // 范围内均匀随机生成每条消息的包长，第 3 个固定包长参数被忽略，接收端按范围校验。
    const char* payload_range = argc > 14 ? argv[14] : nullptr;
    uint32_t random_min      = 0;
    uint32_t random_max      = 0;
    bool random_payload      = false;
    if (payload_range != nullptr && payload_range[0] != '\0')
    {
        if (std::sscanf(payload_range, "%u-%u", &random_min, &random_max) != 2)
        {
            std::fprintf(stderr, "随机包长范围格式非法：%s（应为 min-max，如 256-262144）\n", payload_range);
            return 1;
        }
        random_payload = true;
    }
    // 本基准固定为 1 个业务线程 + 1 个 IO 线程 + 1 条连接

    char default_path[108];
    std::snprintf(default_path, sizeof(default_path), "/tmp/shm-bench-pool-%d.socket", static_cast<int>(::getpid()));
    const char* path = argc > 11 ? argv[11] : default_path;

    const std::size_t max_payload = shm::DefaultRingChannel::kMaxWriteSize - sizeof(shm::MsgHeader);
    const bool payload_ok = random_payload
                                ? (random_min >= 1 && random_max >= random_min &&
                                   static_cast<std::size_t>(random_max) <= max_payload)
                                : (payload >= 1 && payload <= max_payload);
    if (prod_biz != 1 || io_threads < 1 || io_threads > 2 || batch < 1 || batch > 4096 || seconds <= 0.0 ||
        !payload_ok || biz_cpu_target < 0.0 || biz_cpu_target > 100.0 || mode < 0 || mode > 3 ||
        ((mode == 0 || mode >= 2) && io_threads != 1))
    {
        std::fprintf(stderr, "参数非法：业务线程必须为 1；零拷贝队列模式支持 1 或 2 个 IO 线程，"
                            "拷贝与 Socket 模式只支持 1 个；"
                            "需要 1 <= batch <= 4096，payload <= %zu（另加 8 字节帧头），"
                            "随机包长需满足 1 <= min <= max <= %zu\n",
                     max_payload, max_payload);
        return 1;
    }
    ::signal(SIGPIPE, SIG_IGN);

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
        ::close(ctrl[0]);
        const uint32_t pmin = random_payload ? random_min : static_cast<uint32_t>(payload);
        const uint32_t pmax = random_payload ? random_max : static_cast<uint32_t>(payload);
        if (mode >= 2)
            std::_Exit(RunSocketReceiver(path, ctrl[1], cons_io_cpu, pmin, pmax));
        std::_Exit(RunReceiver(path, ctrl[1], cons_io_cpu, pmin, pmax, io_threads));
    }
    ::close(ctrl[1]);
    const auto abort_child = [&]() {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
        ::unlink(path);  // 接收进程被异常终止时清理它创建的监听路径
    };

    // 等接收进程监听就绪后再连接，避免 Connect 撞上尚未创建的路径
    char byte = 0;
    if (!ReadFull(ctrl[0], &byte, 1) || byte != 1)
    {
        std::fprintf(stderr, "接收进程未能监听 %s\n", path);
        abort_child();
        return 1;
    }

    // ---- 发送端握手：每个 IO 线程一条连接，Reactor 驱动 Progress 完成交换 ----
    std::array<shm::Reactor, 2> reactors;
    std::array<Connection, 2> peers;
    shm::UniqueFd socket_fd;
    if (mode >= 2)
    {
        const auto connect_ec = shm::ConnectUnixSocket(path, &socket_fd);
        if (connect_ec != ErrorCode::kOk)
        {
            std::fprintf(stderr, "socket connect %s: %s\n", path, shm::ErrorCodeName(connect_ec));
            abort_child();
            return 1;
        }
        int buffer_size = 4 << 20;  // 与 SHM 的 4 MiB 环对齐
        (void)::setsockopt(socket_fd.Get(), SOL_SOCKET, SO_SNDBUF, &buffer_size, sizeof(buffer_size));
        (void)::setsockopt(socket_fd.Get(), SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size));
    }
    else
    {
        for (int i = 0; i < io_threads; ++i)
        {
            const auto connect_ec = peers[i].Connect(shm::Endpoint(path));
            if (connect_ec != ErrorCode::kOk)
            {
                std::fprintf(stderr, "connect %s: %s\n", path, shm::ErrorCodeName(connect_ec));
                abort_child();
                return 1;
            }
            peers[i].Attach(reactors[i]);
            if (!PumpHandshake(peers[i], reactors[i], "sender"))
            {
                abort_child();
                return 1;
            }
            peers[i].Detach();  // 之后由 IO 线程独占连接，只发送，不再经过 Reactor
        }
    }
    if (!ReadFull(ctrl[0], &byte, 1) || byte != 2)
    {
        std::fprintf(stderr, "接收进程未就绪\n");
        abort_child();
        return 1;
    }

    // ---- 发送端资源：每条消息由业务线程分配 Item（内含 payload 缓冲区），
    //      以 unique_ptr 入队；IO 线程发送完成后 Item 析构即释放缓冲区 ----
    const auto msg_len = static_cast<uint32_t>(payload);
    // ConcurrentQueue 本身无界，用全局在途上限防止业务线程远快于 IO 线程时吃光内存。
    // 随机包长时按最大包长估算占用，保证最坏情况下在途内存仍不超过 256 MiB。
    const std::size_t inflight_payload = random_payload ? static_cast<std::size_t>(random_max) : payload;
    const std::size_t max_inflight     = std::max<std::size_t>(16, (256u << 20) / inflight_payload);
    std::atomic<std::size_t> inflight{0};

    moodycamel::ConcurrentQueue<std::unique_ptr<Item>> queue(4096, 1, 0);
    std::atomic<int> stop{0}, measuring{0};
    std::atomic<int> converged{0};  // 单业务线程的 CPU 调速是否已收敛
    std::atomic<uint32_t> protocol_errors{0};
    uint64_t biz_total_count = 0;
    double biz_cpu            = 0.0;
    std::array<uint64_t, 2> io_total_count{};
    std::array<uint64_t, 2> io_total_bytes{};  ///< 计时窗口内实际发送的 payload 字节数
    std::array<double, 2> io_cpu{};
    std::vector<std::thread> io_thread_vec;

    // ---- 发送端 IO 线程（拷贝模式）：出队 → 批量 TrySendMessages → 销毁 Item ----
    if (mode == 0)
    {
        io_thread_vec.emplace_back([&]() {
            PinToCpu(prod_io_cpu);
            moodycamel::ConsumerToken token(queue);
            std::vector<std::unique_ptr<Item>> pending;
            pending.reserve(static_cast<std::size_t>(batch));
            std::vector<shm::ConstBuffer> buffers;
            buffers.reserve(static_cast<std::size_t>(batch));
            uint64_t count = 0;
            uint64_t bytes_counted = 0;
            bool based     = false;
            uint64_t cpu0  = 0;
            uint64_t wall0 = 0;
            for (;;)
            {
                if (!based && measuring.load(std::memory_order_relaxed))
                {
                    based = true;  // 同样只统计计时窗口内的 CPU
                    cpu0  = acceptance_bench::ThreadCpuTimeNs();
                    wall0 = NowNs();
                }
                while (pending.size() < static_cast<std::size_t>(batch))
                {
                    std::unique_ptr<Item> item;
                    if (!queue.try_dequeue(token, item))
                        break;
                    pending.push_back(std::move(item));
                }
                if (pending.empty())
                {
                    if (stop.load(std::memory_order_relaxed))
                        break;
                    continue;
                }
                buffers.clear();
                for (const auto& item : pending)
                    buffers.push_back(shm::ConstBuffer{item->data.get(), item->len});
                std::size_t committed = 0;
                const auto ec         = peers[0].TrySendMessages(buffers.data(), buffers.size(), &committed);
                if (ec != ErrorCode::kOk && ec != ErrorCode::kWouldBlock)
                {
                    protocol_errors.fetch_add(1, std::memory_order_relaxed);
                    stop.store(1, std::memory_order_relaxed);  // 链路已断，尽早收工
                    break;
                }
                // 已提交的消息已拷进环里，销毁 Item 释放 payload 缓冲区
                uint64_t committed_bytes = 0;
                for (std::size_t k = 0; k < committed; ++k)
                    committed_bytes += pending[k]->len;
                pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(committed));
                inflight.fetch_sub(committed, std::memory_order_release);
                if (measuring.load(std::memory_order_relaxed))
                {
                    count += committed;
                    bytes_counted += committed_bytes;
                }
                io_total_count[0] = count;
                io_total_bytes[0] = bytes_counted;
                // kWouldBlock：环满，保留未提交部分下一轮重试
            }
            const double wall = based ? static_cast<double>(NowNs() - wall0) / 1e9 : 0.0;
            io_cpu[0] =
                wall > 0.0 ? static_cast<double>(acceptance_bench::ThreadCpuTimeNs() - cpu0) / 1e9 / wall * 100.0 : 0.0;
            io_total_count[0] = count;
            io_total_bytes[0] = bytes_counted;
        });
    }

    // ---- 发送端业务线程：分配 Item → 写入 payload → 智能指针入队 ----
    std::thread biz_thread([&]() {
        PinToCpu(prod_biz_cpu);
        moodycamel::ProducerToken token(queue);
        uint64_t seq = 0;
        uint64_t rng = kRandomPayloadSeed;  // 固定种子：随机包长可复现
        // 可选的 CPU 闭环调速器：把本业务线程的 CPU 利用率压到目标值（0 = 全速）
        acceptance_bench::CpuGovernor governor(biz_cpu_target > 0.0 ? biz_cpu_target / 100.0 - 0.02 : 0.0,
                                               biz_cpu_target > 0.0 ? biz_cpu_target / 100.0 + 0.02 : 0.0, true);
        bool reported  = false;
        bool based     = false;
        uint64_t cpu0  = 0;
        uint64_t wall0 = 0;
        while (!stop.load(std::memory_order_relaxed))
        {
            if (!based && measuring.load(std::memory_order_relaxed))
            {
                // 只统计计时窗口内的 CPU，避免预热与调速阶段抬高利用率
                based = true;
                cpu0  = acceptance_bench::ThreadCpuTimeNs();
                wall0 = NowNs();
            }
            // 等在途消息数回落：IO 线程发送完成后才归还名额，防止无界队列吃光内存
            while (inflight.load(std::memory_order_acquire) >= max_inflight)
            {
                if (stop.load(std::memory_order_relaxed))
                    break;
                std::this_thread::yield();
            }
            if (stop.load(std::memory_order_relaxed))
                break;
            const uint32_t len = random_payload ? NextPayload(rng, random_min, random_max) : msg_len;
            // 零拷贝路径只创建逻辑 Item，payload 由 IO 线程 SerializeTo 直接写进环；
            // 拷贝路径才在这里分配并填充 payload 缓冲区。
            auto item = std::unique_ptr<Item>(new (std::nothrow) Item{});
            if (!item)
            {
                protocol_errors.fetch_add(1, std::memory_order_relaxed);
                stop.store(1, std::memory_order_relaxed);
                break;
            }
            if (mode == 0)
            {
                item->data.reset(new (std::nothrow) char[len]);
                if (!item->data)
                {
                    protocol_errors.fetch_add(1, std::memory_order_relaxed);
                    stop.store(1, std::memory_order_relaxed);
                    break;
                }
                FillPayload(item->data.get(), seq, len);
            }
            item->seq = seq;
            item->len = len;
            Burn(prod_work_ns);  // 生产一条消息的业务开销
            inflight.fetch_add(1, std::memory_order_acq_rel);
            if (!queue.enqueue(token, std::move(item)))
            {
                inflight.fetch_sub(1, std::memory_order_release);
                protocol_errors.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            ++seq;
            biz_total_count = seq;
            if (biz_cpu_target > 0.0)
            {
                if (!reported && governor.converged())
                {
                    reported = true;
                    converged.store(1, std::memory_order_relaxed);
                }
                const uint64_t idle = governor.OnBatch();
                if (idle)
                    acceptance_bench::SleepNs(idle);
            }
        }
        biz_total_count = seq;
        const double wall = based ? static_cast<double>(NowNs() - wall0) / 1e9 : 0.0;
        biz_cpu =
            wall > 0.0 ? static_cast<double>(acceptance_bench::ThreadCpuTimeNs() - cpu0) / 1e9 / wall * 100.0 : 0.0;
    });

    // ---- 零拷贝队列模式：业务线程写 Item → 无锁队列 → IO 线程批量出队 →
    //      ReserveSend 直接写入环内预留空间 → CommitSend。业务线程不写环，
    //      环操作与通知全部由 IO 线程承担；payload 只在 IO 线程里从 Item 拷进环一次。
    if (mode == 1)
    {
        for (int i = 0; i < io_threads; ++i)
        {
            io_thread_vec.emplace_back([&, i]() {
                PinToCpu(prod_io_cpu + 2 * i);
                moodycamel::ConsumerToken token(queue);
                std::vector<std::unique_ptr<Item>> pending;
                pending.reserve(static_cast<std::size_t>(batch));
                uint64_t count = 0;
                uint64_t bytes_counted = 0;
                bool based     = false;
                uint64_t cpu0  = 0;
                uint64_t wall0 = 0;
                for (;;)
                {
                    if (!based && measuring.load(std::memory_order_relaxed))
                    {
                        based = true;  // 同样只统计计时窗口内的 CPU
                        cpu0  = acceptance_bench::ThreadCpuTimeNs();
                        wall0 = NowNs();
                    }
                    // 批量出队：一次最多取 batch 条消息
                    while (pending.size() < static_cast<std::size_t>(batch))
                    {
                        std::unique_ptr<Item> item;
                        if (!queue.try_dequeue(token, item))
                            break;
                        pending.push_back(std::move(item));
                    }
                    if (pending.empty())
                    {
                        if (stop.load(std::memory_order_relaxed))
                            break;
                        continue;
                    }
                    std::size_t done = 0;
                    for (; done < pending.size(); ++done)
                    {
                        const Item& item = *pending[done];
                        shm::MutableBuffer buffer{};
                        auto ec = peers[i].ReserveSend(item.len, &buffer);
                        if (ec == ErrorCode::kWouldBlock)
                            break;  // 环满：保留剩余描述符，下一轮重试
                        if (ec != ErrorCode::kOk)
                        {
                            protocol_errors.fetch_add(1, std::memory_order_relaxed);
                            stop.store(1, std::memory_order_relaxed);
                            break;
                        }
                        // 零拷贝序列化：Item 直接把 payload 写进环内预留空间，不再经过中间缓冲区
                        item.SerializeTo(static_cast<char*>(buffer.data));
                        ec = peers[i].CommitSendDeferred();  // 只提交，不逐条发布；整批写完再统一唤醒
                        if (ec != ErrorCode::kOk)
                        {
                            protocol_errors.fetch_add(1, std::memory_order_relaxed);
                            stop.store(1, std::memory_order_relaxed);
                            break;
                        }
                    }
                    if (done > 0)
                    {
                        // 本批已全部写入环，只在这里唤醒对端一次
                        const auto notified = peers[i].NotifyPeer();
                        if (notified != ErrorCode::kOk)
                        {
                            protocol_errors.fetch_add(1, std::memory_order_relaxed);
                            stop.store(1, std::memory_order_relaxed);
                        }
                        uint64_t done_bytes = 0;
                        for (std::size_t k = 0; k < done; ++k)
                            done_bytes += pending[k]->len;
                        pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(done));
                        inflight.fetch_sub(done, std::memory_order_release);
                        if (measuring.load(std::memory_order_relaxed))
                        {
                            count += done;
                            bytes_counted += done_bytes;
                        }
                        io_total_count[i] = count;
                        io_total_bytes[i] = bytes_counted;
                    }
                    if (stop.load(std::memory_order_relaxed))
                        break;
                    // kWouldBlock：环满，保留未提交部分下一轮重试
                }
                const double wall = based ? static_cast<double>(NowNs() - wall0) / 1e9 : 0.0;
                io_cpu[i] =
                    wall > 0.0 ? static_cast<double>(acceptance_bench::ThreadCpuTimeNs() - cpu0) / 1e9 / wall * 100.0 : 0.0;
                io_total_count[i] = count;
                io_total_bytes[i] = bytes_counted;
            });
        }
    }

    // ---- Socket 数据面：出队 → 序列化到暂存缓冲区 → write() ----
    //      mode=2 每条消息一次 write；mode=3 整批拼好后一次 write。
    if (mode == 2 || mode == 3)
    {
        io_thread_vec.emplace_back([&]() {
            PinToCpu(prod_io_cpu);
            const int fd = socket_fd.Get();
            moodycamel::ConsumerToken token(queue);
            std::vector<std::unique_ptr<Item>> pending;
            pending.reserve(static_cast<std::size_t>(batch));
            const std::size_t max_frame = sizeof(shm::MsgHeader) + (random_payload ? random_max : msg_len);
            std::vector<char> frame(max_frame);
            std::vector<char> batch_buf;
            if (mode == 3)
                batch_buf.reserve(std::min<std::size_t>(max_frame * static_cast<std::size_t>(batch), 64u << 20));
            uint64_t count         = 0;
            uint64_t bytes_counted = 0;
            bool based              = false;
            uint64_t cpu0           = 0;
            uint64_t wall0          = 0;
            for (;;)
            {
                if (!based && measuring.load(std::memory_order_relaxed))
                {
                    based = true;
                    cpu0  = acceptance_bench::ThreadCpuTimeNs();
                    wall0 = NowNs();
                }
                while (pending.size() < static_cast<std::size_t>(batch))
                {
                    std::unique_ptr<Item> item;
                    if (!queue.try_dequeue(token, item))
                        break;
                    pending.push_back(std::move(item));
                }
                if (pending.empty())
                {
                    if (stop.load(std::memory_order_relaxed))
                        break;
                    continue;
                }

                std::size_t done    = 0;
                uint64_t done_bytes = 0;
                bool ok             = true;
                if (mode == 2)
                {
                    for (; done < pending.size(); ++done)
                    {
                        const Item& item = *pending[done];
                        const shm::MsgHeader header{item.len, static_cast<uint32_t>(item.seq)};
                        std::memcpy(frame.data(), &header, sizeof(header));
                        item.SerializeTo(frame.data() + sizeof(header));
                        if (!WriteFull(fd, frame.data(), sizeof(header) + item.len))
                        {
                            ok = false;
                            break;
                        }
                        done_bytes += item.len;
                    }
                }
                else
                {
                    batch_buf.clear();
                    for (const auto& item : pending)
                    {
                        const std::size_t offset = batch_buf.size();
                        batch_buf.resize(offset + sizeof(shm::MsgHeader) + item->len);
                        const shm::MsgHeader header{item->len, static_cast<uint32_t>(item->seq)};
                        std::memcpy(batch_buf.data() + offset, &header, sizeof(header));
                        item->SerializeTo(batch_buf.data() + offset + sizeof(header));
                    }
                    if (!WriteFull(fd, batch_buf.data(), batch_buf.size()))
                        ok = false;
                    else
                    {
                        done = pending.size();
                        for (const auto& item : pending)
                            done_bytes += item->len;
                    }
                }
                if (!ok)
                {
                    protocol_errors.fetch_add(1, std::memory_order_relaxed);
                    stop.store(1, std::memory_order_relaxed);
                }
                pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(done));
                inflight.fetch_sub(done, std::memory_order_release);
                if (measuring.load(std::memory_order_relaxed))
                {
                    count += done;
                    bytes_counted += done_bytes;
                }
                io_total_count[0] = count;
                io_total_bytes[0] = bytes_counted;
                if (stop.load(std::memory_order_relaxed))
                    break;
            }
            const double wall = based ? static_cast<double>(NowNs() - wall0) / 1e9 : 0.0;
            io_cpu[0] =
                wall > 0.0 ? static_cast<double>(acceptance_bench::ThreadCpuTimeNs() - cpu0) / 1e9 / wall * 100.0 : 0.0;
            io_total_count[0] = count;
            io_total_bytes[0] = bytes_counted;
        });
    }

    // 先让管线填满、业务线程的 CPU 调速收敛，再开始计时；计时窗口内发送的消息才计入吞吐
    if (biz_cpu_target > 0.0)
    {
        const uint64_t converge_deadline = NowNs() + 5000000000ULL;
        while (converged.load(std::memory_order_relaxed) < 1 && NowNs() < converge_deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    else
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    // 先通知接收端开始统计唤醒次数，再记下发送端 write 系统调用基线。
    const char start_cmd = 2;
    if (!WriteFull(ctrl[0], &start_cmd, 1))
    {
        std::fprintf(stderr, "接收进程异常退出\n");
        abort_child();
        return 1;
    }
    measuring.store(1, std::memory_order_relaxed);
    const uint64_t writes_begin = ReadWriteSyscalls();
    const uint64_t start    = NowNs();
    const uint64_t deadline = start + static_cast<uint64_t>(seconds * 1e9);
    while (NowNs() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    measuring.store(0, std::memory_order_relaxed);
    const uint64_t writes_end = ReadWriteSyscalls();
    const uint64_t elapsed = NowNs() - start;
    stop.store(1, std::memory_order_relaxed);
    biz_thread.join();
    for (auto& thread : io_thread_vec)
        thread.join();
    const uint64_t io_total = io_total_count[0] + (io_threads > 1 ? io_total_count[1] : 0);

    const char cmd = 1;
    Report report{};
    if (!WriteFull(ctrl[0], &cmd, 1) || !ReadFull(ctrl[0], &report, sizeof(report)))
    {
        std::fprintf(stderr, "接收进程异常退出\n");
        abort_child();
        return 1;
    }
    int status = 0;
    ::waitpid(pid, &status, 0);

    const double secs          = static_cast<double>(elapsed) / 1e9;
    const uint64_t link_errors = protocol_errors.load(std::memory_order_relaxed) + report.errors;
    const uint64_t notify_writes = writes_end > writes_begin ? writes_end - writes_begin : 0;
    const uint64_t io_total_bytes_all = io_total_bytes[0] + (io_threads > 1 ? io_total_bytes[1] : 0);
    const double avg_payload =
        io_total > 0 ? static_cast<double>(io_total_bytes_all) / static_cast<double>(io_total) : 0.0;
    char payload_desc[64];
    if (random_payload)
        std::snprintf(payload_desc, sizeof(payload_desc), "随机[%u,%u]", random_min, random_max);
    else
        std::snprintf(payload_desc, sizeof(payload_desc), "%zu", payload);

    const char* mode_name = mode == 0   ? "拷贝路径"
                            : mode == 1 ? "零拷贝队列"
                            : mode == 2 ? "Socket 逐条写"
                                        : "Socket 批量写";
    char ring_desc[32];
    if (mode >= 2)
        std::snprintf(ring_desc, sizeof(ring_desc), "-");
    else
        std::snprintf(ring_desc, sizeof(ring_desc), "%zuKiB", shm::DefaultRingChannel::Ring::kCapacity / 1024);
    std::printf("模式=%s 写侧业务=%d IO=%d payload=%s batch=%d work=%lluns ring=%s 连接=%d  %.3fs\n",
                mode_name, 1, io_threads, payload_desc, batch, static_cast<unsigned long long>(prod_work_ns),
                ring_desc, io_threads, secs);
    std::printf("  生产 %llu 条，计时窗口内发送 %llu 条，接收端累计接收 %llu 条，链路错误 %llu\n",
                static_cast<unsigned long long>(biz_total_count), static_cast<unsigned long long>(io_total),
                static_cast<unsigned long long>(report.received), static_cast<unsigned long long>(link_errors));
    std::printf("  发送端吞吐 %.2f GB/s（%.1f 万条/s，平均包长 %.0f B）\n",
                static_cast<double>(io_total_bytes_all) / secs / 1e9,
                static_cast<double>(io_total) / secs / 1e4, avg_payload);
    std::printf("  计时窗口内流量 %.2f GB（%llu 条，平均包长 %.0f B）\n",
                static_cast<double>(io_total_bytes_all) / 1e9,
                static_cast<unsigned long long>(io_total), avg_payload);
    if (mode >= 2)
        std::printf("  发送端 write 系统调用 %llu 次（%.0f 次/s）；接收端 poll 唤醒不计\n",
                    static_cast<unsigned long long>(notify_writes),
                    static_cast<double>(notify_writes) / secs);
    else
        std::printf("  发送端唤醒对端 %llu 次（eventfd 写，%.0f 次/s）；接收端 Wait 唤醒 %llu 次"
                    "（计时窗口内收 %llu 条，平均每次 %.1f 条）\n",
                    static_cast<unsigned long long>(notify_writes),
                    static_cast<double>(notify_writes) / secs,
                    static_cast<unsigned long long>(report.wakeups),
                    static_cast<unsigned long long>(report.received_counted),
                    report.wakeups ? static_cast<double>(report.received_counted) / static_cast<double>(report.wakeups)
                                   : 0.0);
    if (biz_cpu_target > 0.0)
        std::printf("  业务线程 CPU 目标 %.0f%%\n", biz_cpu_target);
    std::printf("  写侧业务线程 CPU %.1f%%；写侧 IO 线程 CPU %.1f%% / %.1f%%；读侧 IO 线程 CPU %.1f%% / %.1f%%\n",
                biz_cpu, io_cpu[0], io_cpu[1], report.io_cpu_pct, report.io_cpu_pct2);
    if (WIFEXITED(status) && WEXITSTATUS(status) != 0)
        std::fprintf(stderr, "接收进程退出码 %d\n", WEXITSTATUS(status));

    return 0;
}
