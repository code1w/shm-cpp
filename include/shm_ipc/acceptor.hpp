#ifndef SHM_IPC_ACCEPTOR_HPP_
#define SHM_IPC_ACCEPTOR_HPP_
#include "connection.hpp"

namespace shm {
class Acceptor
{
 public:
    explicit Acceptor(IoContext& context) noexcept : context_(context) {}
    Acceptor(const Acceptor&)            = delete;
    Acceptor& operator=(const Acceptor&) = delete;
    ~Acceptor()
    {
        const auto ec = Close();
        (void)ec;
    }
    bool IsOpen() const noexcept
    {
        return bool(socket_);
    }
    Executor GetExecutor() noexcept
    {
        return context_.GetExecutor();
    }

    [[nodiscard]]
    ErrorCode Open(const Endpoint& local, int backlog = 16) noexcept
    {
        if (!local.Valid() || backlog <= 0 || IsOpen())
            return ErrorCode::kInvalidArgument;
        if (context_.Status() != ErrorCode::kOk)
            return context_.Status();
        const auto cleanup = CleanupPath();
        if (cleanup != ErrorCode::kOk)
            return cleanup;
        UniqueFd fd;
        auto ec = ListenUnixSocket(local.Path(), &fd, backlog);
        if (ec != ErrorCode::kOk)
            return ec;
        local_ = local;
        struct stat st
        {};
        if (::lstat(local.Path(), &st) < 0)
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
            CleanupPath();
            return ec;
        }
        watch_.fd     = fd.Get();
        watch_.events = 0;
        watch_.object = this;
        watch_.ready  = [](void* p, short) noexcept { static_cast<Acceptor*>(p)->OnReady(); };
        ec            = context_.Watch(watch_);
        if (ec != ErrorCode::kOk)
        {
            fd.Reset();
            CleanupPath();
            return ec;
        }
        socket_ = std::move(fd);
        return ErrorCode::kOk;
    }
    void Cancel() noexcept
    {
        while (pending_)
            pending_->state->Close(ErrorCode::kCancelled);
    }
    [[nodiscard]]
    ErrorCode Close() noexcept
    {
        Cancel();
        context_.Unwatch(watch_);
        socket_.Reset();
        return CleanupPath();
    }

    template <class F>
    [[nodiscard]]
    ErrorCode AsyncAccept(Connection& peer, F&& handler, ConnectionOptions options = {}) noexcept
    {
        Connection::CheckHandler<F, ErrorCode>();
        if (!Connection::ValidHandler(handler))
            return ErrorCode::kInvalidArgument;
        if (!IsOpen())
            return ErrorCode::kNotInitialized;
        if (peer.context_ != &context_ || options.handshake_timeout.count() <= 0)
            return ErrorCode::kInvalidArgument;
        auto ec = peer.PrepareState();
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
        auto* op = context_.MakeOperation<Operation>(*peer.state_, std::forward<F>(handler));
        if (!op)
            return ErrorCode::kNoMemory;
        op->acceptor_owner  = this;
        op->detach_acceptor = [](detail::ConnectOperation* op) noexcept {
            auto* self = static_cast<Acceptor*>(op->acceptor_owner);
            for (auto** link = &self->pending_; *link; link = &(*link)->accept_next)
                if (*link == op)
                {
                    *link = op->accept_next;
                    break;
                }
            self->watch_.events = self->WaitingAccept() ? POLLIN : 0;
            op->acceptor_owner  = nullptr;
            op->detach_acceptor = nullptr;
        };
        op->accept_next         = pending_;
        pending_                = op;
        op->handshake_timeout   = options.handshake_timeout;
        peer.state_->connecting = op;
        watch_.events           = POLLIN;
        context_.BeginOperation();
        OnReady();
        return ErrorCode::kOk;
    }

 private:
    void OnReady() noexcept
    {
        while (auto* op = WaitingAccept())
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
                state->Close(ErrnoToErrorCode(errno));
                continue;
            }
            const auto ec = state->BeginHandshake(UniqueFd(fd), ChannelRole::kServer, op->handshake_timeout);
            if (ec != ErrorCode::kOk)
                state->Close(ec);
        }
        watch_.events = 0;
    }
    detail::ConnectOperation* WaitingAccept() noexcept
    {
        for (auto* op = pending_; op; op = op->accept_next)
            if (!op->state->socket)
                return op;
        return nullptr;
    }
    ErrorCode CleanupPath() noexcept
    {
        if (!owns_path_)
            return ErrorCode::kOk;
        struct stat st
        {};
        if (::lstat(local_.Path(), &st) < 0)
        {
            if (errno == ENOENT)
            {
                owns_path_ = false;
                return ErrorCode::kOk;
            }
            return ErrnoToErrorCode(errno);
        }
        if (st.st_dev == device_ && st.st_ino == inode_ && ::unlink(local_.Path()) < 0)
            return ErrnoToErrorCode(errno);
        owns_path_ = false;
        return ErrorCode::kOk;
    }
    IoContext& context_;
    UniqueFd socket_;
    Endpoint local_{""};
    dev_t device_   = 0;
    ino_t inode_    = 0;
    bool owns_path_ = false;
    detail::ReactorWatch watch_;
    detail::ConnectOperation* pending_ = nullptr;
};
}  // namespace shm
#endif
