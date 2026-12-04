// readiness 模型的回显客户端示例。
//
// 用法：./reactor_echo_client [socket 路径] [消息条数]
#include <shm_ipc/connection.hpp>
#include <shm_ipc/reactor.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../bench/echo_message.hpp"

int main(int argc, char** argv)
{
    const char* path      = argc > 1 ? argv[1] : "/tmp/shm-reactor-echo.socket";
    const auto messages   = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 10;
    const char* server_ip = nullptr;
    (void)server_ip;

    shm::Reactor reactor;
    shm::Connection peer;
    auto ec = peer.Connect(shm::Endpoint(path));
    if (ec != shm::ErrorCode::kOk)
    {
        std::fprintf(stderr, "connect: %s\n", shm::ErrorCodeName(ec));
        return 1;
    }
    peer.Attach(reactor);

    // 握手由 Reactor 驱动：每次就绪推进一次。
    for (int i = 0; i < 2000 && !peer.HandshakeDone(); ++i)
    {
        const auto progressed = peer.Progress();
        if (progressed != shm::ErrorCode::kOk && progressed != shm::ErrorCode::kNotInitialized)
        {
            std::fprintf(stderr, "handshake: %s\n", shm::ErrorCodeName(progressed));
            return 1;
        }
        (void)reactor.Wait(1);
    }
    if (!peer.HandshakeDone())
    {
        std::fprintf(stderr, "handshake did not complete\n");
        return 1;
    }

    EchoMessage outgoing{};
    std::memset(outgoing.payload, 42, sizeof(outgoing.payload));
    uint64_t completed = 0;
    while (completed < messages)
    {
        if (completed + 1 <= messages && peer.WritableBytes() > sizeof(outgoing) + 16)
        {
            outgoing.sequence = completed;
            if (peer.TrySend(outgoing) == shm::ErrorCode::kOk)
            {
                ++completed;
                continue;
            }
        }
        shm::MessageView view;
        const auto received = peer.TryReceive(&view);
        if (received == shm::ErrorCode::kOk)
        {
            EchoMessage incoming;
            if (shm::PodMessageCodec<EchoMessage>{}.Decode(view.bytes, incoming) != shm::ErrorCode::kOk ||
                incoming.sequence != completed - 1)
            {
                std::fprintf(stderr, "protocol error\n");
                return 1;
            }
            if (completed == messages)
                break;
            continue;
        }
        if (received != shm::ErrorCode::kWouldBlock)
        {
            std::fprintf(stderr, "receive: %s\n", shm::ErrorCodeName(received));
            return 1;
        }
        (void)reactor.Wait(-1);
    }
    peer.Close();
    std::printf("completed %llu echo RPCs\n", static_cast<unsigned long long>(completed));
    return 0;
}
