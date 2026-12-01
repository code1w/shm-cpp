#ifndef SHM_IPC_CONNECTION_HPP_
#define SHM_IPC_CONNECTION_HPP_
#include <chrono>
#include "endpoint.hpp"
#include "message_codec.hpp"
#include "detail/connection_state.hpp"

namespace shm {
class acceptor;
struct connection_options
{
    std::chrono::milliseconds handshake_timeout{5000};
};
struct receive_options
{
    uint32_t max_messages_per_turn = 256;  // 0 drains until no complete message remains.
};

// A movable, single-context connection. Outstanding operations pin its state;
// destruction cancels waiting operations without invoking application code.
class connection
{
    friend class acceptor;

 public:
    explicit connection(io_context& context) noexcept : context_(&context) {}
    connection(const connection&)            = delete;
    connection& operator=(const connection&) = delete;
    connection(connection&& other) noexcept : context_(other.context_), state_(std::exchange(other.state_, nullptr)) {}
    connection& operator=(connection&& other) noexcept
    {
        if (this != &other)
        {
            close();
            if (state_)
                state_->release_owner();
            context_ = other.context_;
            state_   = std::exchange(other.state_, nullptr);
        }
        return *this;
    }
    ~connection()
    {
        close();
        if (state_)
            state_->release_owner();
    }

    executor get_executor() noexcept { return context_->get_executor(); }
    bool is_open() const noexcept { return state_ && state_->established && !state_->closed; }
    void cancel() noexcept
    {
        if (state_)
            state_->cancel();
    }
    void close() noexcept
    {
        if (state_)
            state_->close();
    }

    // Register once. Normal messages are delivered directly by the data drain;
    // only terminal notification uses the context's completion queue.
    template <class F>
    [[nodiscard]]
    ErrorCode start_receive(F&& handler, receive_options options = {}) noexcept
    {
        using stored = std::decay_t<F>;
        static_assert(std::is_nothrow_invocable_r_v<ErrorCode, stored&, ErrorCode, message_view>,
                      "stream handler must return ErrorCode and be noexcept");
        static_assert(std::is_nothrow_constructible_v<stored, F&&>, "handler storage must be noexcept");
        if (!valid_handler(handler))
            return ErrorCode::kInvalidArgument;
        const auto ec = ready_for_receive();
        if (ec != ErrorCode::kOk)
            return ec;
        struct subscription : detail::stream_operation
        {
            stored handler;
            subscription(detail::connection_state& state, uint32_t limit, F&& f) noexcept
                : detail::stream_operation(state, limit), handler(std::forward<F>(f))
            {
                deliver = [](detail::stream_operation* p, message_view message) noexcept {
                    return static_cast<subscription*>(p)->handler(ErrorCode::kOk, message);
                };
                invoke = [](detail::async_operation* p) noexcept {
                    auto* op          = static_cast<subscription*>(p);
                    const auto result = op->handler(op->result, {});
                    if (result != ErrorCode::kOk)
                        op->state->close(result);
                };
            }
        };
        auto* op =
            context_->make_operation<subscription>(*state_, options.max_messages_per_turn, std::forward<F>(handler));
        if (!op)
            return ErrorCode::kNoMemory;
        state_->commit_previous();
        state_->streaming     = op;
        state_->stream_paused = false;
        context_->begin_operation();
        return ErrorCode::kOk;
    }
    template <class T, class F>
    [[nodiscard]]
    ErrorCode start_receive(T& output, F&& handler, receive_options options = {}) noexcept
    {
        return start_receive(pod_message_codec<T>{}, output, std::forward<F>(handler), options);
    }
    template <class Codec, class T, class F>
    [[nodiscard]]
    ErrorCode start_receive(Codec codec, T& output, F&& handler, receive_options options = {}) noexcept
    {
        using stored = std::decay_t<F>;
        static_assert(std::is_nothrow_invocable_r_v<ErrorCode, stored&, ErrorCode, const T&>,
                      "typed stream handler must return ErrorCode and be noexcept");
        static_assert(std::is_nothrow_constructible_v<stored, F&&> && std::is_nothrow_move_constructible_v<Codec>,
                      "handler and codec storage must be noexcept");
        static_assert(noexcept(codec.decode(const_buffer{}, output)), "codec decode must be noexcept");
        if (!valid_handler(handler))
            return ErrorCode::kInvalidArgument;
        return start_receive(
            [codec = std::move(codec), &output, handler = std::forward<F>(handler)](
                ErrorCode ec, message_view message) mutable noexcept -> ErrorCode {
                if (ec == ErrorCode::kOk)
                {
                    const auto decoded = codec.decode(message.bytes, output);
                    if (decoded != ErrorCode::kOk)
                        return decoded;
                }
                return handler(ec, output);
            },
            options);
    }
    void stop_receive() noexcept
    {
        if (state_)
            state_->stop_stream(ErrorCode::kCancelled);
    }
    [[nodiscard]]
    ErrorCode pause_receive() noexcept
    {
        if (!state_ || !state_->streaming)
            return ErrorCode::kNotInitialized;
        state_->stream_paused = true;
        return ErrorCode::kOk;
    }
    [[nodiscard]]
    ErrorCode resume_receive() noexcept
    {
        if (!state_ || !state_->streaming)
            return ErrorCode::kNotInitialized;
        state_->stream_paused = false;
        return ErrorCode::kOk;
    }
    uint64_t readable_bytes() const noexcept { return is_open() ? state_->channel.Readable() : 0; }
    uint64_t writable_bytes() const noexcept { return is_open() ? state_->channel.WritableBytes() : 0; }

    template <class F>
    [[nodiscard]]
    ErrorCode async_connect(const endpoint& remote, F&& handler, connection_options options = {}) noexcept
    {
        check_handler<F, ErrorCode>();
        if (!valid_handler(handler))
            return ErrorCode::kInvalidArgument;
        if (!remote.valid() || options.handshake_timeout.count() <= 0)
            return ErrorCode::kInvalidArgument;
        auto ec = prepare_state();
        if (ec != ErrorCode::kOk)
            return ec;
        using stored = std::decay_t<F>;
        struct operation : detail::connect_operation
        {
            stored handler;
            operation(detail::connection_state& state, F&& f) noexcept
                : detail::connect_operation(state), handler(std::forward<F>(f))
            {
                invoke = [](detail::async_operation* p) noexcept {
                    auto* op = static_cast<operation*>(p);
                    op->handler(op->result);
                };
            }
        };
        auto* op = context_->make_operation<operation>(*state_, std::forward<F>(handler));
        if (!op)
            return ErrorCode::kNoMemory;
        state_->connecting = op;
        context_->begin_operation();
        UniqueFd socket(::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        if (!socket)
        {
            state_->close(ErrnoToErrorCode(errno));
            return ErrorCode::kOk;
        }
        const auto& address = remote.address();
        const auto rc       = ::connect(socket.Get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        const bool pending  = rc < 0 && errno == EINPROGRESS;
        if (rc < 0 && !pending)
        {
            state_->close(ErrnoToErrorCode(errno));
            return ErrorCode::kOk;
        }
        ec = state_->begin_handshake(std::move(socket), ChannelRole::kClient, options.handshake_timeout, pending);
        if (ec != ErrorCode::kOk)
            state_->close(ec);
        return ErrorCode::kOk;
    }

    template <class F>
    [[nodiscard]]
    ErrorCode async_receive_message(F&& handler) noexcept
    {
        check_handler<F, ErrorCode, message_view>();
        if (!valid_handler(handler))
            return ErrorCode::kInvalidArgument;
        const auto ec = ready_for_receive();
        if (ec != ErrorCode::kOk)
            return ec;
        using stored = std::decay_t<F>;
        struct operation : detail::read_operation
        {
            stored handler;
            operation(detail::connection_state& state, F&& f) noexcept
                : detail::read_operation(state), handler(std::forward<F>(f))
            {
                invoke = [](detail::async_operation* p) noexcept {
                    auto* op = static_cast<operation*>(p);
                    op->state->release_read(op);
                    op->handler(op->result, op->result == ErrorCode::kOk ? op->view : message_view{});
                };
            }
        };
        auto* op = context_->make_operation<operation>(*state_, std::forward<F>(handler));
        if (!op)
            return ErrorCode::kNoMemory;
        state_->commit_previous();
        state_->reading = op;
        context_->begin_operation();
        state_->progress();
        return ErrorCode::kOk;
    }

    template <class T, class F>
    [[nodiscard]]
    ErrorCode async_receive_message(T& output, F&& handler) noexcept
    {
        return async_receive_message(pod_message_codec<T>{}, output, std::forward<F>(handler));
    }

    template <class Codec, class T, class F>
    [[nodiscard]]
    ErrorCode async_receive_message(Codec codec, T& output, F&& handler) noexcept
    {
        check_handler<F, ErrorCode>();
        if (!valid_handler(handler))
            return ErrorCode::kInvalidArgument;
        static_assert(std::is_nothrow_move_constructible_v<Codec>, "codec storage must be noexcept");
        static_assert(noexcept(codec.decode(const_buffer{}, output)), "codec decode must be noexcept");
        return async_receive_message([codec = std::move(codec), &output, handler = std::forward<F>(handler)](
                                         ErrorCode ec, message_view view) mutable noexcept {
            if (ec == ErrorCode::kOk)
                ec = codec.decode(view.bytes, output);
            handler(ec);
        });
    }

    template <class F>
    [[nodiscard]]
    ErrorCode async_receive(mutable_buffer output, F&& handler) noexcept
    {
        check_handler<F, ErrorCode, std::size_t>();
        if (!valid_handler(handler) || (!output.data && output.size))
            return ErrorCode::kInvalidArgument;
        return async_receive_message(
            [output, handler = std::forward<F>(handler)](ErrorCode ec, message_view view) mutable noexcept {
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
    ErrorCode async_send(const_buffer input, F&& handler) noexcept
    {
        if (!input.data && input.size)
            return ErrorCode::kInvalidArgument;
        struct raw_codec
        {
            std::size_t encoded_size(const const_buffer& b) const noexcept { return b.size; }
            ErrorCode encode(const const_buffer& b, mutable_buffer out) const noexcept
            {
                if (b.size)
                    std::memcpy(out.data, b.data, b.size);
                return ErrorCode::kOk;
            }
        };
        // The descriptor is copied; the underlying bytes are borrowed until completion.
        return start_send(raw_codec{}, input, std::forward<F>(handler));
    }

    template <class T, class F>
    [[nodiscard]]
    ErrorCode async_send_message(const T& input, F&& handler) noexcept
    {
        return async_send_message(pod_message_codec<T>{}, input, std::forward<F>(handler));
    }

    template <class Codec, class T, class F>
    [[nodiscard]]
    ErrorCode async_send_message(Codec codec, const T& input, F&& handler) noexcept
    {
        return start_send(std::move(codec), input, std::forward<F>(handler));
    }

    // A synchronous nonblocking operation, like Asio's error-code write path.
    // kOk means published; kWouldBlock leaves the message unaccepted. This is
    // useful for bounded bursts without allocating a completion per message.
    template <class T>
    [[nodiscard]]
    ErrorCode try_send_message(const T& input) noexcept
    {
        return try_send_message(pod_message_codec<T>{}, input);
    }
    template <class Codec, class T>
    [[nodiscard]]
    ErrorCode try_send_message(Codec codec, const T& input) noexcept
    {
        static_assert(noexcept(codec.encoded_size(input))&& noexcept(codec.encode(input, mutable_buffer{})),
                      "codec operations must be noexcept");
        if (!is_open())
            return state_ && state_->closed ? state_->terminal : ErrorCode::kNotInitialized;
        if (state_->writing)
            return ErrorCode::kWouldBlock;
        const auto length = codec.encoded_size(input);
        if (length > DefaultRingChannel::kMaxWriteSize - sizeof(MsgHeader))
            return ErrorCode::kInvalidArgument;
        struct operation : detail::write_operation
        {
            Codec& codec;
            const T& input;
            operation(detail::connection_state& state, std::size_t size, Codec& c, const T& message) noexcept
                : detail::write_operation(state, size), codec(c), input(message)
            {
                encode = [](detail::write_operation* p, mutable_buffer out) noexcept {
                    auto* op = static_cast<operation*>(p);
                    return op->codec.encode(op->input, out);
                };
            }
        } op(*state_, length, codec, input);
        state_->writing = &op;
        const auto ec   = state_->send_frame();
        state_->writing = nullptr;
        if (ec != ErrorCode::kOk && ec != ErrorCode::kWouldBlock && ec != ErrorCode::kNoMemory)
            state_->close(ec);
        return ec;
    }
    // Synchronous, owner-thread batch send. Inputs are borrowed only for this
    // call; codecs must not reenter connection/context management. The complete
    // prefix is published once and committed reports its message count even if
    // notification fails. Retry only [committed, count), never the prefix.
    // Empty batches are successful no-ops, including on unopened connections.
    // Encoding/input errors keep the stream usable; notification errors close it.
    template <class T, std::enable_if_t<!std::is_pointer_v<T>, int> = 0>
    [[nodiscard]]
    ErrorCode try_send_messages(const T* messages, std::size_t count, std::size_t& committed) noexcept
    {
        return try_send_messages(pod_message_codec<T>{}, messages, count, committed);
    }
    template <class Codec, class T, std::enable_if_t<!std::is_pointer_v<T>, int> = 0>
    [[nodiscard]]
    ErrorCode try_send_messages(Codec codec, const T* messages, std::size_t count, std::size_t& committed) noexcept
    {
        committed = 0;
        if (!messages && count)
            return ErrorCode::kInvalidArgument;
        return try_send_messages_impl<T>(
            codec, count, [messages](std::size_t i) noexcept { return messages + i; }, committed);
    }
    // Pointer arrays allow a queue's separately owned PB objects to be sent
    // without copying the objects into a contiguous array.
    template <class T>
    [[nodiscard]]
    ErrorCode try_send_messages(T* const* messages, std::size_t count, std::size_t& committed) noexcept
    {
        return try_send_messages(pod_message_codec<std::remove_const_t<T>>{}, messages, count, committed);
    }
    template <class Codec, class T>
    [[nodiscard]]
    ErrorCode try_send_messages(Codec codec, T* const* messages, std::size_t count, std::size_t& committed) noexcept
    {
        committed = 0;
        if (!messages && count)
            return ErrorCode::kInvalidArgument;
        return try_send_messages_impl<std::remove_const_t<T>>(
            codec, count, [messages](std::size_t i) noexcept { return messages[i]; }, committed);
    }
    [[nodiscard]]
    ErrorCode try_send(const_buffer input) noexcept
    {
        if (!input.data && input.size)
            return ErrorCode::kInvalidArgument;
        struct raw_codec
        {
            std::size_t encoded_size(const const_buffer& b) const noexcept { return b.size; }
            ErrorCode encode(const const_buffer& b, mutable_buffer out) const noexcept
            {
                if (b.size)
                    std::memcpy(out.data, b.data, b.size);
                return ErrorCode::kOk;
            }
        };
        return try_send_message(raw_codec{}, input);
    }

 private:
    template <class T, class Codec, class Getter>
    ErrorCode try_send_messages_impl(Codec& codec, std::size_t count, Getter get, std::size_t& committed) noexcept
    {
        static_assert(noexcept(codec.encoded_size(std::declval<const T&>()))&& noexcept(
                          codec.encode(std::declval<const T&>(), mutable_buffer{})),
                      "codec operations must be noexcept");
        if (!count)
            return ErrorCode::kOk;
        if (!is_open())
            return state_ && state_->closed ? state_->terminal : ErrorCode::kNotInitialized;
        if (state_->writing)
            return ErrorCode::kWouldBlock;
        return state_->send_frames(codec, count, get, committed);
    }

    template <class F, class... Args>
    static constexpr void check_handler() noexcept
    {
        static_assert(std::is_nothrow_invocable_r_v<void, std::decay_t<F>&, Args...>,
                      "completion handler must be noexcept");
        static_assert(std::is_nothrow_constructible_v<std::decay_t<F>, F&&>, "handler storage must be noexcept");
    }
    template <class F>
    static bool valid_handler(const F& handler) noexcept
    {
        if constexpr (std::is_pointer_v<std::decay_t<F>>)
            return handler != nullptr;
        else
            return true;
    }
    ErrorCode prepare_state() noexcept
    {
        if (context_->status() != ErrorCode::kOk)
            return context_->status();
        if (state_ && !state_->closed &&
            (state_->established || state_->connecting || state_->reading || state_->writing || state_->streaming))
            return ErrorCode::kInvalidArgument;
        if (state_)
        {
            state_->release_owner();
            state_ = nullptr;
        }
        state_ = new (std::nothrow) detail::connection_state(*context_);
        return state_ ? ErrorCode::kOk : ErrorCode::kNoMemory;
    }
    ErrorCode ready_for_receive() const noexcept
    {
        if (!is_open())
            return state_ && state_->closed ? state_->terminal : ErrorCode::kNotInitialized;
        return state_->reading || state_->streaming || state_->draining_stream ? ErrorCode::kInvalidArgument
                                                                               : ErrorCode::kOk;
    }
    template <class Codec, class T, class F>
    ErrorCode start_send(Codec codec, const T& input, F&& handler) noexcept
    {
        check_handler<F, ErrorCode, std::size_t>();
        if (!valid_handler(handler))
            return ErrorCode::kInvalidArgument;
        static_assert(std::is_nothrow_move_constructible_v<Codec>, "codec storage must be noexcept");
        static_assert(noexcept(codec.encoded_size(input)), "codec size must be noexcept");
        static_assert(noexcept(codec.encode(input, mutable_buffer{})), "codec encode must be noexcept");
        if (!is_open())
            return state_ && state_->closed ? state_->terminal : ErrorCode::kNotInitialized;
        if (state_->writing)
            return ErrorCode::kInvalidArgument;
        const auto length = codec.encoded_size(input);
        if (length > DefaultRingChannel::kMaxWriteSize - sizeof(MsgHeader))
            return ErrorCode::kInvalidArgument;
        using stored = std::decay_t<F>;
        // Buffer descriptors are values; typed messages remain caller-owned.
        using input_storage = std::conditional_t<std::is_same_v<T, const_buffer>, const_buffer, const T*>;
        struct operation : detail::write_operation
        {
            Codec codec;
            input_storage input;
            stored handler;
            operation(detail::connection_state& s, std::size_t length, Codec c, const T& value, F&& f) noexcept
                : detail::write_operation(s, length),
                  codec(std::move(c)),
                  input(store(value)),
                  handler(std::forward<F>(f))
            {
                encode = [](detail::write_operation* p, mutable_buffer out) noexcept {
                    auto* op = static_cast<operation*>(p);
                    if constexpr (std::is_same_v<T, const_buffer>)
                        return op->codec.encode(op->input, out);
                    else
                        return op->codec.encode(*op->input, out);
                };
                invoke = [](detail::async_operation* p) noexcept {
                    auto* op = static_cast<operation*>(p);
                    op->state->release_write(op);
                    op->handler(op->result, op->result == ErrorCode::kOk ? op->size : 0);
                };
            }
            static input_storage store(const T& value) noexcept
            {
                if constexpr (std::is_same_v<T, const_buffer>)
                    return value;
                else
                    return &value;
            }
        };
        auto* op =
            context_->make_operation<operation>(*state_, length, std::move(codec), input, std::forward<F>(handler));
        if (!op)
            return ErrorCode::kNoMemory;
        state_->writing = op;
        context_->begin_operation();
        state_->progress();
        return ErrorCode::kOk;
    }
    io_context* context_;
    detail::connection_state* state_ = nullptr;
};
}  // namespace shm
#endif
