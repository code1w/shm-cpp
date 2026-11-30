#include <shm_ipc/async.hpp>
#include <cstdio>
#include <cstdlib>
#include "async_echo_message.hpp"

namespace {
struct client
{
    shm::connection peer;
    AsyncEchoMessage outgoing{}, incoming{};
    uint64_t count = 0, limit;
    bool failed    = false;
    explicit client(shm::io_context& context, uint64_t messages) noexcept : peer(context), limit(messages) {}
    void failure(shm::ErrorCode ec) noexcept
    {
        std::fprintf(stderr, "echo: %s\n", shm::ErrorCodeName(ec));
        failed = true;
        peer.close();
    }
    void send() noexcept
    {
        outgoing.sequence = count;
        const auto ec     = peer.async_send_message(outgoing, [this](shm::ErrorCode result, std::size_t) noexcept {
            if (result != shm::ErrorCode::kOk)
            {
                failure(result);
                return;
            }
            receive();
        });
        if (ec != shm::ErrorCode::kOk)
            failure(ec);
    }
    void receive() noexcept
    {
        const auto ec = peer.async_receive_message(incoming, [this](shm::ErrorCode result) noexcept {
            if (result != shm::ErrorCode::kOk)
            {
                failure(result);
                return;
            }
            if (incoming.sequence != count || std::memcmp(outgoing.payload, incoming.payload, sizeof(outgoing.payload)))
            {
                failure(shm::ErrorCode::kProtocol);
                return;
            }
            if (++count < limit)
                send();
            else
                peer.close();
        });
        if (ec != shm::ErrorCode::kOk)
            failure(ec);
    }
};
}  // namespace
int main(int argc, char** argv)
{
    const auto messages = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 10;
    if (!messages)
        return 2;
    shm::io_context context;
    client client(context, messages);
    const auto ec = client.peer.async_connect(shm::endpoint(argc > 1 ? argv[1] : "/tmp/shm-async-echo.socket"),
                                              [&](shm::ErrorCode result) noexcept {
                                                  if (result == shm::ErrorCode::kOk)
                                                      client.send();
                                                  else
                                                      client.failure(result);
                                              });
    if (ec != shm::ErrorCode::kOk)
    {
        client.failure(ec);
        return 1;
    }
    const auto run = context.run();
    if (run != shm::ErrorCode::kOk || client.failed)
        return 1;
    std::printf("completed %llu echo RPCs\n", static_cast<unsigned long long>(client.count));
}
