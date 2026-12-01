#include <shm_ipc/async.hpp>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <unistd.h>
#ifdef SHM_BATCH_TEST_PROTOBUF
#include "chain_bench.pb.h"
#endif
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
struct packet
{
    uint64_t value;
    char payload[1016]{};
};
SHM_IPC_REGISTER_POD(packet, 0x42534e44);
static bool fail_mirror = false, fail_notify = false, count_notify = false;
static unsigned notifications = 0;
static int fail_array_after   = -1;
extern "C" void* __real_mmap(void*, std::size_t, int, int, int, off_t);
extern "C" void* __wrap_mmap(void* p, std::size_t n, int prot, int flags, int fd, off_t offset)
{
    if (fail_mirror && (flags & MAP_FIXED))
    {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return __real_mmap(p, n, prot, flags, fd, offset);
}
extern "C" void* __real__ZnamRKSt9nothrow_t(std::size_t, const std::nothrow_t&);
extern "C" void* __wrap__ZnamRKSt9nothrow_t(std::size_t n, const std::nothrow_t& tag) noexcept
{
    if (fail_array_after >= 0 && !fail_array_after--)
    {
        fail_array_after = -1;
        return nullptr;
    }
    return __real__ZnamRKSt9nothrow_t(n, tag);
}
extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int fd, const void* p, size_t n)
{
    if (count_notify)
        ++notifications;
    if (fail_notify)
    {
        fail_notify = false;
        errno       = EBADF;
        return -1;
    }
    return __real_write(fd, p, n);
}
struct fixture
{
    char path[96];
    shm::io_context context;
    shm::acceptor listener{context};
    shm::connection sender{context}, receiver{context};
    explicit fixture(bool busy = false)
    {
        std::snprintf(path, sizeof(path), "/tmp/shm-batch-send-%d", getpid());
        CHECK(context.set_busy_polling(busy) == E::kOk);
        CHECK(listener.open(shm::endpoint(path)) == E::kOk);
        CHECK(listener.async_accept(receiver, [](E ec) noexcept { CHECK(ec == E::kOk); }) == E::kOk);
        CHECK(sender.async_connect(shm::endpoint(path), [](E ec) noexcept { CHECK(ec == E::kOk); }) == E::kOk);
        CHECK(context.run() == E::kOk && context.restart() == E::kOk);
    }
    ~fixture() { CHECK(listener.close() == E::kOk); }
    template <class F>
    void drain(unsigned count, F verify)
    {
        unsigned received = 0;
        CHECK(receiver.start_receive([&](E ec, shm::message_view view) noexcept -> E {
            if (ec != E::kOk)
            {
                CHECK(ec == E::kCancelled);
                return E::kOk;
            }
            verify(view, received++);
            if (received == count)
                receiver.stop_receive();
            return E::kOk;
        }) == E::kOk);
        CHECK(context.run() == E::kOk && received == count && receiver.readable_bytes() == 0);
        CHECK(context.restart() == E::kOk);
    }
};
struct visible_codec : shm::pod_message_codec<packet>
{
    shm::connection* receiver;
    unsigned fail_at;
    E encode(const packet& p, shm::mutable_buffer out) const noexcept
    {
        CHECK(receiver->readable_bytes() == 0);  // No earlier frame published yet.
        const auto ec = shm::pod_message_codec<packet>::encode(p, out);
        if (ec != E::kOk)
            return ec;
        return p.value == fail_at ? E::kInvalidArgument : E::kOk;
    }
};
static void prefix_and_retry(bool busy)
{
    fixture f(busy);
    std::array<packet, 4> messages{};
    for (unsigned i = 0; i < 4; ++i)
        messages[i].value = i;
    std::size_t sent = 99;
    visible_codec codec{{}, &f.receiver, 2};
    CHECK(f.sender.try_send_messages(codec, messages.data(), messages.size(), sent) == E::kInvalidArgument);
    CHECK(sent == 2 && f.sender.is_open());
    CHECK(f.receiver.readable_bytes() == 2 * (sizeof(packet) + 12));
    f.drain(2, [](shm::message_view v, unsigned i) {
        packet decoded{};
        CHECK(shm::pod_message_codec<packet>{}.decode(v.bytes, decoded) == E::kOk);
        CHECK(v.sequence == i && decoded.value == i);
    });
    const packet* remaining[] = {&messages[2], &messages[3]};
    codec.fail_at             = 99;
    CHECK(f.sender.try_send_messages(codec, remaining, 2, sent) == E::kOk && sent == 2);
    f.drain(2, [](shm::message_view v, unsigned i) {
        packet decoded{};
        CHECK(shm::pod_message_codec<packet>{}.decode(v.bytes, decoded) == E::kOk);
        CHECK(v.sequence == i + 2 && decoded.value == i + 2);
    });
    packet* invalid[] = {&messages[0], nullptr};
    CHECK(f.sender.try_send_messages(invalid, 2, sent) == E::kInvalidArgument && sent == 1);
    f.drain(1, [](shm::message_view v, unsigned) { CHECK(v.sequence == 4); });
    CHECK(f.sender.try_send_messages(static_cast<const packet*>(nullptr), 1, sent) == E::kInvalidArgument && sent == 0);
    codec.fail_at = 0;
    CHECK(f.sender.try_send_messages(codec, messages.data(), 1, sent) == E::kInvalidArgument && sent == 0);
    CHECK(f.sender.is_open() && f.receiver.readable_bytes() == 0);
    codec.fail_at = 99;
    CHECK(f.sender.try_send_messages(codec, messages.data(), 1, sent) == E::kOk && sent == 1);
    f.drain(1, [](shm::message_view v, unsigned) { CHECK(v.sequence == 5); });
}
static void full_ring(bool busy)
{
    fixture f(busy);
    packet p{};
    std::array<const packet*, 10000> messages{};
    messages.fill(&p);
    std::size_t sent = 0;
    CHECK(f.sender.try_send_messages(messages.data(), messages.size(), sent) == E::kWouldBlock);
    const auto prefix = sent;
    CHECK(prefix > 0 && prefix < messages.size());
    CHECK(f.receiver.readable_bytes() == prefix * (sizeof(packet) + 12));
    CHECK(f.sender.try_send_messages(&p, 1, sent) == E::kWouldBlock && sent == 0);
    bool cancelled = false;
    CHECK(f.sender.async_send_message(p, [&](E ec, std::size_t) noexcept {
        CHECK(ec == E::kCancelled);
        cancelled = true;
    }) == E::kOk);
    CHECK(f.sender.try_send_messages(&p, 1, sent) == E::kWouldBlock && sent == 0);
    f.sender.cancel();
    CHECK(f.context.run() == E::kOk && cancelled && f.context.restart() == E::kOk);
    f.drain(static_cast<unsigned>(prefix), [](shm::message_view v, unsigned i) { CHECK(v.sequence == i); });
    CHECK(f.sender.try_send_messages(messages.data() + prefix, messages.size() - prefix, sent) == E::kOk);
    CHECK(sent == messages.size() - prefix);
    f.drain(static_cast<unsigned>(sent),
            [prefix](shm::message_view v, unsigned i) { CHECK(v.sequence == prefix + i); });
}
struct raw_codec
{
    std::size_t encoded_size(const shm::const_buffer& b) const noexcept { return b.size; }
    E encode(const shm::const_buffer& b, shm::mutable_buffer out) const noexcept
    {
        if (b.size && !b.data)
            return E::kInvalidArgument;
        if (b.size)
            std::memcpy(out.data, b.data, b.size);
        return E::kOk;
    }
};
static void ordinary_wrap_and_no_memory()
{
    constexpr std::size_t capacity = 8 * 1024 * 1024;
    std::unique_ptr<char[]> storage(new (std::nothrow) char[capacity / 2]);
    CHECK(storage);
    std::memset(storage.get(), 42, capacity / 2);
    fail_mirror = true;
    fixture f;
    fail_mirror                     = false;
    const shm::const_buffer large[] = {{storage.get(), capacity / 2 - 24}, {storage.get(), capacity / 2 - 24}};
    std::size_t sent                = 0;
    CHECK(f.sender.try_send_messages(raw_codec{}, large, 2, sent) == E::kOk && sent == 2);
    f.drain(2, [](shm::message_view v, unsigned i) { CHECK(v.sequence == i && v.bytes.size == capacity / 2 - 24); });
    // Writer is now 32 bytes before the tail: first 24-byte frame fits,
    // second crosses the tail and needs an allocating staging buffer.
    const shm::const_buffer small[] = {{storage.get(), 16}, {storage.get(), 16}};
    fail_array_after                = 0;
    CHECK(f.sender.try_send_messages(raw_codec{}, small, 2, sent) == E::kNoMemory && sent == 1);
    CHECK(f.sender.is_open() && f.receiver.readable_bytes() == 24);
    f.drain(1, [](shm::message_view v, unsigned) { CHECK(v.sequence == 2 && v.bytes.size == 16); });
    CHECK(f.sender.try_send_messages(raw_codec{}, small + 1, 1, sent) == E::kOk && sent == 1);
    f.drain(1, [](shm::message_view v, unsigned) {
        CHECK(v.sequence == 3 && v.bytes.size == 16);
        for (std::size_t i = 0; i < v.bytes.size; ++i)
            CHECK(static_cast<const char*>(v.bytes.data)[i] == 42);
    });
    const shm::const_buffer oversize{storage.get(), capacity / 2};
    CHECK(f.sender.try_send_messages(raw_codec{}, &oversize, 1, sent) == E::kInvalidArgument && sent == 0);
    CHECK(f.sender.is_open());
    const shm::const_buffer empty{nullptr, 0};
    CHECK(f.sender.try_send_messages(raw_codec{}, &empty, 1, sent) == E::kOk && sent == 1);
    f.drain(1, [](shm::message_view v, unsigned) { CHECK(v.sequence == 4 && v.bytes.size == 0); });
}
static void notification(bool fail)
{
    fixture f;
    shm::steady_timer timer(f.context);
    CHECK(f.receiver.start_receive([](E ec, shm::message_view) noexcept -> E {
        CHECK(ec == E::kCancelled);
        return E::kOk;
    }) == E::kOk);
    timer.expires_after(std::chrono::milliseconds(1));
    CHECK(timer.async_wait([&](E ec) noexcept { CHECK(ec == E::kOk && f.context.stop() == E::kOk); }) == E::kOk);
    CHECK(f.context.run() == E::kOk && f.context.restart() == E::kOk);
    std::array<packet, 4> messages{};
    std::size_t sent = 0;
    notifications    = 0;
    count_notify     = true;
    fail_notify      = fail;
    const auto ec    = f.sender.try_send_messages(messages.data(), messages.size(), sent);
    count_notify     = false;
    CHECK(ec == (fail ? E::kSystem : E::kOk) && sent == 4 && notifications == 1 && !fail_notify);
    CHECK(f.receiver.readable_bytes() == 4 * (sizeof(packet) + 12));
    CHECK(f.sender.is_open() != fail);
    f.receiver.stop_receive();
    CHECK(f.context.run() == E::kOk);
}
#ifdef SHM_BATCH_TEST_PROTOBUF
static void protobuf_batch()
{
    fixture f(true);
    std::array<chain_bench_pb::Rpc, 16> messages;
    std::array<chain_bench_pb::Rpc*, 16> pointers{};
    for (unsigned i = 0; i < messages.size(); ++i)
    {
        messages[i].set_sequence(i);
        pointers[i] = &messages[i];
    }
    std::size_t sent = 0;
    CHECK(f.sender.try_send_messages(shm::protobuf_message_codec<chain_bench_pb::Rpc>{}, pointers.data(),
                                     pointers.size(), sent) == E::kOk);
    CHECK(sent == messages.size());
    CHECK(f.sender.try_send_messages(shm::protobuf_message_codec<chain_bench_pb::Rpc>{}, messages.data(),
                                     messages.size(), sent) == E::kOk);
    CHECK(sent == messages.size());
    f.drain(static_cast<unsigned>(2 * sent), [](shm::message_view view, unsigned i) {
        chain_bench_pb::Rpc parsed;
        CHECK(parsed.ParseFromArray(view.bytes.data, static_cast<int>(view.bytes.size)));
        CHECK(parsed.has_sequence() && parsed.sequence() == i % 16 && view.sequence == i);
    });
}
#endif
int main()
{
    shm::io_context context;
    shm::connection unopened(context);
    std::size_t sent = 99;
    CHECK(unopened.try_send_messages(static_cast<const packet*>(nullptr), 0, sent) == E::kOk && sent == 0);
    packet p{};
    CHECK(unopened.try_send_messages(&p, 1, sent) == E::kNotInitialized && sent == 0);
    prefix_and_retry(false);
    prefix_and_retry(true);
    full_ring(false);
    full_ring(true);
    ordinary_wrap_and_no_memory();
    notification(false);
    notification(true);
#ifdef SHM_BATCH_TEST_PROTOBUF
    protobuf_batch();
#endif
    std::puts("PASS: batch send, partial commit/retry, capacity, wrap/allocation, notification and ownership");
}
