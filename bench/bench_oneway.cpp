/**
 * @file bench_oneway.cpp
 * @brief 单向吞吐基准：写端尽速写入，读端忙轮询消费，没有回声
 *
 * 与 bench_reactor_echo 的往返口径互补。这里每条消息只走一个方向、只拷贝一次
 * （写端 memcpy 进环），读端零拷贝取走，因此测得的是"单条单向转发"的成本。
 *
 * 中间没有任何队列：环就是唯一的缓冲，写端在环满时自旋等读端排空。所以测量
 * 结果是真实的端到端单向速率 —— 不会像"生产者 → 队列 → IO 线程"那样的开环
 * 流水线，因为队列吸收抖动而把最快一级的速度当成整体吞吐。
 *
 * 用法：./bench_oneway [写端CPU] [读端CPU] [每轮目标字节数(MiB)] [copy|view]
 *   两个 CPU 缺省不绑核；建议各绑一个核且不要落在同一物理核的两个超线程上。
 *   读端模式 copy 把 payload 拷进本地缓冲；view 零拷贝、只读首行（对应"只解析帧头、
 *   payload 就地转发"）；scan 零拷贝但整包逐缓存行读一遍（对应"整包都要处理"）。
 */

#include <shm_ipc/ring_channel.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include <sched.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace {

using Channel = shm::DefaultRingChannel;
using Ring    = Channel::Ring;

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

/** @brief 返回单调时钟的纳秒时间戳 */
uint64_t NowNs()
{
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

/** @brief 把当前进程绑到指定 CPU；cpu < 0 表示不绑 */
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

/** @brief 一组测试参数 */
struct Param
{
    std::size_t msg_size;  ///< 单条消息字节数
    int batch;             ///< 每批写入条数
};

/** @brief 读端控制命令（经 ctrl socketpair 传递） */
struct ReadCmd
{
    int64_t count;    ///< 待消费的消息条数（0 表示退出）
    uint32_t msg_len; ///< 每条消息的字节数
};

constexpr int kRepeat = 3;  ///< 每组重复次数，取最优

// ---------------------------------------------------------------------------
// 读端（子进程）
// ---------------------------------------------------------------------------

/** @brief 读端：忙轮询消费指定条数，每组结束回一个字节确认
 *
 * @param zero_copy  true 时走零拷贝路径：只取环内指针、触碰首行后直接推进 read_pos，
 *                   不把 payload 拷出来（对应"就地解析"的消费者）；false 时用 ReadExact
 *                   拷进本地缓冲（对应"拷出来再用"的消费者）
 */
void RunReader(int socket_fd, int ctrl_fd, int cpu, bool zero_copy, bool scan_all)
{
    PinToCpu(cpu);
    auto ch  = CreateChannelOrExit(socket_fd, shm::ChannelRole::kServer);
    auto buf = std::make_unique<char[]>(Channel::kMaxWriteSize);
    uint64_t sink = 0;  // 累加触碰到的字节，防止编译器把读操作优化掉

    for (;;)
    {
        ReadCmd cmd{};
        if (::read(ctrl_fd, &cmd, sizeof(cmd)) != sizeof(cmd))
            break;
        if (cmd.count <= 0)
            break;

        for (int64_t i = 0; i < cmd.count; ++i)
        {
            if (!zero_copy)
            {
                while (ch.ReadExact(buf.get(), cmd.msg_len) != 0)
                {
                    ;  // 环空：忙轮询，不进内核
                }
                continue;
            }
            for (;;)
            {
                const void* seg   = nullptr;
                const void* seg2  = nullptr;
                uint32_t len = 0, len2 = 0;
                if (ch.Peek(&seg, &len, &seg2, &len2) != 0)
                    continue;  // 环空
                if (len >= cmd.msg_len)
                {
                    const auto* bytes = static_cast<const volatile unsigned char*>(seg);
                    sink += bytes[0];
                    if (scan_all)  // 模拟"整包都要读一遍"的消费者：逐缓存行拉进本核缓存
                    {
                        for (uint32_t off = 64; off < cmd.msg_len; off += 64)
                            sink += bytes[off];
                    }
                }
                else if (len + len2 >= cmd.msg_len)
                {
                    // 非镜像映射下帧可能跨环尾：退化为拷贝，保证语义不变
                    std::memcpy(buf.get(), seg, len);
                    std::memcpy(buf.get() + len, seg2, cmd.msg_len - len);
                    sink += static_cast<unsigned char>(buf[0]);
                }
                else
                {
                    continue;  // 数据还没写全
                }
                ch.CommitRead(cmd.msg_len);
                break;
            }
        }
        const char ack = 1;
        if (::write(ctrl_fd, &ack, 1) != 1)
            break;
    }
    std::fprintf(stderr, "reader sink=%llu\n", static_cast<unsigned long long>(sink));
    std::_Exit(0);
}

// ---------------------------------------------------------------------------
// 写端（父进程）
// ---------------------------------------------------------------------------

void RequestRead(int ctrl_fd, int64_t count, uint32_t msg_len)
{
    ReadCmd cmd{count, msg_len};
    (void)::write(ctrl_fd, &cmd, sizeof(cmd));
}

void WaitReadDone(int ctrl_fd)
{
    char ack = 0;
    while (::read(ctrl_fd, &ack, 1) == -1 && errno == EINTR)
    {
    }
}

/** @brief 尽速写入 count 条消息，每批 flush 一次写位置；环满时自旋等待 */
void WriteAll(Channel& ch, const char* buf, uint32_t msg_len, int64_t count, int batch)
{
    int64_t sent = 0;
    while (sent < count)
    {
        Channel::ChannelBatchWriter writer;
        if (ch.StartBatch(&writer) != shm::ErrorCode::kOk)
            std::_Exit(1);
        int done = 0;
        while (done < batch && sent < count)
        {
            if (writer.TryWrite(buf, msg_len) != 0)
                break;  // 环满：先把这一批已写完的部分发布出去
            ++done;
            ++sent;
        }
        // writer 析构时 flush：整批只发布一次 write_pos
    }
}

/** @brief 跑一组参数，返回每条消息的平均纳秒（取 kRepeat 次最优） */
double BenchOne(Channel& ch, int ctrl_fd, const Param& p, const char* buf, int64_t total_msgs)
{
    const auto msg_len = static_cast<uint32_t>(p.msg_size);
    double best        = 1e18;
    for (int rep = 0; rep < kRepeat; ++rep)
    {
        // 预热：把双方都拉到稳定状态，也为映射填充物理页
        const int64_t warmup = std::max<int64_t>(256, std::min<int64_t>(total_msgs / 4, 4096));
        RequestRead(ctrl_fd, warmup, msg_len);
        WriteAll(ch, buf, msg_len, warmup, p.batch);
        WaitReadDone(ctrl_fd);

        RequestRead(ctrl_fd, total_msgs, msg_len);
        const uint64_t t0 = NowNs();
        WriteAll(ch, buf, msg_len, total_msgs, p.batch);
        const uint64_t elapsed = NowNs() - t0;
        WaitReadDone(ctrl_fd);

        best = std::min(best, static_cast<double>(elapsed) / static_cast<double>(total_msgs));
    }
    return best;
}

}  // namespace

int main(int argc, char** argv)
{
    const int writer_cpu = argc > 1 ? std::atoi(argv[1]) : -1;
    const int reader_cpu = argc > 2 ? std::atoi(argv[2]) : -1;
    // 每轮目标数据量：决定每组的消息条数，保证大包不至于只跑几条、小包不至于跑太久
    const int64_t target_bytes = (argc > 3 ? std::atoll(argv[3]) : 256) * 1024 * 1024;
    // 读端模式：copy = 拷进本地缓冲；view = 零拷贝只读首行；scan = 零拷贝但整包逐行读一遍
    const char* mode           = argc > 4 ? argv[4] : "copy";
    const bool zero_copy       = std::strcmp(mode, "view") == 0 || std::strcmp(mode, "scan") == 0;
    const bool scan_all        = std::strcmp(mode, "scan") == 0;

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
        RunReader(sv[1], ctrl[1], reader_cpu, zero_copy, scan_all);
    }
    ::close(sv[1]);
    ::close(ctrl[1]);
    PinToCpu(writer_cpu);

    auto ch  = CreateChannelOrExit(sv[0], shm::ChannelRole::kClient);
    auto buf = std::make_unique<char[]>(Channel::kMaxWriteSize);
    std::memset(buf.get(), 'A', Channel::kMaxWriteSize);

    // 包长覆盖"小包高频"到"大包带宽"；batch 上限受"单条消息不超过环容量一半"约束
    const std::array<std::size_t, 6> kSizes{{64, 256, 1024, 10240, 262144, 1048576}};
    const std::array<int, 3> kBatches{{1, 32, 128}};

    struct Row
    {
        std::size_t msg_size;
        int batch;
        double ns_per_msg;
        int64_t msgs;
    };
    std::vector<Row> rows;

    std::fprintf(stderr, "ring capacity: %zu MiB, repeat=%d (best-of-%d)\n", Ring::kCapacity / (1024 * 1024),
                 kRepeat, kRepeat);

    for (const std::size_t size : kSizes)
    {
        if (size > Channel::kMaxWriteSize)  // 本基准写裸字节，不带帧头
            continue;
        for (const int batch : kBatches)
        {
            // 每批占用必须放得进环，否则这条参数组合没有意义
            if (static_cast<int64_t>(batch) * static_cast<int64_t>(size) >
                static_cast<int64_t>(Ring::kCapacity / 2))
                continue;
            const Param p{size, batch};
            const int64_t total = std::max<int64_t>(1024, target_bytes / static_cast<int64_t>(size));
            const double ns     = BenchOne(ch, ctrl[0], p, buf.get(), total);
            rows.push_back({size, batch, ns, total});
            std::fprintf(stderr, "  %7zu B  batch=%-4d %8.1f ns/msg\n", size, batch, ns);
        }
    }

    ReadCmd quit{0, 0};
    (void)::write(ctrl[0], &quit, sizeof(quit));
    ::waitpid(pid, nullptr, 0);

    std::printf("# 单向吞吐基准（无回声）\n\n");
    std::printf("- 环容量 %zu MiB，写端尽速写入、读端忙轮询消费\n", Ring::kCapacity / (1024 * 1024));
    std::printf("- 每组重复 %d 次取最优；写端每条消息 memcpy 一次进环，读端%s\n\n", kRepeat,
                zero_copy ? (scan_all ? "零拷贝但整包逐行读一遍" : "零拷贝（只读首行）")
                          : "再拷贝一次到本地缓冲");
    std::printf("| 包长 | batch | ns/包 | 万包/秒 | 带宽 |\n");
    std::printf("|---|---|---|---|---|\n");
    for (const auto& r : rows)
    {
        const double pps = 1e9 / r.ns_per_msg;
        std::printf("| %zu B | %d | %.1f | %.1f 万 | %.2f GB/s |\n", r.msg_size, r.batch, r.ns_per_msg, pps / 1e4,
                    pps * static_cast<double>(r.msg_size) / 1e9);
    }
    return 0;
}
