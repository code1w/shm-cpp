#ifndef SHM_IPC_ACCEPTOR_HPP_
#define SHM_IPC_ACCEPTOR_HPP_
#include "connection.hpp"

namespace shm {
class acceptor
{
 public:
    explicit acceptor(io_context& context) noexcept : context_(context) {}
    acceptor(const acceptor&)            = delete;
    acceptor& operator=(const acceptor&) = delete;
    ~acceptor()
    {
        const auto ec = close();
        (void)ec;
    }
    bool is_open() const noexcept { return bool(socket_); }
    executor get_executor() noexcept { return context_.get_executor(); }

    [[nodiscard]]
    ErrorCode open(const endpoint& local, int backlog = 16) noexcept
    {
        if (!local.valid() || backlog <= 0 || is_open())
            return ErrorCode::kInvalidArgument;
        if (context_.status() != ErrorCode::kOk)
            return context_.status();
        const auto cleanup = cleanup_path();
        if (cleanup != ErrorCode::kOk)
            return cleanup;
        UniqueFd fd;
        auto ec = ListenUnixSocket(local.path(), &fd, backlog);
        if (ec != ErrorCode::kOk)
            return ec;
        local_ = local;
        struct stat st
        {};
        if (::lstat(local.path(), &st) < 0)
        {
            fd.Reset();
            return ErrnoToErrorCode(errno);
        }
        device_          = st.st_dev;
        inode_           = st.st_ino;
        owns_path_       = true;
        const auto flags = ::fcntl(fd.Get(), F_GETFL);
        if (flags < 0 || ::fcntl(fd.Get(), F_SETFL, flags | O_NONBLOCK) < 0)
        {
            ec = ErrnoToErrorCode(errno);
            fd.Reset();
            cleanup_path();
            return ec;
        }
        watch_.fd     = fd.Get();
        watch_.events = 0;
        watch_.object = this;
        watch_.ready  = [](void* p, short) noexcept { static_cast<acceptor*>(p)->on_ready(); };
        ec            = context_.watch(watch_);
        if (ec != ErrorCode::kOk)
        {
            fd.Reset();
            cleanup_path();
            return ec;
        }
        socket_ = std::move(fd);
        return ErrorCode::kOk;
    }
    void cancel() noexcept
    {
        while (pending_)
            pending_->state->close(ErrorCode::kCancelled);
    }
    [[nodiscard]]
    ErrorCode close() noexcept
    {
        cancel();
        context_.unwatch(watch_);
        socket_.Reset();
        return cleanup_path();
    }

    template <class F>
    [[nodiscard]]
    ErrorCode async_accept(connection& peer, F&& handler, connection_options options = {}) noexcept
    {
        connection::check_handler<F, ErrorCode>();
        if (!connection::valid_handler(handler))
            return ErrorCode::kInvalidArgument;
        if (!is_open())
            return ErrorCode::kNotInitialized;
        if (peer.context_ != &context_ || options.handshake_timeout.count() <= 0)
            return ErrorCode::kInvalidArgument;
        auto ec = peer.prepare_state();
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
        auto* op = context_.make_operation<operation>(*peer.state_, std::forward<F>(handler));
        if (!op)
            return ErrorCode::kNoMemory;
        op->acceptor_owner  = this;
        op->detach_acceptor = [](detail::connect_operation* op) noexcept {
            auto* self = static_cast<acceptor*>(op->acceptor_owner);
            for (auto** link = &self->pending_; *link; link = &(*link)->accept_next)
                if (*link == op)
                {
                    *link = op->accept_next;
                    break;
                }
            self->watch_.events = self->waiting_accept() ? POLLIN : 0;
            op->acceptor_owner  = nullptr;
            op->detach_acceptor = nullptr;
        };
        op->accept_next            = pending_;
        pending_                   = op;
        op->handshake_timeout      = options.handshake_timeout;
        peer.state_->connecting    = op;
        watch_.events              = POLLIN;
        context_.begin_operation();
        on_ready();
        return ErrorCode::kOk;
    }

 private:
    void on_ready() noexcept
    {
        while (auto* op = waiting_accept())
        {
            int fd;
            do
            {
                fd = ::accept4(socket_.Get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            } while (fd < 0 && errno == EINTR);
            if (fd < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                return;
            auto* state = op->state;
            if (fd < 0)
            {
                state->close(ErrnoToErrorCode(errno));
                continue;
            }
            const auto ec = state->begin_handshake(UniqueFd(fd), ChannelRole::kServer, op->handshake_timeout);
            if (ec != ErrorCode::kOk)
                state->close(ec);
        }
        watch_.events = 0;
    }
    detail::connect_operation* waiting_accept() noexcept
    {
        for (auto* op = pending_; op; op = op->accept_next)
            if (!op->state->socket)
                return op;
        return nullptr;
    }
    ErrorCode cleanup_path() noexcept
    {
        if (!owns_path_)
            return ErrorCode::kOk;
        struct stat st
        {};
        if (::lstat(local_.path(), &st) < 0)
        {
            if (errno == ENOENT)
            {
                owns_path_ = false;
                return ErrorCode::kOk;
            }
            return ErrnoToErrorCode(errno);
        }
        if (st.st_dev == device_ && st.st_ino == inode_ && ::unlink(local_.path()) < 0)
            return ErrnoToErrorCode(errno);
        owns_path_ = false;
        return ErrorCode::kOk;
    }
    io_context& context_;
    UniqueFd socket_;
    endpoint local_{""};
    dev_t device_   = 0;
    ino_t inode_    = 0;
    bool owns_path_ = false;
    detail::reactor_watch watch_;
    detail::connect_operation* pending_ = nullptr;
};
}  // namespace shm
#endif
