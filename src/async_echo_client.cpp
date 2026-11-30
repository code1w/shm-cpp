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
    bool failed = false, sending = false, reply_ready = false;
    explicit client(shm::io_context& context, uint64_t messages) noexcept : peer(context), limit(messages) {}
    void failure(shm::ErrorCode ec) noexcept
    {
        std::fprintf(stderr, "echo: %s\n", shm::ErrorCodeName(ec));
        failed = true;
        peer.close();
    }
    void send() noexcept
    {
        outgoing.sequence    = count;
        reply_ready          = false;
        const auto immediate = peer.try_send_message(outgoing);
        if (immediate == shm::ErrorCode::kOk)
            return;
        if (immediate != shm::ErrorCode::kWouldBlock)
        {
            failure(immediate);
            return;
        }
        sending       = true;
        const auto ec = peer.async_send_message(outgoing, [this](shm::ErrorCode result, std::size_t) noexcept {
            sending = false;
            if (failed)
                return;
            if (result != shm::ErrorCode::kOk)
            {
                failure(result);
                return;
            }
            next();
        });
        if (ec != shm::ErrorCode::kOk)
        {
            sending = false;
            failure(ec);
        }
    }
    void next() noexcept
    {
        if (failed || sending || !reply_ready)
            return;
        if (count < limit)
            send();
        else
            peer.close();
    }
    void receive() noexcept
    {
        const auto ec = peer.start_receive(
            incoming, [this](shm::ErrorCode result, const AsyncEchoMessage& message) noexcept -> shm::ErrorCode {
                if (failed)
                    return shm::ErrorCode::kOk;
                if (result != shm::ErrorCode::kOk)
                {
                    if (result == shm::ErrorCode::kCancelled && count == limit)
                        return shm::ErrorCode::kOk;
                    failure(result);
                    return shm::ErrorCode::kOk;
                }
                if (message.sequence != count ||
                    std::memcmp(outgoing.payload, message.payload, sizeof(outgoing.payload)))
                {
                    failure(shm::ErrorCode::kProtocol);
                    return shm::ErrorCode::kProtocol;
                }
                ++count;
                reply_ready = true;
                next();
                return shm::ErrorCode::kOk;
            });
        if (ec != shm::ErrorCode::kOk)
            failure(ec);
        else
            send();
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
                                                      client.receive();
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
