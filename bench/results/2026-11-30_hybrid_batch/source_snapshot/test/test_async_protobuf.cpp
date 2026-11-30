#include <shm_ipc/async.hpp>
#include "chain_bench.pb.h"
#include <cstdio>
#include <cstdlib>
#include <unistd.h>

using E = shm::ErrorCode;
#define CHECK(x)                                                 \
    do                                                           \
    {                                                            \
        if (!(x))                                                \
        {                                                        \
            std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); \
            std::abort();                                        \
        }                                                        \
    } while (0)
int main()
{
    char path[80];
    std::snprintf(path, sizeof(path), "/tmp/shm-async-protobuf-%d", getpid());
    shm::io_context context;
    shm::acceptor listener(context);
    shm::connection server(context), client(context);
    chain_bench_pb::Rpc outgoing, parsed;
    // A scalar-only message avoids introducing application-side allocating
    // storage; transport writes its real Protobuf encoding directly to the ring.
    outgoing.set_sequence(1234567);
    bool completed = false;
    CHECK(listener.open(shm::endpoint(path)) == E::kOk);
    CHECK(listener.async_accept(server, [&](E ec) noexcept {
        CHECK(ec == E::kOk);
        CHECK(server.start_receive([&](E result, shm::message_view message) noexcept -> E {
            if (result != E::kOk)
            {
                CHECK(result == E::kCancelled);
                return E::kOk;
            }
            CHECK(server.try_send(message.bytes) == E::kOk);
            server.stop_receive();
            return E::kOk;
        }) == E::kOk);
    }) == E::kOk);
    CHECK(client.async_connect(shm::endpoint(path), [&](E ec) noexcept {
        CHECK(ec == E::kOk);
        CHECK(client.start_receive([&](E result, shm::message_view message) noexcept -> E {
            if (result != E::kOk)
            {
                CHECK(result == E::kCancelled);
                return E::kOk;
            }
            CHECK(message.bytes.size == outgoing.ByteSizeLong());
            CHECK(parsed.ParseFromArray(message.bytes.data, static_cast<int>(message.bytes.size)));
            CHECK(parsed.sequence() == outgoing.sequence());
            completed = true;
            client.stop_receive();
            return E::kOk;
        }) == E::kOk);
        CHECK(client.try_send_message(shm::protobuf_message_codec<chain_bench_pb::Rpc>{}, outgoing) == E::kOk);
    }) == E::kOk);
    CHECK(context.run() == E::kOk && completed);
    CHECK(listener.close() == E::kOk);
    std::puts("PASS: asynchronous control, persistent Protobuf receive, direct encoding and borrowed echo");
}
