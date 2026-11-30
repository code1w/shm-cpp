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
        CHECK(server.async_receive_message([&](E result, shm::message_view message) noexcept {
            CHECK(result == E::kOk);
            CHECK(server.async_send(message.bytes, [](E sent, std::size_t) noexcept { CHECK(sent == E::kOk); }) ==
                  E::kOk);
        }) == E::kOk);
    }) == E::kOk);
    CHECK(client.async_connect(shm::endpoint(path), [&](E ec) noexcept {
        CHECK(ec == E::kOk);
        CHECK(client.async_send_message(shm::protobuf_message_codec<chain_bench_pb::Rpc>{}, outgoing,
                                        [&](E result, std::size_t bytes) noexcept {
                                            CHECK(result == E::kOk && bytes == outgoing.ByteSizeLong());
                                        }) == E::kOk);
        CHECK(client.async_receive_message([&](E result, shm::message_view message) noexcept {
            CHECK(result == E::kOk && message.bytes.size == outgoing.ByteSizeLong());
            CHECK(parsed.ParseFromArray(message.bytes.data, static_cast<int>(message.bytes.size)));
            CHECK(parsed.sequence() == outgoing.sequence());
            completed = true;
        }) == E::kOk);
    }) == E::kOk);
    CHECK(context.run() == E::kOk && completed);
    CHECK(listener.close() == E::kOk);
    std::puts("PASS: native asynchronous Protobuf direct encoding and borrowed echo");
}
