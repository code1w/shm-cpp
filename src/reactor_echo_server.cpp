// readiness 模型的回显服务端示例。
//
// 用法：./reactor_echo_server [socket 路径] [busy] [统计窗口秒数]
//   busy = 1 时服务端持续轮询，不进入 poll 等待。
//   给出统计窗口秒数时，退出前按该长度的尾部窗口输出自身 CPU 利用率，
//   与 bench_reactor_echo 的测量阶段对齐（整段平均会被客户端的调速阶段拉偏）。
//
// 注意容器选择：Connection 内部持有侵入式注册的 Channel，被移动时会自动从
// Reactor 注销。放进会扩容移动元素的容器（std::vector）后必须重新 Attach；
// 这里用 std::deque，它在 push_back 时不移动已有元素。
// 回显把接收环的 MessageView 直接写进发送环的预留空间，整批只通知一次。
#include <shm_ipc/acceptor.h>
#include <shm_ipc/connection.h>
#include <shm_ipc/reactor.h>

#include <array>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>

namespace {
// SIGTERM / SIGINT 只置标志：让主循环正常退出，Acceptor 析构时才会删除路径。
volatile sig_atomic_t g_stopped = 0;
void Stop(int)
{
    g_stopped = 1;
}

uint64_t NowNs() noexcept
{
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t CpuTimeNs() noexcept
{
    timespec ts{};
    ::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}
}  // namespace

int main(int argc, char** argv)
{
    const char* path        = argc > 1 ? argv[1] : "/tmp/shm-reactor-echo.socket";
    const bool busy         = argc > 2 && std::atoi(argv[2]) == 1;
    const double cpu_window = argc > 3 ? std::atof(argv[3]) : 0.0;

    shm::Reactor reactor;
    shm::Acceptor acceptor;
    auto ec = acceptor.Open(shm::Endpoint(path));
    if (ec != shm::ErrorCode::kOk)
    {
        std::fprintf(stderr, "listen %s: %s\n", path, shm::ErrorCodeName(ec));
        return 1;
    }
    acceptor.Attach(reactor);
    ::signal(SIGINT, Stop);
    ::signal(SIGTERM, Stop);

    std::deque<shm::Connection> peers;
    std::array<shm::MessageView, 256> views{};
    // 每 100 ms 记一个 (墙钟, CPU) 快照，退出时取尾部窗口算利用率。
    std::array<std::pair<uint64_t, uint64_t>, 128> snaps{};
    std::size_t snap_count = 0, snap_next = 0;
    const uint64_t wall0 = NowNs();
    uint64_t next_snap   = wall0 + 100000000ULL;
    while (!g_stopped)
    {
        // 没有连接时阻塞等待 accept；有连接后 busy 模式纯自旋，
        // 快路径只读写共享内存，不产生任何系统调用。
        if (peers.empty())
        {
            if (reactor.Wait(-1) != shm::ErrorCode::kOk || g_stopped)
                break;
            if (!acceptor.ReadReady())
                continue;
            shm::Connection peer;
            const auto accepted = acceptor.TryAccept(&peer);
            if (accepted != shm::ErrorCode::kOk && accepted != shm::ErrorCode::kWouldBlock)
            {
                std::fprintf(stderr, "accept: %s\n", shm::ErrorCodeName(accepted));
                break;
            }
            if (accepted == shm::ErrorCode::kOk)
            {
                peer.Attach(reactor);
                peers.push_back(std::move(peer));
            }
            continue;
        }

        bool progress = false;
        for (auto& peer : peers)
        {
            if (!peer.HandshakeDone())
            {
                // 握手由就绪驱动：等待期间本进程无事可做，直接阻塞等。
                const auto state = peer.Progress();
                if (state == shm::ErrorCode::kNotInitialized)
                    (void)reactor.Wait(1);
                else if (state == shm::ErrorCode::kOk && busy)
                    peer.SetBusyPolling(true);  // 只在握手完成时声明一次
                progress = true;
                continue;
            }
            // 批量收割：一次 Peek、循环解析、一次 CommitRead。
            std::size_t count  = 0;
            const auto drained = peer.TryReceiveBatch(views.data(), views.size(), &count);
            progress           = progress || count > 0;
            // 回显只需要一次拷贝：接收环 → 发送环。两个方向是不同的 memfd，
            // 对端无法直接读接收环；views 本身不经过中间缓冲区。
            std::size_t echoed = 0;
            for (; echoed < count; ++echoed)
            {
                if (views[echoed].bytes.size == 0)
                {
                    if (peer.TrySend(views[echoed].bytes) == shm::ErrorCode::kOk)
                        continue;
                    break;
                }
                shm::MutableBuffer frame{};
                const auto reserved = peer.ReserveSend(views[echoed].bytes.size, &frame);
                if (reserved == shm::ErrorCode::kOk)
                {
                    std::memcpy(frame.data, views[echoed].bytes.data, views[echoed].bytes.size);
                    if (peer.CommitSendDeferred() != shm::ErrorCode::kOk)
                        break;
                    continue;
                }
                // 非镜像映射下跨环尾无法连续预留：退回两段式写入路径。
                if (reserved == shm::ErrorCode::kWouldBlock && peer.TrySend(views[echoed].bytes) == shm::ErrorCode::kOk)
                    continue;
                break;
            }
            // 整批只发布并唤醒一次：逐帧 CommitSendDeferred() 只推进写位置。
            if (echoed > 0 && peer.NotifyPeer() != shm::ErrorCode::kOk)
                peer.Close();
            if (echoed != count)
                peer.Close();
            if (drained != shm::ErrorCode::kOk && drained != shm::ErrorCode::kWouldBlock)
                peer.Close();
        }
        if (g_stopped)
            break;
        // 非 busy 模式下本轮没有收到任何消息，才阻塞等待对端写入。
        if (!busy && !progress)
            (void)reactor.Wait(-1);

        // 回收已经终止的连接；握手进行中的连接不能按 IsOpen 判断。
        for (auto it = peers.begin(); it != peers.end();)
        {
            if (it->Closed())
                it = peers.erase(it);
            else
                ++it;
        }
        const auto wall = NowNs();
        if (wall >= next_snap)
        {
            snaps[snap_next] = {wall, CpuTimeNs()};
            snap_next        = (snap_next + 1) % snaps.size();
            if (snap_count < snaps.size())
                ++snap_count;
            next_snap = wall + 100000000ULL;
        }
    }

    if (cpu_window > 0.0)
    {
        const auto wall_now = NowNs();
        const auto cpu_now  = CpuTimeNs();
        const auto want     = wall_now > static_cast<uint64_t>(cpu_window * 1e9)
                                  ? wall_now - static_cast<uint64_t>(cpu_window * 1e9)
                                  : wall0;
        uint64_t from_wall = wall0, from_cpu = 0;
        for (std::size_t i = 0; i < snap_count; ++i)
        {
            if (snaps[i].first <= want && snaps[i].first >= from_wall)
            {
                from_wall = snaps[i].first;
                from_cpu  = snaps[i].second;
            }
        }
        const double window = static_cast<double>(wall_now - from_wall) / 1e9;
        std::printf("{\"role\":\"server\",\"seconds\":%.3f,\"cpu_pct\":%.1f}\n", window,
                    window > 0.0 ? static_cast<double>(cpu_now - from_cpu) / 1e9 / window * 100.0 : 0.0);
        std::fflush(stdout);
    }
}
