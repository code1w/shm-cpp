/**
 * @file bench_shard.cpp
 * @brief 两个进程之间的多环分片吞吐
 *
 * 拓扑固定为 2 个进程：写进程内 N 个写线程、读进程内 N 个读线程，两两之间一条
 * 独立 SPSC 环。用来回答"单条环被每核 L3 读带宽卡住时，同样两个进程之间多开
 * 几条环能扩到多少"。
 *
 * 与 bench_oneway 的区别：
 *   - 只有 2 个进程（不是 N 对进程），贴近"一个服务进程 + 一个业务进程"的 IPC；
 *   - 所有分片在同一个计时窗口内并行，聚合值是实测总和，不是各分片 best-of-3 相加。
 *
 * 用法：./bench_shard [分片数] [包长] [batch] [秒] [写基核] [读基核] [view|scan] [核间距] [每条消息额外耗时ns]
 *   第 i 条环的写线程绑在 写基核+间距*i、读线程绑在 读基核+间距*i。两组基核要错开，且不要
 *   落在同一个物理核的两个超线程上（本机 sibling = 核号 ±32）。
 *   view = 读方只碰首行（按字段就地读）；scan = 读方逐行读完整包。
 */

#include <shm_ipc/ring_channel.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <chrono>
#include <thread>
#include <vector>

#include <sched.h>
#include <csignal>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace {

using Channel = shm::DefaultRingChannel;
using Ring    = Channel::Ring;

volatile uint64_t g_spin = 0;  ///< 空转计数器，防止业务耗时的循环被优化掉

/** @brief 把当前线程绑到指定 CPU */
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

/**
 * @brief 读端：忙轮询消费，直到 stop 置位且环已排空；返回消费条数
 *
 * @param work_ns  每条消息读完后额外空转的纳秒数，用来模拟"业务线程处理一条消息"
 *                 的 CPU 开销。0 表示只算内存流量。
 */
uint64_t ReaderLoop(Channel& ch, uint32_t msg_len, bool scan_all, const std::atomic<int>& stop, uint64_t work_ns)
{
    uint64_t count = 0;
    uint64_t sink  = 0;
    for (;;)
    {
        const void* seg  = nullptr;
        const void* seg2 = nullptr;
        uint32_t len = 0, len2 = 0;
        if (ch.Peek(&seg, &len, &seg2, &len2) != 0 || len + len2 < msg_len)
        {
            if (stop.load(std::memory_order_relaxed))
                return count;  // 停止且环空：收工
            continue;
        }
        const auto* bytes = static_cast<const volatile unsigned char*>(seg);
        sink += bytes[0];
        if (scan_all)
        {
            for (uint32_t off = 64; off < msg_len; off += 64)
                sink += bytes[off];
        }
        ch.CommitRead(msg_len);
        ++count;
        if (work_ns)  // 模拟业务处理：读完了还要花这么多 CPU
        {
            // volatile 计数器：空循环会被编译器整个删掉，测出来等于没干活
            const uint64_t until = NowNs() + work_ns;
            while (NowNs() < until)
                ++g_spin;
        }
        if (sink == 0xdeadbeef)
            std::fprintf(stderr, " ");  // 防止 sink 相关的读被优化掉
    }
}

/** @brief 写端：按 batch 尽速写入，直到 deadline；返回写入条数 */
uint64_t WriterLoop(Channel& ch, const char* buf, uint32_t msg_len, int batch, uint64_t deadline)
{
    uint64_t sent = 0;
    for (int tick = 0;; ++tick)
    {
        if ((tick & 31) == 0 && NowNs() >= deadline)  // 每 32 批查一次时钟
            break;
        Channel::ChannelBatchWriter writer;
        if (ch.StartBatch(&writer) != shm::ErrorCode::kOk)
            break;
        int done = 0;
        while (done < batch)
        {
            if (writer.TryWrite(buf, msg_len) != 0)
                break;  // 环满：发布已写完的部分后重试
            ++done;
            ++sent;
        }
    }
    return sent;
}

}  // namespace

int main(int argc, char** argv)
{
    ::signal(SIGPIPE, SIG_IGN);  // 对端提前退出时 write 返回 EPIPE，不要被信号杀掉
    const int shards          = argc > 1 ? std::atoi(argv[1]) : 4;
    const std::size_t payload = argc > 2 ? std::strtoul(argv[2], nullptr, 10) : 256 * 1024;
    const int batch           = argc > 3 ? std::atoi(argv[3]) : 1;
    const double seconds      = argc > 4 ? std::atof(argv[4]) : 3.0;
    const int writer_cpu      = argc > 5 ? std::atoi(argv[5]) : 10;
    const int reader_cpu      = argc > 6 ? std::atoi(argv[6]) : 12;
    const bool scan_all       = argc > 7 && std::strcmp(argv[7], "scan") == 0;
    // 核间距缺省 2：本机偶数核在 NUMA 节点 0，间距取 2 可以让所有线程落在同一节点
    const int stride          = argc > 8 ? std::atoi(argv[8]) : 2;
    const uint64_t work_ns    = argc > 9 ? std::strtoull(argv[9], nullptr, 10) : 0;

    if (shards < 1 || payload == 0 || batch < 1 || payload > Channel::kMaxWriteSize ||
        static_cast<std::size_t>(batch) * payload > Ring::kCapacity / 2)
    {
        std::fprintf(stderr, "参数非法：需要 1 <= batch * payload <= 环容量/2，且 payload <= %zu\n",
                     Channel::kMaxWriteSize);
        return 1;
    }

    // 每条环一对 socketpair，fork 前建好；握手在 fork 之后由两边按同一顺序完成
    std::vector<std::array<int, 2>> socks(static_cast<std::size_t>(shards));
    for (auto& sv : socks)
    {
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv.data()) < 0)
        {
            std::perror("socketpair");
            return 1;
        }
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
        // ---- 读进程：N 条环 + N 个读线程 ----
        for (auto& sv : socks)
            ::close(sv[0]);
        ::close(ctrl[0]);
        std::vector<std::unique_ptr<Channel>> channels;
        for (auto& sv : socks)
        {
            auto ch = std::make_unique<Channel>();
            const auto ec = Channel::CreateRingChannel(sv[1], shm::ChannelRole::kServer, ch.get());
            if (ec != shm::ErrorCode::kOk)
            {
                std::fprintf(stderr, "读进程握手失败 i=%zu: %s\n", channels.size(), shm::ErrorCodeName(ec));
                std::_Exit(1);
            }
            channels.push_back(std::move(ch));
        }
        const auto msg_len = static_cast<uint32_t>(payload);
        std::atomic<int> stop{0};
        std::vector<std::thread> threads;
        std::vector<uint64_t> counts(static_cast<std::size_t>(shards), 0);
        for (int i = 0; i < shards; ++i)
        {
            threads.emplace_back([&, i] {
                PinToCpu(reader_cpu + stride * i);
                counts[static_cast<std::size_t>(i)] =
                    ReaderLoop(*channels[static_cast<std::size_t>(i)], msg_len, scan_all, stop, work_ns);
            });
        }
        // 读方收不到"开始"信号，先就位即可；等写进程通知结束后置 stop 并收线程
        char cmd = 0;
        while (::read(ctrl[1], &cmd, 1) == -1 && errno == EINTR)
        {
        }
        stop.store(1, std::memory_order_relaxed);
        for (auto& t : threads)
            t.join();
        uint64_t total = 0;
        for (const auto c : counts)
            total += c;
        (void)::write(ctrl[1], &total, sizeof(total));
        std::_Exit(0);
    }

    // ---- 写进程：N 条环 + N 个写线程 ----
    for (auto& sv : socks)
        ::close(sv[1]);
    ::close(ctrl[1]);
    std::vector<std::unique_ptr<Channel>> channels;
    for (auto& sv : socks)
    {
        auto ch = std::make_unique<Channel>();
        const auto ec = Channel::CreateRingChannel(sv[0], shm::ChannelRole::kClient, ch.get());
        if (ec != shm::ErrorCode::kOk)
        {
            std::fprintf(stderr, "写进程握手失败 i=%zu: %s\n", channels.size(), shm::ErrorCodeName(ec));
            return 1;
        }
        channels.push_back(std::move(ch));
    }
    const auto msg_len = static_cast<uint32_t>(payload);

    // 预热：把每条环的物理页填出来，避免第一次缺页算进计时。
    // 必须用真实包长——读方按 msg_len 取帧，包长不一致会让它永久错位。
    auto warm_buf = std::make_unique<char[]>(payload);
    std::memset(warm_buf.get(), 7, payload);
    for (auto& ch : channels)
        (void)WriterLoop(*ch, warm_buf.get(), msg_len, batch, NowNs() + 200000000ULL);
    // 让读方把预热带走，避免它算进计时窗口
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::vector<std::thread> threads;
    std::vector<uint64_t> counts(static_cast<std::size_t>(shards), 0);
    std::vector<std::unique_ptr<char[]>> buffers(static_cast<std::size_t>(shards));
    const uint64_t start    = NowNs();
    const uint64_t deadline = start + static_cast<uint64_t>(seconds * 1e9);
    for (int i = 0; i < shards; ++i)
    {
        buffers[static_cast<std::size_t>(i)].reset(new char[payload]);
        std::memset(buffers[static_cast<std::size_t>(i)].get(), 'A', payload);
    }
    for (int i = 0; i < shards; ++i)
    {
        threads.emplace_back([&, i] {
            PinToCpu(writer_cpu + stride * i);
            counts[static_cast<std::size_t>(i)] =
                WriterLoop(*channels[static_cast<std::size_t>(i)], buffers[static_cast<std::size_t>(i)].get(),
                           msg_len, batch, deadline);
        });
    }
    for (auto& t : threads)
        t.join();
    const uint64_t elapsed = NowNs() - start;

    char cmd = 1;  // 通知读进程收工
    (void)::write(ctrl[0], &cmd, 1);
    uint64_t read_total = 0;
    while (::read(ctrl[0], &read_total, sizeof(read_total)) == -1 && errno == EINTR)
    {
    }
    ::waitpid(pid, nullptr, 0);

    uint64_t total = 0;
    for (const auto c : counts)
        total += c;
    const double secs = static_cast<double>(elapsed) / 1e9;
    std::printf("shards=%d payload=%zu batch=%d ring=%zuKiB mode=%s work=%lluns  %.3f s\n", shards, payload, batch,
                Ring::kCapacity / 1024, scan_all ? "scan" : "view",
                static_cast<unsigned long long>(work_ns), secs);
    std::printf("  写入 %llu 条 (%.1f 万条/s)，读出 %llu 条，聚合 %.2f GB/s\n",
                static_cast<unsigned long long>(total), static_cast<double>(total) / secs / 1e4,
                static_cast<unsigned long long>(read_total),
                static_cast<double>(total) * static_cast<double>(payload) / secs / 1e9);
    for (int i = 0; i < shards; ++i)
        std::printf("    环 %d: %.2f GB/s\n", i,
                    static_cast<double>(counts[static_cast<std::size_t>(i)]) * static_cast<double>(payload) / secs /
                        1e9);
    return 0;
}
