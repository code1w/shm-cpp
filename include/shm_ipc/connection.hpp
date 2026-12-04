#ifndef SHM_IPC_CONNECTION_HPP_
#define SHM_IPC_CONNECTION_HPP_
#include <chrono>
#include "endpoint.hpp"
#include "message_codec.hpp"
#include "detail/connection_state.hpp"

namespace shm {
class Acceptor;
struct ConnectionOptions
{
    std::chrono::milliseconds handshake_timeout{5000};
};
struct ReceiveOptions
{
    uint32_t max_messages_per_turn = 256;  // 0 drains until no complete message remains.
};

// A movable, single-context connection. Outstanding operations pin its state;
// destruction cancels waiting operations without invoking application code.
class Connection
{
    friend class Acceptor;

 public:
    explicit Connection(IoContext& context) noexcept : context_(&context) {}
    Connection(const Connection&)            = delete;
    Connection& operator=(const Connection&) = delete;
    Connection(Connection&& other) noexcept : context_(other.context_), state_(std::exchange(other.state_, nullptr)) {}
    Connection& operator=(Connection&& other) noexcept
    {
        if (this != &other)
        {
            Close();
            if (state_)
                state_->ReleaseOwner();
            context_ = other.context_;
            state_   = std::exchange(other.state_, nullptr);
        }
        return *this;
    }
    ~Connection()
    {
        Close();
        if (state_)
            state_->ReleaseOwner();
    }

    Executor GetExecutor() noexcept
    {
        return context_->GetExecutor();
    }
    bool IsOpen() const noexcept
    {
        return state_ && state_->established && !state_->closed;
    }
    void Cancel() noexcept
    {
        if (state_)
            state_->Cancel();
    }
    void Close() noexcept
    {
        if (state_)
            state_->Close();
    }

    // Register once. Normal messages are delivered directly by the data drain;
    // only terminal notification uses the context's completion queue.
    template <class F>
    [[nodiscard]]
    ErrorCode StartReceive(F&& handler, ReceiveOptions options = {}) noexcept
    {
        using Stored = std::decay_t<F>;
        static_assert(std::is_nothrow_invocable_r_v<ErrorCode, Stored&, ErrorCode, MessageView>,
                      "stream handler must return ErrorCode and be noexcept");
        static_assert(std::is_nothrow_constructible_v<Stored, F&&>, "handler storage must be noexcept");
        if (!ValidHandler(handler))
            return ErrorCode::kInvalidArgument;
        const auto ec = ReadyForReceive();
        if (ec != ErrorCode::kOk)
            return ec;
        struct Subscription : detail::StreamOperation
        {
            Stored handler;
            Subscription(detail::ConnectionState& state, uint32_t limit, F&& f) noexcept
                : detail::StreamOperation(state, limit), handler(std::forward<F>(f))
            {
                deliver = [](detail::StreamOperation* p, MessageView message) noexcept {
                    return static_cast<Subscription*>(p)->handler(ErrorCode::kOk, message);
                };
                invoke = [](detail::AsyncOperation* p) noexcept {
                    auto* op          = static_cast<Subscription*>(p);
                    const auto result = op->handler(op->result, {});
                    if (result != ErrorCode::kOk)
                        op->state->Close(result);
                };
            }
        };
        auto* op =
            context_->MakeOperation<Subscription>(*state_, options.max_messages_per_turn, std::forward<F>(handler));
        if (!op)
            return ErrorCode::kNoMemory;
        state_->CommitPrevious();
        state_->streaming     = op;
        state_->stream_paused = false;
        context_->BeginOperation();
        return ErrorCode::kOk;
    }
    template <class T, class F>
    [[nodiscard]]
    ErrorCode StartReceive(T& output, F&& handler, ReceiveOptions options = {}) noexcept
    {
        return StartReceive(PodMessageCodec<T>{}, output, std::forward<F>(handler), options);
    }
    template <class Codec, class T, class F>
    [[nodiscard]]
    ErrorCode StartReceive(Codec codec, T& output, F&& handler, ReceiveOptions options = {}) noexcept
    {
        using Stored = std::decay_t<F>;
        static_assert(std::is_nothrow_invocable_r_v<ErrorCode, Stored&, ErrorCode, const T&>,
                      "typed stream handler must return ErrorCode and be noexcept");
        static_assert(std::is_nothrow_constructible_v<Stored, F&&> && std::is_nothrow_move_constructible_v<Codec>,
                      "handler and codec storage must be noexcept");
        static_assert(noexcept(codec.Decode(ConstBuffer{}, output)), "codec decode must be noexcept");
        if (!ValidHandler(handler))
            return ErrorCode::kInvalidArgument;
        return StartReceive(
            [codec = std::move(codec), &output, handler = std::forward<F>(handler)](
                ErrorCode ec, MessageView message) mutable noexcept -> ErrorCode {
                if (ec == ErrorCode::kOk)
                {
                    const auto decoded = codec.Decode(message.bytes, output);
                    if (decoded != ErrorCode::kOk)
                        return decoded;
                }
                return handler(ec, output);
            },
            options);
    }
    void StopReceive() noexcept
    {
        if (state_)
            state_->StopStream(ErrorCode::kCancelled);
    }
    [[nodiscard]]
    ErrorCode PauseReceive() noexcept
    {
        if (!state_ || !state_->streaming)
            return ErrorCode::kNotInitialized;
        state_->stream_paused = true;
        return ErrorCode::kOk;
    }
    [[nodiscard]]
    ErrorCode ResumeReceive() noexcept
    {
        if (!state_ || !state_->streaming)
            return ErrorCode::kNotInitialized;
        state_->stream_paused = false;
        return ErrorCode::kOk;
    }
    uint64_t ReadableBytes() const noexcept
    {
        return IsOpen() ? state_->channel.Readable() : 0;
    }
    uint64_t WritableBytes() const noexcept
    {
        return IsOpen() ? state_->channel.WritableBytes() : 0;
    }

    template <class F>
    [[nodiscard]]
    ErrorCode AsyncConnect(const Endpoint& remote, F&& handler, ConnectionOptions options = {}) noexcept
    {
        CheckHandler<F, ErrorCode>();
        if (!ValidHandler(handler))
            return ErrorCode::kInvalidArgument;
        if (!remote.Valid() || options.handshake_timeout.count() <= 0)
            return ErrorCode::kInvalidArgument;
        auto ec = PrepareState();
        if (ec != ErrorCode::kOk)
            return ec;
        using Stored = std::decay_t<F>;
        struct Operation : detail::ConnectOperation
        {
            Stored handler;
            Operation(detail::ConnectionState& state, F&& f) noexcept
                : detail::ConnectOperation(state), handler(std::forward<F>(f))
            {
                invoke = [](detail::AsyncOperation* p) noexcept {
                    auto* op = static_cast<Operation*>(p);
                    op->handler(op->result);
                };
            }
        };
        auto* op = context_->MakeOperation<Operation>(*state_, std::forward<F>(handler));
        if (!op)
            return ErrorCode::kNoMemory;
        state_->connecting = op;
        context_->BeginOperation();
        UniqueFd socket(::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        if (!socket)
        {
            state_->Close(ErrnoToErrorCode(errno));
            return ErrorCode::kOk;
        }
        const auto& address = remote.Address();
        const auto rc       = ::connect(socket.Get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        const bool pending  = rc < 0 && errno == EINPROGRESS;
        if (rc < 0 && !pending)
        {
            state_->Close(ErrnoToErrorCode(errno));
            return ErrorCode::kOk;
        }
        ec = state_->BeginHandshake(std::move(socket), ChannelRole::kClient, options.handshake_timeout, pending);
        if (ec != ErrorCode::kOk)
            state_->Close(ec);
        return ErrorCode::kOk;
    }

    template <class F>
    [[nodiscard]]
    ErrorCode AsyncReceiveMessage(F&& handler) noexcept
    {
        CheckHandler<F, ErrorCode, MessageView>();
        if (!ValidHandler(handler))
            return ErrorCode::kInvalidArgument;
        const auto ec = ReadyForReceive();
        if (ec != ErrorCode::kOk)
            return ec;
        using Stored = std::decay_t<F>;
        struct Operation : detail::ReadOperation
        {
            Stored handler;
            Operation(detail::ConnectionState& state, F&& f) noexcept
                : detail::ReadOperation(state), handler(std::forward<F>(f))
            {
                invoke = [](detail::AsyncOperation* p) noexcept {
                    auto* op = static_cast<Operation*>(p);
                    op->state->ReleaseRead(op);
                    op->handler(op->result, op->result == ErrorCode::kOk ? op->view : MessageView{});
                };
            }
        };
        auto* op = context_->MakeOperation<Operation>(*state_, std::forward<F>(handler));
        if (!op)
            return ErrorCode::kNoMemory;
        state_->CommitPrevious();
        state_->reading = op;
        context_->BeginOperation();
        state_->Progress();
        return ErrorCode::kOk;
    }

    template <class T, class F>
    [[nodiscard]]
    ErrorCode AsyncReceiveMessage(T& output, F&& handler) noexcept
    {
        return AsyncReceiveMessage(PodMessageCodec<T>{}, output, std::forward<F>(handler));
    }

    template <class Codec, class T, class F>
    [[nodiscard]]
    ErrorCode AsyncReceiveMessage(Codec codec, T& output, F&& handler) noexcept
    {
        CheckHandler<F, ErrorCode>();
        if (!ValidHandler(handler))
            return ErrorCode::kInvalidArgument;
        static_assert(std::is_nothrow_move_constructible_v<Codec>, "codec storage must be noexcept");
        static_assert(noexcept(codec.Decode(ConstBuffer{}, output)), "codec decode must be noexcept");
        return AsyncReceiveMessage([codec = std::move(codec), &output, handler = std::forward<F>(handler)](
                                       ErrorCode ec, MessageView view) mutable noexcept {
            if (ec == ErrorCode::kOk)
                ec = codec.Decode(view.bytes, output);
            handler(ec);
        });
    }

    template <class F>
    [[nodiscard]]
    ErrorCode AsyncReceive(MutableBuffer output, F&& handler) noexcept
    {
        CheckHandler<F, ErrorCode, std::size_t>();
        if (!ValidHandler(handler) || (!output.data && output.size))
            return ErrorCode::kInvalidArgument;
        return AsyncReceiveMessage(
            [output, handler = std::forward<F>(handler)](ErrorCode ec, MessageView view) mutable noexcept {
                std::size_t size = 0;
                if (ec == ErrorCode::kOk)
                {
                    if (view.bytes.size > output.size)
                        ec = ErrorCode::kSizeMismatch;
                    else
                    {
                        size = view.bytes.size;
                        if (size)
                            std::memcpy(output.data, view.bytes.data, size);
                    }
                }
                handler(ec, size);
            });
    }

    template <class F>
    [[nodiscard]]
    ErrorCode AsyncSend(ConstBuffer input, F&& handler) noexcept
    {
        if (!input.data && input.size)
            return ErrorCode::kInvalidArgument;
        // The descriptor is copied; the underlying bytes are borrowed until completion.
        return StartSend(RawMessageCodec{}, input, std::forward<F>(handler));
    }

    template <class T, class F>
    [[nodiscard]]
    ErrorCode AsyncSendMessage(const T& input, F&& handler) noexcept
    {
        return AsyncSendMessage(PodMessageCodec<T>{}, input, std::forward<F>(handler));
    }

    template <class Codec, class T, class F>
    [[nodiscard]]
    ErrorCode AsyncSendMessage(Codec codec, const T& input, F&& handler) noexcept
    {
        return StartSend(std::move(codec), input, std::forward<F>(handler));
    }

    // A synchronous nonblocking operation, like Asio's error-code write path.
    // kOk means published; kWouldBlock leaves the message unaccepted. This is
    // useful for bounded bursts without allocating a completion per message.
    template <class T>
    [[nodiscard]]
    ErrorCode TrySendMessage(const T& input) noexcept
    {
        return TrySendMessage(PodMessageCodec<T>{}, input);
    }
    template <class Codec, class T>
    [[nodiscard]]
    ErrorCode TrySendMessage(Codec codec, const T& input) noexcept
    {
        std::size_t committed = 0;
        return TrySendMessagesImpl<T>(
            codec, 1, [&input](std::size_t) noexcept { return &input; }, committed);
    }
    // Synchronous, owner-thread batch send. Inputs are borrowed only for this
    // call; codecs must not reenter connection/context management. The complete
    // prefix is published once and committed reports its message count even if
    // notification fails. Retry only [committed, count), never the prefix.
    // Empty batches are successful no-ops, including on unopened connections.
    // Encoding/input errors keep the stream usable; notification errors close it.
    template <class T, std::enable_if_t<!std::is_pointer_v<T>, int> = 0>
    [[nodiscard]]
    ErrorCode TrySendMessages(const T* messages, std::size_t count, std::size_t& committed) noexcept
    {
        return TrySendMessages(PodMessageCodec<T>{}, messages, count, committed);
    }
    template <class Codec, class T, std::enable_if_t<!std::is_pointer_v<T>, int> = 0>
    [[nodiscard]]
    ErrorCode TrySendMessages(Codec codec, const T* messages, std::size_t count, std::size_t& committed) noexcept
    {
        committed = 0;
        if (!messages && count)
            return ErrorCode::kInvalidArgument;
        return TrySendMessagesImpl<T>(
            codec, count, [messages](std::size_t i) noexcept { return messages + i; }, committed);
    }
    // Pointer arrays allow a queue's separately owned PB objects to be sent
    // without copying the objects into a contiguous array.
    template <class T>
    [[nodiscard]]
    ErrorCode TrySendMessages(T* const* messages, std::size_t count, std::size_t& committed) noexcept
    {
        return TrySendMessages(PodMessageCodec<std::remove_const_t<T>>{}, messages, count, committed);
    }
    template <class Codec, class T>
    [[nodiscard]]
    ErrorCode TrySendMessages(Codec codec, T* const* messages, std::size_t count, std::size_t& committed) noexcept
    {
        committed = 0;
        if (!messages && count)
            return ErrorCode::kInvalidArgument;
        return TrySendMessagesImpl<std::remove_const_t<T>>(
            codec, count, [messages](std::size_t i) noexcept { return messages[i]; }, committed);
    }
    [[nodiscard]]
    ErrorCode TrySend(ConstBuffer input) noexcept
    {
        if (!input.data && input.size)
            return ErrorCode::kInvalidArgument;
        return TrySendMessage(RawMessageCodec{}, input);
    }

 private:
    template <class T, class Codec, class Getter>
    ErrorCode TrySendMessagesImpl(Codec& codec, std::size_t count, Getter get, std::size_t& committed) noexcept
    {
        static_assert(noexcept(codec.EncodedSize(std::declval<const T&>()))&& noexcept(
                          codec.Encode(std::declval<const T&>(), MutableBuffer{})),
                      "codec operations must be noexcept");
        if (!count)
            return ErrorCode::kOk;
        if (!IsOpen())
            return state_ && state_->closed ? state_->terminal : ErrorCode::kNotInitialized;
        if (state_->writing)
            return ErrorCode::kWouldBlock;
        return state_->SendFrames(codec, count, get, committed);
    }

    template <class F, class... Args>
    static constexpr void CheckHandler() noexcept
    {
        static_assert(std::is_nothrow_invocable_r_v<void, std::decay_t<F>&, Args...>,
                      "completion handler must be noexcept");
        static_assert(std::is_nothrow_constructible_v<std::decay_t<F>, F&&>, "handler storage must be noexcept");
    }
    template <class F>
    static bool ValidHandler(const F& handler) noexcept
    {
        if constexpr (std::is_pointer_v<std::decay_t<F>>)
            return handler != nullptr;
        else
            return true;
    }
    ErrorCode PrepareState() noexcept
    {
        if (context_->Status() != ErrorCode::kOk)
            return context_->Status();
        if (state_ && !state_->closed &&
            (state_->established || state_->connecting || state_->reading || state_->writing || state_->streaming))
            return ErrorCode::kInvalidArgument;
        if (state_)
        {
            state_->ReleaseOwner();
            state_ = nullptr;
        }
        state_ = new (std::nothrow) detail::ConnectionState(*context_);
        return state_ ? ErrorCode::kOk : ErrorCode::kNoMemory;
    }
    ErrorCode ReadyForReceive() const noexcept
    {
        if (!IsOpen())
            return state_ && state_->closed ? state_->terminal : ErrorCode::kNotInitialized;
        return state_->reading || state_->streaming || state_->draining_stream ? ErrorCode::kInvalidArgument
                                                                               : ErrorCode::kOk;
    }
    template <class Codec, class T, class F>
    ErrorCode StartSend(Codec codec, const T& input, F&& handler) noexcept
    {
        CheckHandler<F, ErrorCode, std::size_t>();
        if (!ValidHandler(handler))
            return ErrorCode::kInvalidArgument;
        static_assert(std::is_nothrow_move_constructible_v<Codec>, "codec storage must be noexcept");
        static_assert(noexcept(codec.EncodedSize(input)), "codec size must be noexcept");
        static_assert(noexcept(codec.Encode(input, MutableBuffer{})), "codec encode must be noexcept");
        if (!IsOpen())
            return state_ && state_->closed ? state_->terminal : ErrorCode::kNotInitialized;
        if (state_->writing)
            return ErrorCode::kInvalidArgument;
        const auto length = codec.EncodedSize(input);
        if (length > DefaultRingChannel::kMaxWriteSize - sizeof(MsgHeader))
            return ErrorCode::kInvalidArgument;
        using Stored = std::decay_t<F>;
        // Buffer descriptors are values; typed messages remain caller-owned.
        using InputStorage = std::conditional_t<std::is_same_v<T, ConstBuffer>, ConstBuffer, const T*>;
        struct Operation : detail::WriteOperation
        {
            Codec codec;
            InputStorage input;
            Stored handler;
            Operation(detail::ConnectionState& s, std::size_t length, Codec c, const T& value, F&& f) noexcept
                : detail::WriteOperation(s, length),
                  codec(std::move(c)),
                  input(Store(value)),
                  handler(std::forward<F>(f))
            {
                encode = [](detail::WriteOperation* p, MutableBuffer out) noexcept {
                    auto* op = static_cast<Operation*>(p);
                    if constexpr (std::is_same_v<T, ConstBuffer>)
                        return op->codec.Encode(op->input, out);
                    else
                        return op->codec.Encode(*op->input, out);
                };
                invoke = [](detail::AsyncOperation* p) noexcept {
                    auto* op = static_cast<Operation*>(p);
                    op->state->ReleaseWrite(op);
                    op->handler(op->result, op->result == ErrorCode::kOk ? op->size : 0);
                };
            }
            static InputStorage Store(const T& value) noexcept
            {
                if constexpr (std::is_same_v<T, ConstBuffer>)
                    return value;
                else
                    return &value;
            }
        };
        auto* op =
            context_->MakeOperation<Operation>(*state_, length, std::move(codec), input, std::forward<F>(handler));
        if (!op)
            return ErrorCode::kNoMemory;
        state_->writing = op;
        context_->BeginOperation();
        state_->Progress();
        return ErrorCode::kOk;
    }
    IoContext* context_;
    detail::ConnectionState* state_ = nullptr;
};
}  // namespace shm
#endif
