#include <shm_ipc/async.hpp>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <optional>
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
struct packet
{
    uint64_t sequence;
    char bytes[1016];
};
SHM_IPC_REGISTER_POD(packet, 0x42415443);
static int fail_after   = -1;
static bool fail_mirror = false;
extern "C" void* __real__ZnwmRKSt9nothrow_t(std::size_t, const std::nothrow_t&);
extern "C" void* __wrap__ZnwmRKSt9nothrow_t(std::size_t n, const std::nothrow_t& tag) noexcept
{
    if (fail_after >= 0 && !fail_after--)
    {
        fail_after = -1;
        return nullptr;
    }
    return __real__ZnwmRKSt9nothrow_t(n, tag);
}
extern "C" void* __real_mmap(void*, std::size_t, int, int, int, off_t);
extern "C" void* __wrap_mmap(void* address, std::size_t n, int prot, int flags, int fd, off_t offset)
{
    if (fail_mirror && (flags & MAP_FIXED))
    {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return __real_mmap(address, n, prot, flags, fd, offset);
}
struct fixture
{
    char path[96];
    shm::io_context context;
    shm::acceptor listener{context};
    shm::connection sender{context}, receiver{context};
    explicit fixture(bool busy = false)
    {
        std::snprintf(path, sizeof(path), "/tmp/shm-batch-test-%d", getpid());
        CHECK(context.set_busy_polling(busy) == E::kOk);
        CHECK(listener.open(shm::endpoint(path)) == E::kOk);
        CHECK(listener.async_accept(receiver, [](E ec) noexcept { CHECK(ec == E::kOk); }) == E::kOk);
        CHECK(sender.async_connect(shm::endpoint(path), [](E ec) noexcept { CHECK(ec == E::kOk); }) == E::kOk);
        CHECK(context.run() == E::kOk && context.restart() == E::kOk);
    }
    ~fixture() { CHECK(listener.close() == E::kOk); }
    void send(unsigned n)
    {
        packet p{};
        std::memset(p.bytes, 42, sizeof(p.bytes));
        for (unsigned i = 0; i < n; ++i)
        {
            p.sequence = i;
            CHECK(sender.try_send_message(p) == E::kOk);
        }
    }
};

static void batch_commit(bool busy)
{
    fixture f(busy);
    int delivered = 0, terminal = 0;
    constexpr uint64_t frame_size = sizeof(packet) + sizeof(uint32_t) + sizeof(shm::MsgHeader);
    CHECK(f.receiver.start_receive([&](E ec, shm::message_view view) noexcept -> E {
        if (ec != E::kOk)
        {
            CHECK(ec == E::kCancelled);
            ++terminal;
            CHECK(f.receiver.readable_bytes() == 0);
            return E::kOk;
        }
        CHECK(view.sequence == static_cast<uint32_t>(delivered));
        // All 64 callbacks see the same uncommitted snapshot. Read space is
        // released once after the entire batch, rather than after each frame.
        CHECK(f.receiver.readable_bytes() == 64 * frame_size);
        if (++delivered == 64)
            f.receiver.stop_receive();
        return E::kOk;
    }) == E::kOk);
    CHECK(f.receiver.start_receive([](E, shm::message_view) noexcept -> E { return E::kOk; }) == E::kInvalidArgument);
    CHECK(f.receiver.async_receive_message([](E, shm::message_view) noexcept {}) == E::kInvalidArgument);
    f.send(64);
    CHECK(delivered == 0);
    fail_after              = 0;
    std::size_t completions = 0;
    CHECK(f.context.run(&completions) == E::kOk);
    fail_after = -1;
    CHECK(delivered == 64 && terminal == 1 && completions == 1 && f.receiver.is_open());
}

static void pause_resume(bool would_block)
{
    fixture f;
    int delivered = 0, attempts = 0, terminal = 0;
    CHECK(f.receiver.start_receive([&](E ec, shm::message_view message) noexcept -> E {
        if (ec != E::kOk)
        {
            CHECK(ec == E::kCancelled);
            ++terminal;
            return E::kOk;
        }
        ++attempts;
        if (would_block && attempts == 1)
        {
            CHECK(f.context.stop() == E::kOk);
            return E::kWouldBlock;
        }
        CHECK(message.sequence == static_cast<uint32_t>(delivered));
        ++delivered;
        if (!would_block && delivered == 3)
        {
            CHECK(f.receiver.pause_receive() == E::kOk);
            CHECK(f.context.stop() == E::kOk);
        }
        if (delivered == 20)
            f.receiver.stop_receive();
        return E::kOk;
    }) == E::kOk);
    f.send(20);
    CHECK(f.context.run() == E::kOk);
    CHECK(delivered == (would_block ? 0 : 3));
    CHECK(f.receiver.readable_bytes() == uint64_t(would_block ? 20 : 17) * (sizeof(packet) + 12));
    CHECK(f.context.restart() == E::kOk && f.receiver.resume_receive() == E::kOk);
    CHECK(delivered == (would_block ? 0 : 3));  // Resume never delivers inline.
    CHECK(f.context.run() == E::kOk && delivered == 20 && terminal == 1);
    CHECK(attempts == 20 + (would_block ? 1 : 0));
}

static void close_inside_callback()
{
    fixture f;
    std::optional<shm::connection> receiver(std::move(f.receiver));
    int messages = 0, terminal = 0;
    CHECK(receiver->start_receive([&](E ec, shm::message_view message) noexcept -> E {
        if (ec != E::kOk)
        {
            CHECK(ec == E::kCancelled);
            ++terminal;
            return E::kOk;
        }
        ++messages;
        receiver->close();
        receiver.reset();
        packet output{};
        CHECK(shm::pod_message_codec<packet>{}.decode(message.bytes, output) == E::kOk && output.sequence == 0);
        return E::kOk;
    }) == E::kOk);
    f.send(10);
    CHECK(f.context.run() == E::kOk && messages == 1 && terminal == 1);
}

static void fairness(bool busy)
{
    fixture f(busy);
    int messages = 0, terminal = 0;
    bool timer_fired = false;
    CHECK(f.receiver.start_receive(
              [&](E ec, shm::message_view) noexcept -> E {
                  if (ec != E::kOk)
                  {
                      CHECK(ec == E::kCancelled);
                      ++terminal;
                      return E::kOk;
                  }
                  if (++messages == 65)
                      f.receiver.stop_receive();
                  return E::kOk;
              },
              {2}) == E::kOk);
    f.send(65);
    shm::steady_timer timer(f.context);
    timer.expires_after(std::chrono::nanoseconds(1));
    CHECK(timer.async_wait([&](E ec) noexcept {
        CHECK(ec == E::kOk && messages < 65);
        timer_fired = true;
    }) == E::kOk);
    CHECK(f.context.run() == E::kOk && timer_fired && messages == 65 && terminal == 1);
}

static void errors_and_recovery()
{
    fixture f;
    int callbacks = 0;
    auto large    = [storage = std::array<char, 1024>{}, &callbacks](E, shm::message_view) noexcept -> E {
        CHECK(storage[0] == 0);
        ++callbacks;
        return E::kOk;
    };
    fail_after = 0;
    CHECK(f.receiver.start_receive(large) == E::kNoMemory && callbacks == 0);
    packet output{};
    CHECK(f.receiver.start_receive(output, [&](E ec, const packet&) noexcept -> E {
        CHECK(ec == E::kProtocol);
        ++callbacks;
        return E::kOk;
    }) == E::kOk);
    std::array<char, sizeof(packet) + 4> bad{};
    CHECK(f.sender.try_send(shm::buffer(bad.data(), bad.size())) == E::kOk);
    CHECK(f.context.run() == E::kOk && callbacks == 1 && !f.receiver.is_open());
}

struct echo_transfer
{
    fixture f;
    packet outgoing{}, incoming{};
    uint64_t sent = 0, received = 0, target = 0, echoed = 0;
    int terminal                    = 0;
    static constexpr uint64_t limit = 10000;
    echo_transfer() { std::memset(outgoing.bytes, 42, sizeof(outgoing.bytes)); }
    void send() noexcept
    {
        target = std::min(sent + 128, limit);
        while (sent < target)
        {
            outgoing.sequence = sent;
            CHECK(f.sender.try_send_message(outgoing) == E::kOk);
            ++sent;
        }
    }
    void run()
    {
        CHECK(f.receiver.start_receive([this](E ec, shm::message_view message) noexcept -> E {
            if (ec != E::kOk)
            {
                CHECK(ec == E::kCancelled);
                ++terminal;
                return E::kOk;
            }
            CHECK(message.sequence == echoed++);
            return f.receiver.try_send(message.bytes);
        }) == E::kOk);
        CHECK(f.sender.start_receive(incoming, [this](E ec, const packet& message) noexcept -> E {
            if (ec != E::kOk)
            {
                CHECK(ec == E::kCancelled);
                ++terminal;
                return E::kOk;
            }
            CHECK(message.sequence == received);
            CHECK(std::memcmp(message.bytes, outgoing.bytes, sizeof(message.bytes)) == 0);
            if (++received == limit)
            {
                f.sender.stop_receive();
                f.receiver.stop_receive();
            }
            else if (received == target)
                send();
            return E::kOk;
        }) == E::kOk);
        send();
        std::size_t completions = 0;
        CHECK(f.context.run(&completions) == E::kOk && completions == 2);
        CHECK(received == limit && echoed == limit && terminal == 2);
    }
};
int main()
{
    batch_commit(false);
    batch_commit(true);
    pause_resume(false);
    pause_resume(true);
    close_inside_callback();
    fairness(false);
    fairness(true);
    errors_and_recovery();
    {
        echo_transfer transfer;
        transfer.run();
    }
    fail_mirror = true;
    {
        echo_transfer transfer;
        transfer.run();
    }
    fail_mirror = false;
    std::puts(
        "PASS: persistent batch receive, one commit per snapshot, no message completions, pause/resume, close safety, fairness, memory recovery and non-mirrored wrap");
}
