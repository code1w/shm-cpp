#ifndef SHM_IPC_DETAIL_CONNECTION_STATE_HPP_
#define SHM_IPC_DETAIL_CONNECTION_STATE_HPP_
#include <sys/timerfd.h>
#include "../buffer.hpp"
#include "../io_context.hpp"
#include "../message_header.hpp"
#include "channel_access.hpp"
#include "fd_exchange.hpp"

namespace shm::detail {
struct connection_state;
struct connect_operation : async_operation
{
    connection_state* state;
    connect_operation* accept_next                       = nullptr;
    void* acceptor_owner                                 = nullptr;
    void (*detach_acceptor)(connect_operation*) noexcept = nullptr;
    explicit connect_operation(connection_state& s) noexcept;
    ~connect_operation();
};
struct read_operation : async_operation
{
    connection_state* state;
    message_view view{};
    bool queued = false;
    explicit read_operation(connection_state& s) noexcept;
    ~read_operation();
};
struct write_operation : async_operation
{
    connection_state* state;
    std::size_t size;
    ErrorCode (*encode)(write_operation*, mutable_buffer) noexcept = nullptr;
    bool queued                                                    = false;
    explicit write_operation(connection_state& s, std::size_t length) noexcept;
    ~write_operation();
};
struct stream_operation : async_operation
{
    connection_state* state;
    uint32_t max_messages;
    ErrorCode (*deliver)(stream_operation*, message_view) noexcept = nullptr;
    explicit stream_operation(connection_state& s, uint32_t limit) noexcept;
    ~stream_operation();
};

// Completion handlers are queued, never invoked by the state machine.
// Codecs only encode/decode and must not reenter connection management.
// Operation references keep mappings alive through cancellation/close races.
struct connection_state
{
    using access = channel_access<8 * 1024 * 1024>;
    explicit connection_state(io_context& c) noexcept : context(c) {}
    ~connection_state()
    {
        context.unwatch(socket_watch);
        context.unwatch(notify_watch);
        context.unwatch(timeout_watch);
        delete[] fallback;
        delete[] write_buffer;
    }
    void retain() noexcept
    {
        ++references;
        ++operations;
    }
    void release() noexcept
    {
        --operations;
        if (!--references)
        {
            delete this;
            return;
        }
        if (closed && !operations)
            channel = DefaultRingChannel{};
    }
    void release_owner() noexcept
    {
        if (!--references)
            delete this;
    }
    void cancel() noexcept
    {
        if (connecting)
        {
            close(ErrorCode::kCancelled);
            return;
        }
        if (reading && !reading->queued)
            finish_read(ErrorCode::kCancelled);
        if (writing && !writing->queued)
            finish_write(ErrorCode::kCancelled);
        stop_stream(ErrorCode::kCancelled);
    }
    void close(ErrorCode ec = ErrorCode::kCancelled) noexcept
    {
        closed      = true;
        established = false;
        terminal    = ec;
        context.unwatch(socket_watch);
        context.unwatch(notify_watch);
        context.unwatch(timeout_watch);
        socket.Reset();
        timeout.Reset();
        exchange.reset();
        if (connecting)
            finish_connect(ec);
        if (reading && !reading->queued)
            finish_read(ec);
        if (writing && !writing->queued)
            finish_write(ec);
        stop_stream(ec);
        if (!operations)
            channel = DefaultRingChannel{};
    }

    ErrorCode begin_handshake(UniqueFd fd, ChannelRole role, std::chrono::milliseconds budget,
                              bool connect_pending = false) noexcept
    {
        socket                 = std::move(fd);
        side                   = role;
        stage                  = 0;
        socket_connect_pending = connect_pending;
        socket_watch.fd        = socket.Get();
        socket_watch.events    = connect_pending ? POLLOUT : interest();
        socket_watch.object    = this;
        socket_watch.ready     = [](void* p, short events) noexcept {
            static_cast<connection_state*>(p)->on_socket(events);
        };
        auto ec = context.watch(socket_watch);
        if (ec != ErrorCode::kOk)
            return ec;
        timeout.Reset(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
        if (!timeout)
            return ErrnoToErrorCode(errno);
        itimerspec spec{};
        spec.it_value.tv_sec  = budget.count() / 1000;
        spec.it_value.tv_nsec = (budget.count() % 1000) * 1000000;
        if (::timerfd_settime(timeout.Get(), 0, &spec, nullptr) < 0)
            return ErrnoToErrorCode(errno);
        timeout_watch.fd     = timeout.Get();
        timeout_watch.events = POLLIN;
        timeout_watch.object = this;
        timeout_watch.ready  = [](void* p, short) noexcept {
            static_cast<connection_state*>(p)->close(ErrorCode::kTimeout);
        };
        ec = context.watch(timeout_watch);
        if (ec != ErrorCode::kOk)
            return ec;
        if (!socket_connect_pending)
            progress_handshake();
        return ErrorCode::kOk;
    }

    void progress_handshake() noexcept
    {
        while (connecting && stage < 4)
        {
            const bool send      = side == ChannelRole::kClient ? stage < 2 : stage >= 2;
            const unsigned index = stage % 2;
            if (send && index == 0 && !local_prepared)
            {
                const auto ec = access::prepare(channel, side);
                if (ec != ErrorCode::kOk)
                {
                    close(ec);
                    return;
                }
                local_prepared = true;
            }
            const auto tag = index ? FdTag::kEventfd : FdTag::kMemfd;
            UniqueFd received;
            auto ec = send ? exchange.send(socket.Get(), access::local_fd(channel, index), tag)
                           : exchange.receive(socket.Get(), tag, &received);
            if (ec == ErrorCode::kWouldBlock)
            {
                socket_watch.events = interest();
                return;
            }
            if (ec == ErrorCode::kOk && !send)
                ec = access::adopt(channel, index, std::move(received));
            if (ec != ErrorCode::kOk)
            {
                close(ec);
                return;
            }
            exchange.reset();
            ++stage;
        }
        if (!connecting)
            return;
        context.unwatch(timeout_watch);
        timeout.Reset();
        notify_watch.fd     = channel.NotifyReadFd();
        notify_watch.events = POLLIN;
        notify_watch.object = this;
        notify_watch.ready  = [](void* p, short events) noexcept {
            auto* s = static_cast<connection_state*>(p);
            if (events & POLLIN)
                DefaultRingChannel::DrainNotify(s->channel.NotifyReadFd());
            s->progress(true);
        };
        auto ec = context.watch(notify_watch);
        if (ec != ErrorCode::kOk)
        {
            close(ec);
            return;
        }
        if (context.busy_polling())
            channel.SetReaderPolling();
        socket_watch.events = POLLIN;
        socket_watch.probe  = [](void* p) noexcept { return static_cast<connection_state*>(p)->progress(true); };
        established         = true;
        finish_connect(ErrorCode::kOk);
    }

    void on_socket(short events) noexcept
    {
        if (connecting)
        {
            if (socket_connect_pending)
            {
                int error        = 0;
                socklen_t length = sizeof(error);
                if (::getsockopt(socket.Get(), SOL_SOCKET, SO_ERROR, &error, &length) < 0)
                {
                    close(ErrnoToErrorCode(errno));
                    return;
                }
                if (error)
                {
                    close(ErrnoToErrorCode(error));
                    return;
                }
                socket_connect_pending = false;
            }
            progress_handshake();
            return;
        }
        progress(true);
        if (closed)
            return;
        if (events & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
        {
            char byte;
            const auto n = ::recv(socket.Get(), &byte, 1, MSG_DONTWAIT | MSG_PEEK);
            if (n == 0)
                close(ErrorCode::kPeerClosed);
            else if (n > 0)
                close(ErrorCode::kProtocol);
            else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
                close(ErrnoToErrorCode(errno));
        }
    }

    probe_status progress(bool deliver_stream = false) noexcept
    {
        if (!established || closed)
            return probe_status::idle;
        auto stream_result = probe_status::idle;
        if (deliver_stream && streaming && !stream_paused && !draining_stream)
            stream_result = drain_stream();
        if (closed)
            return probe_status::idle;
        if (reading && !reading->queued)
        {
            for (;;)
            {
                const auto seen = channel.WritePos();
                const auto ec   = receive_frame();
                if (ec == ErrorCode::kOk)
                {
                    finish_read(ec);
                    break;
                }
                if (ec != ErrorCode::kWouldBlock)
                {
                    close(ec);
                    break;
                }
                if (context.busy_polling())
                    break;
                if (channel.PrepareWait(seen))
                    break;
            }
        }
        if (closed)
            return probe_status::idle;
        if (writing && !writing->queued)
        {
            const auto ec = send_frame();
            if (ec == ErrorCode::kOk)
                finish_write(ec);
            else if (ec != ErrorCode::kWouldBlock)
                close(ec);
        }
        if (stream_result == probe_status::ready)
            return stream_result;
        return writing && !writing->queued ? probe_status::retry_later : probe_status::idle;
    }

    // One subscription, direct message delivery, one read_pos publication for
    // each contiguous snapshot. No per-message completion or operation storage.
    probe_status drain_stream() noexcept
    {
        struct guard
        {
            bool& flag;
            explicit guard(bool& f) noexcept : flag(f) { flag = true; }
            ~guard() { flag = false; }
        } active(draining_stream);
        auto* subscription = streaming;
        uint32_t delivered = 0;
        while (established && !closed && streaming == subscription && !stream_paused)
        {
            const auto seen     = channel.WritePos();
            const void* first   = nullptr;
            const void* second  = nullptr;
            uint32_t first_size = 0, second_size = 0;
            const auto rc = channel.Peek(&first, &first_size, &second, &second_size);
            if (rc == -2)
            {
                close(ErrorCode::kProtocol);
                return probe_status::idle;
            }
            if (rc)
            {
                if (context.busy_polling() || channel.PrepareWait(seen))
                    return probe_status::idle;
                continue;
            }
            const uint32_t available = first_size + second_size;
            const auto* bytes        = static_cast<const char*>(first);
            if (second_size)
            {
                const auto ec = reserve_fallback(available);
                if (ec != ErrorCode::kOk)
                {
                    close(ec);
                    return probe_status::idle;
                }
                std::memcpy(fallback, first, first_size);
                std::memcpy(fallback + first_size, second, second_size);
                bytes = fallback;
            }
            uint32_t offset = 0;
            while (available - offset >= sizeof(MsgHeader))
            {
                MsgHeader header;
                std::memcpy(&header, bytes + offset, sizeof(header));
                if (header.len > 8 * 1024 * 1024 - sizeof(header))
                {
                    if (offset)
                        channel.CommitRead(offset);
                    close(ErrorCode::kProtocol);
                    return probe_status::idle;
                }
                if (header.len > available - offset - sizeof(header))
                    break;
                const message_view view{{header.len ? bytes + offset + sizeof(header) : nullptr, header.len},
                                        header.seq};
                const auto ec = subscription->deliver(subscription, view);
                if (ec == ErrorCode::kWouldBlock)
                {
                    if (streaming == subscription && !closed)
                        stream_paused = true;
                    break;  // This frame remains available for explicit resume.
                }
                offset += sizeof(header) + header.len;
                ++delivered;
                if (ec != ErrorCode::kOk)
                {
                    channel.CommitRead(offset);
                    close(ec);
                    return probe_status::idle;
                }
                if (closed || streaming != subscription || stream_paused ||
                    (subscription->max_messages && delivered >= subscription->max_messages))
                    break;
            }
            if (offset)
                channel.CommitRead(offset);
            if (closed || streaming != subscription || stream_paused || context.stopped())
                return probe_status::idle;
            if (subscription->max_messages && delivered >= subscription->max_messages)
                return probe_status::ready;
            if (context.busy_polling())
            {
                // A new complete snapshot may be consumed in the same turn.
                // An unchanged partial frame must not cause an infinite loop.
                if (channel.WritePos() == seen)
                    return probe_status::idle;
            }
            else if (channel.PrepareWait(seen))
                return probe_status::idle;
        }
        return probe_status::idle;
    }

    void stop_stream(ErrorCode ec) noexcept
    {
        if (!streaming)
            return;
        auto* op      = std::exchange(streaming, nullptr);
        stream_paused = false;
        context.complete(op, ec);
    }

    ErrorCode receive_frame() noexcept
    {
        const void* first   = nullptr;
        const void* second  = nullptr;
        uint32_t first_size = 0, second_size = 0;
        const auto rc = channel.Peek(&first, &first_size, &second, &second_size);
        if (rc == -2)
            return ErrorCode::kProtocol;
        if (rc)
            return ErrorCode::kWouldBlock;
        const uint64_t available = uint64_t(first_size) + second_size;
        if (available < sizeof(MsgHeader))
            return ErrorCode::kWouldBlock;
        MsgHeader header;
        copy_segments(first, first_size, second, 0, &header, sizeof(header));
        if (header.len > 8 * 1024 * 1024 - sizeof(header))
            return ErrorCode::kProtocol;
        if (uint64_t(header.len) + sizeof(header) > available)
            return ErrorCode::kWouldBlock;
        const void* payload = nullptr;
        if (header.len)
        {
            if (uint64_t(header.len) + sizeof(header) <= first_size)
                payload = static_cast<const char*>(first) + sizeof(header);
            else
            {
                const auto ec = reserve_fallback(header.len);
                if (ec != ErrorCode::kOk)
                    return ec;
                copy_segments(first, first_size, second, sizeof(header), fallback, header.len);
                payload = fallback;
            }
        }
        reading->view  = {{payload, header.len}, header.seq};
        pending_commit = sizeof(header) + header.len;
        return ErrorCode::kOk;
    }

    template <class Codec, class Getter>
    ErrorCode send_frames(Codec& codec, std::size_t count, Getter get, std::size_t& committed) noexcept
    {
        // One stack operation pins the mapping for the entire batch and blocks
        // overlapping sends. Its destruction follows the writer's destruction.
        write_operation operation(*this, 0);
        writing          = &operation;
        auto batch       = access::start_write(channel);
        ErrorCode result = ErrorCode::kOk;
        std::size_t done = 0;
        bool corrupt     = false;
        while (done < count)
        {
            const auto* message = get(done);
            if (!message)
            {
                result = ErrorCode::kInvalidArgument;
                break;
            }
            const auto length = codec.encoded_size(*message);
            if (length > DefaultRingChannel::kMaxWriteSize - sizeof(MsgHeader))
            {
                result = ErrorCode::kInvalidArgument;
                break;
            }
            const auto size = static_cast<uint32_t>(sizeof(MsgHeader) + length);
            if (batch.FreeBytes() < size)
            {
                result = ErrorCode::kWouldBlock;
                break;
            }
            const auto pending = batch.PendingBytes();
            const auto writes  = batch.Count();
            const MsgHeader header{static_cast<uint32_t>(length), sequence + static_cast<uint32_t>(done)};
            auto* direct = batch.Reserve(size);
            if (direct)
            {
                std::memcpy(direct, &header, sizeof(header));
                result = codec.encode(*message, {direct + sizeof(header), length});
                if (result == ErrorCode::kOk)
                    batch.CommitReserve(size);
            }
            else
            {
                // Ordinary mappings need staging only for frames crossing the
                // ring tail. Mirrored mappings encode all frames directly.
                result = reserve_write_buffer(length);
                if (result == ErrorCode::kOk)
                    result = codec.encode(*message, {write_buffer, length});
                if (result == ErrorCode::kOk &&
                    (batch.TryWrite(&header, sizeof(header)) != 0 ||
                     (length && batch.TryWrite(write_buffer, static_cast<uint32_t>(length)) != 0)))
                    result = ErrorCode::kWouldBlock;
            }
            if (result == ErrorCode::kOk && batch.PendingBytes() != pending + size)
            {
                result  = ErrorCode::kProtocol;
                corrupt = true;
            }
            if (result != ErrorCode::kOk)
            {
                // Preserve complete earlier frames; discard only this frame.
                batch.RewindTo(pending, writes);
                break;
            }
            ++done;
        }
        if (done)
        {
            batch.Flush();
            sequence += static_cast<uint32_t>(done);
            committed = done;
        }
        else
            batch.Cancel();
        writing = nullptr;
        if (done)
        {
            const auto notified = access::notify(channel);
            if (notified != ErrorCode::kOk)
            {
                close(notified);
                return notified;
            }
        }
        if (corrupt)
            close(result);
        return result;
    }

    ErrorCode send_frame() noexcept
    {
        const uint32_t size = static_cast<uint32_t>(sizeof(MsgHeader) + writing->size);
        auto batch          = access::start_write(channel);
        if (batch.FreeBytes() < size)
        {
            batch.Cancel();
            return ErrorCode::kWouldBlock;
        }
        const MsgHeader header{static_cast<uint32_t>(writing->size), sequence};
        auto* direct = batch.Reserve(size);
        ErrorCode ec;
        if (direct)
        {
            std::memcpy(direct, &header, sizeof(header));
            ec = writing->encode(writing, {direct + sizeof(header), writing->size});
            if (ec == ErrorCode::kOk)
                batch.CommitReserve(size);
        }
        else
        {
            ec = reserve_write_buffer(writing->size);
            if (ec == ErrorCode::kOk)
                ec = writing->encode(writing, {write_buffer, writing->size});
            if (ec == ErrorCode::kOk)
            {
                if (batch.TryWrite(&header, sizeof(header)) != 0 ||
                    (writing->size && batch.TryWrite(write_buffer, static_cast<uint32_t>(writing->size)) != 0))
                    ec = ErrorCode::kWouldBlock;
            }
        }
        if (ec != ErrorCode::kOk)
        {
            batch.Cancel();
            return ec;
        }
        if (batch.PendingBytes() != size)
        {
            batch.Cancel();
            return ErrorCode::kProtocol;
        }
        batch.Flush();
        ++sequence;
        return access::notify(channel);
    }

    void commit_previous() noexcept
    {
        if (pending_commit)
        {
            channel.CommitRead(pending_commit);
            pending_commit = 0;
        }
    }
    void finish_connect(ErrorCode ec) noexcept
    {
        auto* op = std::exchange(connecting, nullptr);
        if (op->detach_acceptor)
            op->detach_acceptor(op);
        context.complete(op, ec);
    }
    void finish_read(ErrorCode ec) noexcept
    {
        reading->queued = true;
        context.complete(reading, ec);
    }
    void finish_write(ErrorCode ec) noexcept
    {
        writing->queued = true;
        context.complete(writing, ec);
    }
    void release_read(read_operation* op) noexcept
    {
        if (reading == op)
            reading = nullptr;
    }
    void release_write(write_operation* op) noexcept
    {
        if (writing == op)
            writing = nullptr;
    }

    io_context& context;
    unsigned references = 1, operations = 0;
    bool closed = false, established = false, local_prepared = false, socket_connect_pending = false;
    ErrorCode terminal = ErrorCode::kNotInitialized;
    UniqueFd socket, timeout;
    DefaultRingChannel channel;
    reactor_watch socket_watch, notify_watch, timeout_watch;
    connect_operation* connecting = nullptr;
    read_operation* reading       = nullptr;
    write_operation* writing      = nullptr;
    stream_operation* streaming   = nullptr;
    bool stream_paused = false, draining_stream = false;
    ChannelRole side = ChannelRole::kClient;
    std::chrono::milliseconds accept_budget{5000};
    unsigned stage = 0;
    fd_exchange exchange;
    uint32_t sequence = 0, pending_commit = 0;
    char* fallback                = nullptr;
    std::size_t fallback_size     = 0;
    char* write_buffer            = nullptr;
    std::size_t write_buffer_size = 0;

 private:
    short interest() const noexcept
    {
        return (side == ChannelRole::kClient ? stage < 2 : stage >= 2) ? POLLOUT : POLLIN;
    }
    ErrorCode reserve_fallback(std::size_t length) noexcept
    {
        if (fallback_size >= length)
            return ErrorCode::kOk;
        auto* memory = new (std::nothrow) char[length];
        if (!memory)
            return ErrorCode::kNoMemory;
        delete[] fallback;
        fallback      = memory;
        fallback_size = length;
        return ErrorCode::kOk;
    }
    ErrorCode reserve_write_buffer(std::size_t length) noexcept
    {
        if (write_buffer_size >= length)
            return ErrorCode::kOk;
        auto* memory = new (std::nothrow) char[length];
        if (!memory)
            return ErrorCode::kNoMemory;
        delete[] write_buffer;
        write_buffer      = memory;
        write_buffer_size = length;
        return ErrorCode::kOk;
    }
    static void copy_segments(const void* first, uint32_t first_size, const void* second, uint32_t offset, void* output,
                              uint32_t length) noexcept
    {
        uint32_t copied = 0;
        if (offset < first_size)
        {
            copied = std::min(length, first_size - offset);
            std::memcpy(output, static_cast<const char*>(first) + offset, copied);
        }
        if (copied < length)
            std::memcpy(static_cast<char*>(output) + copied,
                        static_cast<const char*>(second) + (offset > first_size ? offset - first_size : 0),
                        length - copied);
    }
};

inline connect_operation::connect_operation(connection_state& s) noexcept : state(&s) { s.retain(); }
inline connect_operation::~connect_operation() { state->release(); }
inline read_operation::read_operation(connection_state& s) noexcept : state(&s) { s.retain(); }
inline read_operation::~read_operation() { state->release(); }
inline write_operation::write_operation(connection_state& s, std::size_t length) noexcept : state(&s), size(length)
{
    s.retain();
}
inline write_operation::~write_operation() { state->release(); }
inline stream_operation::stream_operation(connection_state& s, uint32_t limit) noexcept : state(&s), max_messages(limit)
{
    s.retain();
}
inline stream_operation::~stream_operation() { state->release(); }

}  // namespace shm::detail
#endif
