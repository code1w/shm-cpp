// readiness 模型的回显客户端示例。
//
// 用法：./reactor_echo_client [socket 路径] [消息条数]
// 发送通过 ReserveSend 直接写进环内预留空间，接收直接在 MessageView 上校验，
// payload 不经过栈上的中间缓冲区。
#include <shm_ipc/connection.h>
#include <shm_ipc/reactor.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../bench/echo_message.h"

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

    // 与 PodMessageCodec<EchoMessage> 相同的 payload 布局：
    // [tag u32][sequence u64][payload 1016B]，共 1028 字节。
    constexpr std::size_t kTagSize        = sizeof(uint32_t);
    constexpr std::size_t kSequenceOffset = kTagSize;
    constexpr std::size_t kPayloadOffset  = kSequenceOffset + sizeof(EchoMessage::sequence);
    constexpr std::size_t kPayloadSize    = kTagSize + sizeof(EchoMessage);
    constexpr uint32_t kEchoTag           = shm::TypeTag<EchoMessage>::value;

    uint64_t sent = 0, received = 0;
    while (received < messages)
    {
        // 一条 RPC 只允许一条在途消息：发送下一条前先等上一条回声，
        // 这样 sequence 校验才有明确的对应关系。
        if (sent == received && sent < messages)
        {
            shm::ErrorCode send_ec = shm::ErrorCode::kWouldBlock;
            shm::MutableBuffer frame{};
            const auto reserved = peer.ReserveSend(kPayloadSize, &frame);
            if (reserved == shm::ErrorCode::kOk)
            {
                // 直接写进写环的预留空间，省掉“栈上 EchoMessage → 环”的一次 memcpy。
                auto* out = static_cast<char*>(frame.data);
                std::memcpy(out, &kEchoTag, sizeof(kEchoTag));
                std::memcpy(out + kSequenceOffset, &sent, sizeof(sent));
                std::memset(out + kPayloadOffset, 42, sizeof(EchoMessage::payload));
                send_ec = peer.CommitSend();
            }
            else if (reserved == shm::ErrorCode::kWouldBlock)
            {
                // 非镜像映射下帧可能跨环尾，ReserveSend 无法连续预留；退回拷贝路径。
                EchoMessage fallback{};
                fallback.sequence = sent;
                std::memset(fallback.payload, 42, sizeof(fallback.payload));
                send_ec = peer.TrySend(fallback);
            }
            else
            {
                send_ec = reserved;
            }
            if (send_ec == shm::ErrorCode::kOk)
            {
                ++sent;
                continue;
            }
            if (send_ec != shm::ErrorCode::kWouldBlock)
            {
                std::fprintf(stderr, "send: %s\n", shm::ErrorCodeName(send_ec));
                return 1;
            }
        }

        shm::MessageView view;
        const auto received_ec = peer.TryReceive(&view);
        if (received_ec == shm::ErrorCode::kOk)
        {
            // 零拷贝校验：直接在 ring 视图上读 tag 与 sequence，
            // 不把约 1 KiB 的 payload 拷贝到栈上。
            uint32_t tag      = 0;
            uint64_t sequence = 0;
            const auto* bytes = static_cast<const char*>(view.bytes.data);
            if (view.bytes.size == kPayloadSize)
            {
                std::memcpy(&tag, bytes, sizeof(tag));
                std::memcpy(&sequence, bytes + kSequenceOffset, sizeof(sequence));
            }
            if (view.bytes.size != kPayloadSize || tag != kEchoTag || sequence != received)
            {
                std::fprintf(stderr, "protocol error\n");
                return 1;
            }
            ++received;
            continue;
        }
        if (received_ec != shm::ErrorCode::kWouldBlock)
        {
            std::fprintf(stderr, "receive: %s\n", shm::ErrorCodeName(received_ec));
            return 1;
        }
        (void)reactor.Wait(-1);
    }
    peer.Close();
    std::printf("completed %llu echo RPCs\n", static_cast<unsigned long long>(received));
    return 0;
}
