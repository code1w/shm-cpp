#include <shm_ipc/async.hpp>
#include <array>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#ifdef SHM_ECHO_DECODE_REPLY
#include "async_echo_message.hpp"
#endif

namespace {
shm::io_context* signal_context = nullptr;
volatile sig_atomic_t stopping  = 0;
void stop(int)
{
    stopping = 1;
    if (signal_context)
    {
        const auto ec = signal_context->Stop();
        if (ec != shm::ErrorCode::kOk)
            stopping = 2;
    }
}

struct session
{
    shm::connection peer;
    shm::steady_timer retry;
    uint64_t generation     = 0;
    bool retry_pending      = false;
    shm::acceptor* listener = nullptr;
#ifdef SHM_ECHO_DECODE_REPLY
    AsyncEchoMessage decoded{};
#endif
    explicit session(shm::io_context& context) noexcept : peer(context), retry(context) {}
    void accept() noexcept
    {
        if (stopping)
            return;
        const auto ec = listener->AsyncAccept(peer, [this](shm::ErrorCode result) noexcept {
            if (stopping)
                return;
            if (result == shm::ErrorCode::kOk)
                receive();
            else
            {
                peer.Close();
                accept();
            }
        });
        if (ec != shm::ErrorCode::kOk)
            failure(ec);
    }
    void receive() noexcept
    {
        ++generation;
        const auto ec =
            peer.StartReceive([this](shm::ErrorCode result, shm::message_view message) noexcept -> shm::ErrorCode {
                if (stopping)
                    return shm::ErrorCode::kOk;
                if (result != shm::ErrorCode::kOk)
                {
                    ++generation;
                    retry.Cancel();
                    retry_pending = false;
                    peer.Close();
                    accept();
                    return shm::ErrorCode::kOk;
                }
                const auto sent = reply(message);
                if (sent == shm::ErrorCode::kWouldBlock)
                {
                    // The frame is not consumed. Retry it after write-side space
                    // becomes available, without keeping a borrowed pointer.
                    if (!retry_pending)
                    {
                        retry_pending = true;
                        retry.ExpiresAfter(std::chrono::milliseconds(1));
                        const auto current = generation;
                        const auto waiting = retry.AsyncWait([this, current](shm::ErrorCode result) noexcept {
                            if (stopping || current != generation)
                                return;
                            retry_pending = false;
                            if (result != shm::ErrorCode::kOk)
                            {
                                if (result != shm::ErrorCode::kCancelled)
                                    failure(result);
                                return;
                            }
                            if (!peer.IsOpen())
                                return;
                            const auto resumed = peer.ResumeReceive();
                            if (resumed != shm::ErrorCode::kOk)
                                failure(resumed);
                        });
                        if (waiting != shm::ErrorCode::kOk)
                        {
                            retry_pending = false;
                            failure(waiting);
                            return waiting;
                        }
                    }
                    return shm::ErrorCode::kWouldBlock;
                }
                if (sent != shm::ErrorCode::kOk)
                    failure(sent);
                return sent;
            });
        if (ec != shm::ErrorCode::kOk)
            failure(ec);
    }
    shm::ErrorCode reply(shm::message_view message) noexcept
    {
#ifdef SHM_ECHO_DECODE_REPLY
        // Reuse one POD object across callbacks instead of decoding per message.
        const auto decoded_result = shm::pod_message_codec<AsyncEchoMessage>{}.Decode(message.bytes, decoded);
        if (decoded_result != shm::ErrorCode::kOk)
            return decoded_result;
        return peer.TrySendMessage(decoded);
#else
        return peer.TrySend(message.bytes);
#endif
    }
    void failure(shm::ErrorCode ec) noexcept
    {
        std::fprintf(stderr, "echo session: %s\n", shm::ErrorCodeName(ec));
        stopping           = 2;
        const auto stopped = peer.GetExecutor().Context().Stop();
        if (stopped != shm::ErrorCode::kOk)
            stopping = 2;
    }
};
}  // namespace

int main(int argc, char** argv)
{
    shm::io_context context;
    const auto configured = context.SetBusyPolling(argc > 2 && std::atoi(argv[2]) != 0);
    if (configured != shm::ErrorCode::kOk)
        return 2;
    shm::acceptor listener(context);
    const shm::endpoint local(argc > 1 ? argv[1] : "/tmp/shm-async-echo.socket");
    auto ec = listener.Open(local);
    if (ec != shm::ErrorCode::kOk)
    {
        std::fprintf(stderr, "listen: %s\n", shm::ErrorCodeName(ec));
        return 1;
    }
    // A bounded set of sessions keeps accepts and handshakes independent.
    std::array<session, 4> sessions{{session(context), session(context), session(context), session(context)}};
    signal_context = &context;
    ::signal(SIGINT, stop);
    ::signal(SIGTERM, stop);
    for (auto& session : sessions)
    {
        session.listener = &listener;
        session.accept();
    }
    std::printf("listening on %s\n", local.Path());
    std::fflush(stdout);
    ec                = context.Run();
    const bool failed = stopping == 2;
    stopping          = 1;
    const auto closed = listener.Close();
    for (auto& session : sessions)
    {
        session.peer.Close();
        session.retry.Cancel();
    }
    const auto restart = context.Restart();
    const auto drained = restart == shm::ErrorCode::kOk ? context.Run() : restart;
    signal_context     = nullptr;
    return !failed && ec == shm::ErrorCode::kOk && closed == shm::ErrorCode::kOk && drained == shm::ErrorCode::kOk ? 0
                                                                                                                   : 1;
}
