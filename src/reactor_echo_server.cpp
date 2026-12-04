// readiness 模型的回显服务端示例。
//
// 用法：./reactor_echo_server [socket 路径] [busy]
//   busy = 1 时服务端持续轮询，不进入 poll 等待。
//
// 注意容器选择：Connection 内部持有侵入式注册的 Channel，被移动时会自动从
// Reactor 注销。放进会扩容移动元素的容器（std::vector）后必须重新 Attach；
// 这里用 std::deque，它在 push_back 时不移动已有元素。
#include <shm_ipc/acceptor.hpp>
#include <shm_ipc/connection.hpp>
#include <shm_ipc/reactor.hpp>

#include <array>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <deque>

namespace {
// SIGTERM / SIGINT 只置标志：让主循环正常退出，Acceptor 析构时才会删除路径。
volatile sig_atomic_t g_stopped = 0;
void Stop(int)
{
    g_stopped = 1;
}
}  // namespace

int main(int argc, char** argv)
{
    const char* path = argc > 1 ? argv[1] : "/tmp/shm-reactor-echo.socket";
    const bool busy  = argc > 2 && std::atoi(argv[2]) == 1;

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
            for (std::size_t i = 0; i < count; ++i)
            {
                if (peer.TrySend(views[i].bytes) != shm::ErrorCode::kOk)
                    peer.Close();
            }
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
    }
}
