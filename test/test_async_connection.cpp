#include <shm_ipc/async.hpp>
#include <dirent.h>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <unistd.h>
#include <sys/wait.h>
#include <array>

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
struct payload
{
    uint64_t sequence;
    char bytes[1016];
};
SHM_IPC_REGISTER_POD(payload, 0x4153494f);
static int fail_after   = -1;
static bool fail_mirror = false;
extern "C" void* __real_mmap(void*, std::size_t, int, int, int, off_t);
extern "C" void* __wrap_mmap(void* address, std::size_t length, int protection, int flags, int fd, off_t offset)
{
    if (fail_mirror && (flags & MAP_FIXED))
    {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return __real_mmap(address, length, protection, flags, fd, offset);
}
extern "C" void* __real__ZnwmRKSt9nothrow_t(std::size_t, const std::nothrow_t&);
extern "C" void* __wrap__ZnwmRKSt9nothrow_t(std::size_t size, const std::nothrow_t& tag) noexcept
{
    if (fail_after >= 0 && !fail_after--)
    {
        fail_after = -1;
        return nullptr;
    }
    return __real__ZnwmRKSt9nothrow_t(size, tag);
}
static std::size_t fds()
{
    auto* directory = ::opendir("/proc/self/fd");
    CHECK(directory);
    std::size_t n = 0;
    while (auto* entry = ::readdir(directory))
        if (entry->d_name[0] != '.')
            ++n;
    CHECK(::closedir(directory) == 0);
    return n;
}
static std::size_t maps()
{
    auto* file = std::fopen("/proc/self/maps", "r");
    CHECK(file);
    char line[1024];
    std::size_t count = 0;
    while (std::fgets(line, sizeof(line), file))
        if (std::strstr(line, "memfd:client_to_server") || std::strstr(line, "memfd:server_to_client"))
            ++count;
    CHECK(std::fclose(file) == 0);
    return count;
}
struct path
{
    char value[96];
    explicit path(const char* suffix)
    {
        std::snprintf(value, sizeof(value), "/tmp/shm-async-test-%d-%s", getpid(), suffix);
    }
    ~path() { ::unlink(value); }
};

struct echo_session
{
    shm::connection peer;
    payload message{};
    int replies = 0;
    int limit;
    explicit echo_session(shm::io_context& c, int n) : peer(c), limit(n) {}
    void receive() noexcept
    {
        CHECK(peer.async_receive_message(message, [this](E ec) noexcept {
            CHECK(ec == E::kOk);
            CHECK(message.sequence == static_cast<uint64_t>(replies));
            for (char byte : message.bytes)
                CHECK(byte == 42);
            CHECK(peer.async_send_message(message, [this](E result, std::size_t size) noexcept {
                CHECK(result == E::kOk && size == sizeof(payload) + 4);
                if (++replies < limit)
                    receive();
            }) == E::kOk);
        }) == E::kOk);
    }
};
struct echo_client
{
    shm::connection peer;
    payload outgoing{}, incoming{};
    int completed = 0, limit;
    explicit echo_client(shm::io_context& c, int n) : peer(c), limit(n)
    {
        std::memset(outgoing.bytes, 42, sizeof(outgoing.bytes));
    }
    void send() noexcept
    {
        outgoing.sequence = completed;
        CHECK(peer.async_send_message(outgoing, [](E ec, std::size_t size) noexcept {
            CHECK(ec == E::kOk && size == sizeof(payload) + 4);
        }) == E::kOk);
        CHECK(peer.async_receive_message(incoming, [this](E ec) noexcept {
            CHECK(ec == E::kOk && incoming.sequence == static_cast<uint64_t>(completed));
            CHECK(std::memcmp(outgoing.bytes, incoming.bytes, sizeof(outgoing.bytes)) == 0);
            if (++completed < limit)
                send();
        }) == E::kOk);
    }
};
static void echo(bool busy)
{
    path name(busy ? "busy" : "eventfd");
    shm::io_context context;
    CHECK(context.set_busy_polling(busy) == E::kOk);
    shm::acceptor listener(context);
    const int messages = fail_mirror ? 10000 : 1000;
    echo_session server(context, messages);
    echo_client client(context, messages);
    CHECK(listener.open(shm::endpoint(name.value)) == E::kOk);
    bool accepted = false, connected = false;
    CHECK(listener.async_accept(server.peer, [&](E ec) noexcept {
        CHECK(ec == E::kOk);
        accepted = true;
        server.receive();
    }) == E::kOk);
    CHECK(client.peer.async_connect(shm::endpoint(name.value), [&](E ec) noexcept {
        CHECK(ec == E::kOk);
        connected = true;
        client.send();
    }) == E::kOk);
    CHECK(!accepted && !connected);
    CHECK(context.run() == E::kOk);
    CHECK(accepted && connected && server.replies == messages && client.completed == messages);
    // Moving an established connection must preserve its reactor subscriptions.
    shm::connection moved(std::move(client.peer));
    CHECK(moved.is_open() && !client.peer.is_open());
    CHECK(listener.close() == E::kOk && ::access(name.value, F_OK) != 0);
}

static void cancellation_and_view_lifetime()
{
    path name("cancel");
    shm::io_context context;
    shm::acceptor listener(context);
    shm::connection server(context), client(context);
    CHECK(listener.open(shm::endpoint(name.value)) == E::kOk);
    CHECK(listener.async_accept(server, [](E ec) noexcept { CHECK(ec == E::kOk); }) == E::kOk);
    CHECK(client.async_connect(shm::endpoint(name.value), [](E ec) noexcept { CHECK(ec == E::kOk); }) == E::kOk);
    CHECK(context.run() == E::kOk && context.restart() == E::kOk);
    int cancelled = 0;
    CHECK(server.async_receive_message([&](E ec, shm::message_view) noexcept {
        CHECK(ec == E::kCancelled);
        ++cancelled;
    }) == E::kOk);
    server.cancel();
    server.cancel();
    CHECK(cancelled == 0);
    CHECK(context.run() == E::kOk && cancelled == 1 && context.restart() == E::kOk);
    char bytes[] = "borrowed";
    CHECK(client.async_send(shm::buffer(static_cast<const char*>(bytes), sizeof(bytes)),
                            [](E ec, std::size_t) noexcept { CHECK(ec == E::kOk); }) == E::kOk);
    CHECK(context.run() == E::kOk && context.restart() == E::kOk);
    bool delivered = false;
    // Reading immediately finds a frame but completion is still queued. Close
    // and destruction before dispatch must not invalidate that frame's view.
    {
        shm::connection moved(std::move(server));
        CHECK(moved.async_receive_message([&](E ec, shm::message_view view) noexcept {
            CHECK(ec == E::kOk && view.bytes.size == sizeof(bytes));
            CHECK(std::memcmp(view.bytes.data, bytes, sizeof(bytes)) == 0);
            delivered = true;
        }) == E::kOk);
        moved.close();
    }
    CHECK(context.run() == E::kOk && delivered);
    CHECK(listener.close() == E::kOk);
}

static void slow_peer_and_parallel_accept()
{
    path name("parallel");
    shm::io_context context;
    shm::acceptor listener(context);
    shm::connection slow(context), healthy(context), client(context);
    CHECK(listener.open(shm::endpoint(name.value)) == E::kOk);
    bool timeout = false, success = false, timer_fired = false;
    // This raw socket never sends handshake data.
    shm::UniqueFd raw;
    CHECK(shm::ConnectUnixSocket(name.value, &raw) == E::kOk);
    CHECK(listener.async_accept(slow,
                                [&](E ec) noexcept {
                                    CHECK(ec == E::kTimeout);
                                    timeout = true;
                                },
                                {std::chrono::milliseconds(40)}) == E::kOk);
    CHECK(listener.async_accept(healthy, [&](E ec) noexcept {
        CHECK(ec == E::kOk && !timeout);
        success = true;
    }) == E::kOk);
    CHECK(client.async_connect(shm::endpoint(name.value), [](E ec) noexcept { CHECK(ec == E::kOk); }) == E::kOk);
    shm::steady_timer timer(context);
    timer.expires_after(std::chrono::milliseconds(1));
    CHECK(timer.async_wait([&](E ec) noexcept {
        CHECK(ec == E::kOk && !timeout);
        timer_fired = true;
    }) == E::kOk);
    CHECK(context.run() == E::kOk && timeout && success && timer_fired);
    CHECK(listener.close() == E::kOk);
}

static void memory_failure_and_retry()
{
    path name("memory");
    shm::io_context context;
    shm::connection client(context);
    fail_after = 0;
    CHECK(client.async_connect(shm::endpoint(name.value), [](E) noexcept {}) == E::kNoMemory);
    fail_after = 1;  // State succeeds, completion pool fails.
    CHECK(client.async_connect(shm::endpoint(name.value), [](E) noexcept {}) == E::kNoMemory);
    int failed = 0;
    CHECK(client.async_connect(shm::endpoint(name.value), [&](E ec) noexcept {
        CHECK(ec != E::kOk);
        ++failed;
    }) == E::kOk);
    CHECK(failed == 0 && context.run() == E::kOk && failed == 1);
}

static void pending_accept_close_and_path_ownership()
{
    path name("ownership");
    shm::io_context context;
    shm::acceptor listener(context);
    shm::connection one(context), two(context);
    CHECK(listener.open(shm::endpoint(name.value)) == E::kOk);
    int cancelled = 0;
    CHECK(listener.async_accept(one, [&](E ec) noexcept {
        CHECK(ec == E::kCancelled);
        ++cancelled;
    }) == E::kOk);
    CHECK(listener.async_accept(two, [&](E ec) noexcept {
        CHECK(ec == E::kCancelled);
        ++cancelled;
    }) == E::kOk);
    CHECK(::unlink(name.value) == 0);
    shm::UniqueFd replacement(::open(name.value, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600));
    CHECK(replacement);
    CHECK(listener.close() == E::kOk && ::access(name.value, F_OK) == 0);
    CHECK(cancelled == 0 && context.run() == E::kOk && cancelled == 2);
}

struct bulk_transfer
{
    shm::connection sender, receiver;
    std::array<char, 1024 * 1024> data{};
    int started = 0, sent = 0, received = 0;
    explicit bulk_transfer(shm::io_context& context) : sender(context), receiver(context) { data.fill(91); }
    void send() noexcept
    {
        ++started;
        CHECK(sender.async_send(shm::buffer(data.data(), data.size()), [this](E ec, std::size_t size) noexcept {
            CHECK(ec == E::kOk && size == data.size());
            if (++sent < 12)
                send();
        }) == E::kOk);
    }
    void receive() noexcept
    {
        CHECK(receiver.async_receive_message([this](E ec, shm::message_view view) noexcept {
            CHECK(ec == E::kOk && view.bytes.size == data.size());
            CHECK(view.sequence == static_cast<uint32_t>(received));
            CHECK(std::memcmp(view.bytes.data, data.data(), data.size()) == 0);
            if (++received < 12)
                receive();
        }) == E::kOk);
    }
};
static void backpressure(bool mirrored)
{
    fail_mirror = !mirrored;
    path name(mirrored ? "bulk-mirror" : "bulk-wrap");
    shm::io_context context;
    shm::acceptor listener(context);
    bulk_transfer transfer(context);
    CHECK(listener.open(shm::endpoint(name.value)) == E::kOk);
    CHECK(listener.async_accept(transfer.receiver, [](E ec) noexcept { CHECK(ec == E::kOk); }) == E::kOk);
    CHECK(transfer.sender.async_connect(shm::endpoint(name.value), [](E ec) noexcept { CHECK(ec == E::kOk); }) ==
          E::kOk);
    CHECK(context.run() == E::kOk && context.restart() == E::kOk);
    transfer.send();
    shm::steady_timer timer(context);
    timer.expires_after(std::chrono::milliseconds(10));
    CHECK(timer.async_wait([&](E ec) noexcept {
        CHECK(ec == E::kOk && transfer.sent < transfer.started && transfer.sent < 12);
        transfer.receive();
    }) == E::kOk);
    CHECK(context.run() == E::kOk && transfer.sent == 12 && transfer.received == 12);
    CHECK(listener.close() == E::kOk);
    fail_mirror = false;
}

static void fragmented_rights()
{
    int sockets[2];
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sockets) == 0);
    shm::UniqueFd sender(sockets[0]), receiver(sockets[1]), event;
    CHECK(shm::CreateEventfd(&event) == E::kOk);
    std::array<char, 256> record{};
    uint32_t tag = static_cast<uint32_t>(shm::FdTag::kEventfd);
    std::memcpy(record.data(), &tag, sizeof(tag));
    iovec io{record.data(), 1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
    msghdr msg{};
    msg.msg_iov        = &io;
    msg.msg_iovlen     = 1;
    msg.msg_control    = control;
    msg.msg_controllen = sizeof(control);
    auto* c            = CMSG_FIRSTHDR(&msg);
    c->cmsg_level      = SOL_SOCKET;
    c->cmsg_type       = SCM_RIGHTS;
    c->cmsg_len        = CMSG_LEN(sizeof(int));
    int fd             = event.Get();
    std::memcpy(CMSG_DATA(c), &fd, sizeof(fd));
    CHECK(::sendmsg(sender.Get(), &msg, MSG_NOSIGNAL) == 1);
    shm::detail::fd_exchange exchange;
    shm::UniqueFd result;
    CHECK(exchange.receive(receiver.Get(), shm::FdTag::kEventfd, &result) == E::kWouldBlock && !result);
    CHECK(::send(sender.Get(), record.data() + 1, 255, MSG_NOSIGNAL) == 255);
    CHECK(exchange.receive(receiver.Get(), shm::FdTag::kEventfd, &result) == E::kOk && result);
    CHECK(shm::ValidateNotifyEventfd(result.Get(), nullptr) == E::kOk);
}

static void raw_channel_interop()
{
    path name("raw-channel");
    static constexpr char message[] = "raw";
    shm::UniqueFd listener;
    CHECK(shm::ListenUnixSocket(name.value, &listener) == E::kOk);
    const auto child = ::fork();
    CHECK(child >= 0);
    if (!child)
    {
        ::alarm(10);
        shm::UniqueFd peer(::accept4(listener.Get(), nullptr, nullptr, SOCK_CLOEXEC));
        CHECK(peer);
        shm::DefaultRingChannel channel;
        CHECK(shm::DefaultRingChannel::CreateRingChannel(peer.Get(), shm::ChannelRole::kServer, &channel) == E::kOk);
        shm::MsgHeader header{};
        char payload[32]{};
        while (channel.ReadExact(&header, sizeof(header)))
            ::usleep(100);
        CHECK(header.len == sizeof(message));
        while (channel.ReadExact(payload, header.len))
            ::usleep(100);
        auto batch = shm::DefaultRingChannel::ChannelBatchWriter{};
        CHECK(channel.StartBatch(&batch) == E::kOk);
        CHECK(batch.TryWrite(&header, sizeof(header)) == 0 && batch.TryWrite(payload, header.len) == 0);
        CHECK(batch.Flush() == 2);
        ::_exit(0);
    }
    shm::io_context context;
    shm::connection peer(context);
    bool completed                  = false;
    CHECK(peer.async_connect(shm::endpoint(name.value), [&](E ec) noexcept {
        CHECK(ec == E::kOk);
        CHECK(peer.async_send(shm::buffer(message), [](E result, std::size_t) noexcept { CHECK(result == E::kOk); }) ==
              E::kOk);
        CHECK(peer.async_receive_message([&](E result, shm::message_view view) noexcept {
            CHECK(result == E::kOk && view.bytes.size == sizeof(message));
            CHECK(std::memcmp(view.bytes.data, message, sizeof(message)) == 0);
            completed = true;
        }) == E::kOk);
    }) == E::kOk);
    CHECK(context.run() == E::kOk && completed);
    int status;
    CHECK(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void wrong_ring_size()
{
    path name("bad-size");
    shm::io_context context;
    shm::acceptor listener(context);
    shm::connection peer(context);
    CHECK(listener.open(shm::endpoint(name.value)) == E::kOk);
    bool failed = false;
    CHECK(listener.async_accept(peer, [&](E ec) noexcept {
        CHECK(ec == E::kSizeMismatch);
        failed = true;
    }) == E::kOk);
    shm::UniqueFd raw, memfd;
    CHECK(shm::ConnectUnixSocket(name.value, &raw) == E::kOk);
    CHECK(shm::CreateMemfd("bad-ring", 1024, &memfd) == E::kOk);
    CHECK(shm::detail::fd_exchange{}.send(raw.Get(), memfd.Get(), shm::FdTag::kMemfd) == E::kOk);
    CHECK(context.run() == E::kOk && failed);
    CHECK(listener.close() == E::kOk);
}

struct burst_reader
{
    shm::connection& peer;
    payload message{};
    int received = 0;
    void receive() noexcept
    {
        CHECK(peer.async_receive_message(message, [this](E ec) noexcept {
            CHECK(ec == E::kOk && message.sequence == static_cast<uint64_t>(received));
            for (auto byte : message.bytes)
                CHECK(byte == 42);
            if (++received < 64)
                receive();
        }) == E::kOk);
    }
};
static void synchronous_burst()
{
    path name("burst");
    shm::io_context context;
    shm::acceptor listener(context);
    echo_session server(context, 64);
    shm::connection client(context);
    CHECK(listener.open(shm::endpoint(name.value)) == E::kOk);
    CHECK(listener.async_accept(server.peer, [](E ec) noexcept { CHECK(ec == E::kOk); }) == E::kOk);
    CHECK(client.async_connect(shm::endpoint(name.value), [](E ec) noexcept { CHECK(ec == E::kOk); }) == E::kOk);
    CHECK(context.run() == E::kOk && context.restart() == E::kOk);
    payload message{};
    std::memset(message.bytes, 42, sizeof(message.bytes));
    server.receive();
    burst_reader receiver{client};
    receiver.receive();
    for (unsigned i = 0; i < 64; ++i)
    {
        message.sequence = i;
        CHECK(client.try_send_message(message) == E::kOk);
    }
    std::size_t callbacks = 0;
    CHECK(context.run(&callbacks) == E::kOk && callbacks == 192);
    CHECK(receiver.received == 64 && server.replies == 64);
    CHECK(listener.close() == E::kOk);
}

int main()
{
    const auto before = fds(), mappings = maps();
    echo(false);
    echo(true);
    cancellation_and_view_lifetime();
    slow_peer_and_parallel_accept();
    memory_failure_and_retry();
    pending_accept_close_and_path_ownership();
    fail_mirror = true;
    echo(false);
    fail_mirror = false;
    backpressure(true);
    backpressure(false);
    fragmented_rights();
    raw_channel_interop();
    wrong_ring_size();
    synchronous_burst();
    CHECK(fds() == before && maps() == mappings);
    std::puts(
        "PASS: async echo, move, cancellation, borrowed view lifetime, concurrent handshake, memory recovery, fd cleanup");
}
