#ifndef SHM_IPC_DETAIL_CONNECTION_STATE_HPP_
#define SHM_IPC_DETAIL_CONNECTION_STATE_HPP_
#include <sys/timerfd.h>
#include "../buffer.hpp"
#include "../io_context.hpp"
#include "../message_header.hpp"
#include "channel_access.hpp"
#include "fd_exchange.hpp"

namespace shm::detail {
struct ConnectionState;
class AcceptQueue;
struct ConnectOperation : AsyncOperation
{
    ConnectionState* state;
    ConnectOperation* accept_next                = nullptr;  // AcceptQueue 的侵入式链
    AcceptQueue* accept_queue                    = nullptr;  // 非空表示由 acceptor 发起
    std::chrono::milliseconds handshake_timeout{};  // acceptor side; the client passes its budget directly
    explicit ConnectOperation(ConnectionState& s) noexcept;
    ~ConnectOperation();
};
struct ReadOperation : AsyncOperation
{
    ConnectionState* state;
    MessageView view{};
    bool queued = false;
    explicit ReadOperation(ConnectionState& s) noexcept;
    ~ReadOperation();
};
struct WriteOperation : AsyncOperation
{
    ConnectionState* state;
    std::size_t size;
    ErrorCode (*encode)(WriteOperation*, MutableBuffer) noexcept = nullptr;
    bool queued                                                  = false;
    explicit WriteOperation(ConnectionState& s, std::size_t length) noexcept;
    ~WriteOperation();
};
struct StreamOperation : AsyncOperation
{
    ConnectionState* state;
    uint32_t max_messages;
    ErrorCode (*deliver)(StreamOperation*, MessageView) noexcept = nullptr;
    explicit StreamOperation(ConnectionState& s, uint32_t limit) noexcept;
    ~StreamOperation();
};

/// @brief Acceptor 的待完成 accept 队列。
///
/// 允许多个目标连接同时等待：每个操作各自握手，慢客户端不阻塞其他 accept。
/// 操作完成时由 ConnectionState::FinishConnect 自行出队，因此 CloseAll 必须
/// 先摘除节点再触发完成，避免在遍历中重入修改同一条链。
class AcceptQueue
{
 public:
    /// @brief 入队；操作此后由本队列持有，直到完成或被关闭。
    void Push(ConnectOperation* op) noexcept
    {
        op->accept_next  = head_;
        op->accept_queue = this;
        head_            = op;
    }
    /// @brief 出队；对不在队列中的操作无效果。
    void Remove(ConnectOperation* op) noexcept
    {
        for (auto** link = &head_; *link; link = &(*link)->accept_next)
        {
            if (*link != op)
                continue;
            *link = op->accept_next;
            break;
        }
        op->accept_next  = nullptr;
        op->accept_queue = nullptr;
    }
    /// @brief 队首尚未取得 socket 的操作；已取得 socket 的正在握手，不再参与 accept。
    ConnectOperation* Waiting() const noexcept;
    /// @brief 以指定错误完成全部等待中的 accept。
    void CloseAll(ErrorCode ec) noexcept;

 private:
    ConnectOperation* head_ = nullptr;
};

// Completion handlers are queued, never invoked by the state machine.
// Codecs only encode/decode and must not reenter connection management.
// Operation references keep mappings alive through cancellation/close races.
struct ConnectionState
{
    using Access = ChannelAccess<8 * 1024 * 1024>;
    explicit ConnectionState(IoContext& c) noexcept : context(c) {}
    ~ConnectionState()
    {
        context.Unwatch(socket_channel);
        context.Unwatch(notify_channel);
        context.Unwatch(timeout_channel);
        delete[] fallback;
        delete[] write_buffer;
    }
    void Retain() noexcept
    {
        ++references;
        ++operations;
    }
    void Release() noexcept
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
    void ReleaseOwner() noexcept
    {
        if (!--references)
            delete this;
    }
    void Cancel() noexcept
    {
        if (connecting)
        {
            Close(ErrorCode::kCancelled);
            return;
        }
        if (reading && !reading->queued)
            FinishRead(ErrorCode::kCancelled);
        if (writing && !writing->queued)
            FinishWrite(ErrorCode::kCancelled);
        StopStream(ErrorCode::kCancelled);
    }
    void Close(ErrorCode ec = ErrorCode::kCancelled) noexcept
    {
        closed      = true;
        established = false;
        terminal    = ec;
        context.Unwatch(socket_channel);
        context.Unwatch(notify_channel);
        context.Unwatch(timeout_channel);
        socket.Reset();
        timeout.Reset();
        exchange.Reset();
        if (connecting)
            FinishConnect(ec);
        if (reading && !reading->queued)
            FinishRead(ec);
        if (writing && !writing->queued)
            FinishWrite(ec);
        StopStream(ec);
        if (!operations)
            channel = DefaultRingChannel{};
    }

    ErrorCode BeginHandshake(UniqueFd fd, ChannelRole role, std::chrono::milliseconds budget,
                             bool connect_pending = false) noexcept
    {
        if (budget.count() <= 0)
            return ErrorCode::kInvalidArgument;
        socket                 = std::move(fd);
        side                   = role;
        stage                  = 0;
        socket_connect_pending = connect_pending;
        socket_channel.SetFd(socket.Get());
        socket_channel.SetEvents(connect_pending ? POLLOUT : Interest());
        socket_channel.Bind<ConnectionState, &ConnectionState::HandleSocket>(this);
        auto ec = context.Watch(socket_channel);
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
        timeout_channel.SetFd(timeout.Get());
        timeout_channel.EnableReading();
        timeout_channel.Bind<ConnectionState, &ConnectionState::HandleTimeout>(this);
        ec = context.Watch(timeout_channel);
        if (ec != ErrorCode::kOk)
            return ec;
        if (!socket_connect_pending)
            ProgressHandshake();
        return ErrorCode::kOk;
    }

    void ProgressHandshake() noexcept
    {
        while (connecting && stage < 4)
        {
            const bool send      = side == ChannelRole::kClient ? stage < 2 : stage >= 2;
            const unsigned index = stage % 2;
            if (send && index == 0 && !local_prepared)
            {
                const auto ec = Access::Prepare(channel, side);
                if (ec != ErrorCode::kOk)
                {
                    Close(ec);
                    return;
                }
                local_prepared = true;
            }
            const auto tag = index ? FdTag::kEventfd : FdTag::kMemfd;
            UniqueFd received;
            auto ec = send ? exchange.Send(socket.Get(), Access::LocalFd(channel, index), tag)
                           : exchange.Receive(socket.Get(), tag, &received);
            if (ec == ErrorCode::kWouldBlock)
            {
                socket_channel.SetEvents(Interest());
                return;
            }
            if (ec == ErrorCode::kOk && !send)
                ec = Access::Adopt(channel, index, std::move(received));
            if (ec != ErrorCode::kOk)
            {
                Close(ec);
                return;
            }
            exchange.Reset();
            ++stage;
        }
        if (!connecting)
            return;
        context.Unwatch(timeout_channel);
        timeout.Reset();
        notify_channel.SetFd(channel.NotifyReadFd());
        notify_channel.EnableReading();
        notify_channel.Bind<ConnectionState, &ConnectionState::HandleNotify>(this);
        auto ec = context.Watch(notify_channel);
        if (ec != ErrorCode::kOk)
        {
            Close(ec);
            return;
        }
        if (context.BusyPolling())
            channel.SetReaderPolling();
        socket_channel.EnableReading();
        socket_channel.BindProbe<ConnectionState, &ConnectionState::Poll>(this);
        established = true;
        FinishConnect(ErrorCode::kOk);
    }

    // busy 轮询探针：与就绪分发共用同一套推进逻辑，并交付流消息。
    probe_status Poll() noexcept
    {
        return Progress(true);
    }
    // 对端 eventfd 通知：读走计数值后立即收割，再由 Progress 推进其余工作。
    void HandleNotify(short events) noexcept
    {
        if (events & POLLIN)
            DefaultRingChannel::DrainNotify(channel.NotifyReadFd());
        Progress(true);
    }
    // 握手总期限到期，整个连接以超时终止。
    void HandleTimeout(short) noexcept
    {
        Close(ErrorCode::kTimeout);
    }

    void HandleSocket(short events) noexcept
    {
        if (connecting)
        {
            if (socket_connect_pending)
            {
                int error        = 0;
                socklen_t length = sizeof(error);
                if (::getsockopt(socket.Get(), SOL_SOCKET, SO_ERROR, &error, &length) < 0)
                {
                    Close(ErrnoToErrorCode(errno));
                    return;
                }
                if (error)
                {
                    Close(ErrnoToErrorCode(error));
                    return;
                }
                socket_connect_pending = false;
            }
            ProgressHandshake();
            return;
        }
        Progress(true);
        if (closed)
            return;
        if (events & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
        {
            char byte;
            const auto n = ::recv(socket.Get(), &byte, 1, MSG_DONTWAIT | MSG_PEEK);
            if (n == 0)
                Close(ErrorCode::kPeerClosed);
            else if (n > 0)
                Close(ErrorCode::kProtocol);
            else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
                Close(ErrnoToErrorCode(errno));
        }
    }

    probe_status Progress(bool deliver_stream = false) noexcept
    {
        if (!established || closed)
            return probe_status::idle;
        auto stream_result = probe_status::idle;
        if (deliver_stream && streaming && !stream_paused && !draining_stream)
            stream_result = DrainStream();
        if (closed)
            return probe_status::idle;
        if (reading && !reading->queued)
        {
            for (;;)
            {
                const auto seen = channel.WritePos();
                const auto ec   = ReceiveFrame();
                if (ec == ErrorCode::kOk)
                {
                    FinishRead(ec);
                    break;
                }
                if (ec != ErrorCode::kWouldBlock)
                {
                    Close(ec);
                    break;
                }
                if (context.BusyPolling())
                    break;
                if (channel.PrepareWait(seen))
                    break;
            }
        }
        if (closed)
            return probe_status::idle;
        if (writing && !writing->queued)
        {
            const auto ec = SendFrame();
            if (ec == ErrorCode::kOk)
                FinishWrite(ec);
            else if (ec != ErrorCode::kWouldBlock)
                Close(ec);
        }
        if (stream_result == probe_status::ready)
            return stream_result;
        return writing && !writing->queued ? probe_status::retry_later : probe_status::idle;
    }

    // One subscription, direct message delivery, one read_pos publication for
    // each contiguous snapshot. No per-message completion or operation storage.
    probe_status DrainStream() noexcept
    {
        struct Guard
        {
            bool& flag;
            explicit Guard(bool& f) noexcept : flag(f)
            {
                flag = true;
            }
            ~Guard()
            {
                flag = false;
            }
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
                Close(ErrorCode::kProtocol);
                return probe_status::idle;
            }
            if (rc)
            {
                if (context.BusyPolling() || channel.PrepareWait(seen))
                    return probe_status::idle;
                continue;
            }
            const uint32_t available = first_size + second_size;
            const auto* bytes        = static_cast<const char*>(first);
            if (second_size)
            {
                const auto ec = Reserve(fallback, fallback_size, available);
                if (ec != ErrorCode::kOk)
                {
                    Close(ec);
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
                    Close(ErrorCode::kProtocol);
                    return probe_status::idle;
                }
                if (header.len > available - offset - sizeof(header))
                    break;
                const MessageView view{{header.len ? bytes + offset + sizeof(header) : nullptr, header.len},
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
                    Close(ec);
                    return probe_status::idle;
                }
                if (closed || streaming != subscription || stream_paused ||
                    (subscription->max_messages && delivered >= subscription->max_messages))
                    break;
            }
            if (offset)
                channel.CommitRead(offset);
            if (closed || streaming != subscription || stream_paused || context.Stopped())
                return probe_status::idle;
            if (subscription->max_messages && delivered >= subscription->max_messages)
                return probe_status::ready;
            if (context.BusyPolling())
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

    void StopStream(ErrorCode ec) noexcept
    {
        if (!streaming)
            return;
        auto* op      = std::exchange(streaming, nullptr);
        stream_paused = false;
        context.Complete(op, ec);
    }

    ErrorCode ReceiveFrame() noexcept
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
        CopySegments(first, first_size, second, 0, &header, sizeof(header));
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
                const auto ec = Reserve(fallback, fallback_size, header.len);
                if (ec != ErrorCode::kOk)
                    return ec;
                CopySegments(first, first_size, second, sizeof(header), fallback, header.len);
                payload = fallback;
            }
        }
        reading->view  = {{payload, header.len}, header.seq};
        pending_commit = sizeof(header) + header.len;
        return ErrorCode::kOk;
    }

    // Synchronous batch send. One stack operation pins the mapping for the whole
    // batch and blocks overlapping sends; `queued` keeps Close() from completing it.
    template <class Codec, class Getter>
    ErrorCode SendFrames(Codec& codec, std::size_t count, Getter get, std::size_t& committed) noexcept
    {
        WriteOperation operation(*this, 0);
        operation.queued = true;
        writing          = &operation;
        const auto ec    = Publish(codec, count, get, committed);
        writing          = nullptr;
        return ec;
    }

    // Publishes the frame staged in `writing`; Progress() completes the operation.
    ErrorCode SendFrame() noexcept
    {
        struct StagedCodec
        {
            std::size_t EncodedSize(const WriteOperation& op) const noexcept
            {
                return op.size;
            }
            ErrorCode Encode(WriteOperation& op, MutableBuffer out) const noexcept
            {
                return op.encode(&op, out);
            }
        } codec;
        std::size_t committed = 0;
        return Publish(
            codec, 1, [this](std::size_t) noexcept { return writing; }, committed);
    }

    void CommitPrevious() noexcept
    {
        if (pending_commit)
        {
            channel.CommitRead(pending_commit);
            pending_commit = 0;
        }
    }
    void FinishConnect(ErrorCode ec) noexcept
    {
        auto* op = std::exchange(connecting, nullptr);
        if (op->accept_queue)
            op->accept_queue->Remove(op);
        context.Complete(op, ec);
    }
    void FinishRead(ErrorCode ec) noexcept
    {
        reading->queued = true;
        context.Complete(reading, ec);
    }
    void FinishWrite(ErrorCode ec) noexcept
    {
        writing->queued = true;
        context.Complete(writing, ec);
    }
    void ReleaseRead(ReadOperation* op) noexcept
    {
        if (reading == op)
            reading = nullptr;
    }
    void ReleaseWrite(WriteOperation* op) noexcept
    {
        if (writing == op)
            writing = nullptr;
    }

    IoContext& context;
    unsigned references = 1, operations = 0;
    bool closed = false, established = false, local_prepared = false, socket_connect_pending = false;
    ErrorCode terminal = ErrorCode::kNotInitialized;
    UniqueFd socket, timeout;
    DefaultRingChannel channel;
    Channel socket_channel, notify_channel, timeout_channel;
    ConnectOperation* connecting = nullptr;
    ReadOperation* reading       = nullptr;
    WriteOperation* writing      = nullptr;
    StreamOperation* streaming   = nullptr;
    bool stream_paused = false, draining_stream = false;
    ChannelRole side = ChannelRole::kClient;
    unsigned stage   = 0;
    FdExchange exchange;
    uint32_t sequence = 0, pending_commit = 0;
    char* fallback                = nullptr;
    std::size_t fallback_size     = 0;
    char* write_buffer            = nullptr;
    std::size_t write_buffer_size = 0;

 private:
    short Interest() const noexcept
    {
        return (side == ChannelRole::kClient ? stage < 2 : stage >= 2) ? POLLOUT : POLLIN;
    }
    // Encodes frames [0, count) through one batch writer and publishes the complete
    // prefix with a single flush and notification. Size and codec errors leave the
    // stream usable; a pending-byte mismatch or a failed notification closes it.
    template <class Codec, class Getter>
    ErrorCode Publish(Codec& codec, std::size_t count, Getter get, std::size_t& committed) noexcept
    {
        auto batch       = Access::StartWrite(channel);
        ErrorCode result = ErrorCode::kOk;
        std::size_t done = 0;
        bool corrupt     = false;
        while (done < count)
        {
            auto* message = get(done);
            if (!message)
            {
                result = ErrorCode::kInvalidArgument;
                break;
            }
            const auto length = codec.EncodedSize(*message);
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
                result = codec.Encode(*message, {direct + sizeof(header), length});
                if (result == ErrorCode::kOk)
                    batch.CommitReserve(size);
            }
            else
            {
                // Ordinary mappings need staging only for frames crossing the
                // ring tail. Mirrored mappings encode all frames directly.
                result = Reserve(write_buffer, write_buffer_size, length);
                if (result == ErrorCode::kOk)
                    result = codec.Encode(*message, {write_buffer, length});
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
        committed = done;
        if (!done)
        {
            batch.Cancel();
            return result;
        }
        batch.Flush();
        sequence += static_cast<uint32_t>(done);
        const auto notified = Access::Notify(channel);
        if (notified != ErrorCode::kOk)
            Close(notified);
        else if (corrupt)
            Close(result);
        return notified != ErrorCode::kOk ? notified : result;
    }
    static ErrorCode Reserve(char*& buffer, std::size_t& capacity, std::size_t length) noexcept
    {
        if (capacity >= length)
            return ErrorCode::kOk;
        auto* memory = new (std::nothrow) char[length];
        if (!memory)
            return ErrorCode::kNoMemory;
        delete[] buffer;
        buffer   = memory;
        capacity = length;
        return ErrorCode::kOk;
    }
    static void CopySegments(const void* first, uint32_t first_size, const void* second, uint32_t offset, void* output,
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

inline ConnectOperation* AcceptQueue::Waiting() const noexcept
{
    for (auto* op = head_; op; op = op->accept_next)
        if (!op->state->socket)
            return op;
    return nullptr;
}

inline void AcceptQueue::CloseAll(ErrorCode ec) noexcept
{
    while (auto* op = head_)
    {
        // 先摘除再完成：Close 会经 FinishConnect 再次 Remove。
        head_            = op->accept_next;
        op->accept_next  = nullptr;
        op->accept_queue = nullptr;
        op->state->Close(ec);
    }
}

inline ConnectOperation::ConnectOperation(ConnectionState& s) noexcept : state(&s)
{
    s.Retain();
}
inline ConnectOperation::~ConnectOperation()
{
    state->Release();
}
inline ReadOperation::ReadOperation(ConnectionState& s) noexcept : state(&s)
{
    s.Retain();
}
inline ReadOperation::~ReadOperation()
{
    state->Release();
}
inline WriteOperation::WriteOperation(ConnectionState& s, std::size_t length) noexcept : state(&s), size(length)
{
    s.Retain();
}
inline WriteOperation::~WriteOperation()
{
    state->Release();
}
inline StreamOperation::StreamOperation(ConnectionState& s, uint32_t limit) noexcept : state(&s), max_messages(limit)
{
    s.Retain();
}
inline StreamOperation::~StreamOperation()
{
    state->Release();
}

}  // namespace shm::detail
#endif
