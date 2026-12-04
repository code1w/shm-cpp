#ifndef SHM_IPC_ACCEPTOR_HPP_
#define SHM_IPC_ACCEPTOR_HPP_
#include "connection.hpp"

namespace shm {
/// @brief 监听 Unix socket 并异步接受连接（对标 muduo::net::Acceptor）。
///
/// 多个 AsyncAccept 可以同时等待，每个被接受的连接独立握手并受
/// ConnectionOptions::handshake_timeout 约束；慢客户端不阻塞其他 accept。
/// 关闭或析构会取消仍在等待的 accept，且不调用应用回调。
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

    /// @brief 创建监听入口；已有同名路径不被替换。
    /// @param local 本地 endpoint，路径必须合法。
    /// @param backlog 内核监听队列长度。
    /// @return 成功返回 kOk；路径被占用或系统调用失败返回对应错误码。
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
        // 记录本次创建的路径归属，关闭时只删除自己那一份。
        local_ = local;
        struct stat st
        {};
        if (::lstat(local.Path(), &st) < 0)
        {
            ec = ErrnoToErrorCode(errno);
            fd.Reset();
            return ec;
        }
        device_    = st.st_dev;
        inode_     = st.st_ino;
        owns_path_ = true;
        const auto flags = ::fcntl(fd.Get(), F_GETFL);
        if (flags < 0 || ::fcntl(fd.Get(), F_SETFL, flags | O_NONBLOCK) < 0)
        {
            ec = ErrnoToErrorCode(errno);
            return AbortOpen(fd, ec);
        }
        channel_.SetFd(fd.Get());
        channel_.DisableAll();
        channel_.Bind<Acceptor, &Acceptor::HandleRead>(this);
        ec = context_.Watch(channel_);
        if (ec != ErrorCode::kOk)
            return AbortOpen(fd, ec);
        socket_ = std::move(fd);
        return ErrorCode::kOk;
    }

    /// @brief 取消全部等待中的 accept，完成回调收到 kCancelled。
    void Cancel() noexcept
    {
        accepts_.CloseAll(ErrorCode::kCancelled);
    }
    /// @brief 关闭监听并删除自己创建的路径。
    [[nodiscard]]
    ErrorCode Close() noexcept
    {
        Cancel();
        context_.Unwatch(channel_);
        socket_.Reset();
        return CleanupPath();
    }

    /// @brief 异步接受一个连接并完成握手，回调恰好被调用一次。
    /// @param peer 接受后使用的连接，必须属于同一个 IoContext。
    /// @param handler 完成回调，签名为 void(ErrorCode) 且 noexcept。
    /// @param options 握手期限等选项。
    /// @return 非 kOk 表示操作未被接受，不会产生完成回调。
    template <class F>
    [[nodiscard]]
    ErrorCode AsyncAccept(Connection& peer, F&& handler, ConnectionOptions options = {}) noexcept
    {
        Connection::CheckHandler<F, ErrorCode>();
        if (!Connection::ValidHandler(handler) || !IsOpen())
            return ErrorCode::kInvalidArgument;
        if (peer.context_ != &context_ || options.handshake_timeout.count() <= 0)
            return ErrorCode::kInvalidArgument;
        auto ec = peer.PrepareState();
        if (ec != ErrorCode::kOk)
            return ec;
        using Stored = std::decay_t<F>;
        auto* op = context_.MakeOperation<detail::ConnectHandler<Stored>>(*peer.state_, std::forward<F>(handler));
        if (!op)
            return ErrorCode::kNoMemory;
        op->handshake_timeout   = options.handshake_timeout;
        peer.state_->connecting = op;
        accepts_.Push(op);
        channel_.EnableReading();
        context_.BeginOperation();
        HandleRead(0);  // 连接可能已在 backlog 中，立即尝试一次。
        return ErrorCode::kOk;
    }

 private:
    // 监听 socket 可读：为每个尚未取得 fd 的 accept 取一个连接并开始握手。
    // 取到 EAGAIN 说明暂时没有新连接，保持关注；没有等待中的 accept 则取消关注。
    void HandleRead(short) noexcept
    {
        while (auto* op = accepts_.Waiting())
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
        channel_.DisableAll();
    }
    // Open 中途失败：释放已创建的 socket 与路径，再返回原始错误。
    ErrorCode AbortOpen(UniqueFd& fd, ErrorCode ec) noexcept
    {
        fd.Reset();
        CleanupPath();
        return ec;
    }
    // 只删除自己创建且未被替换的路径；路径已被别的对象接手时保留。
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
    detail::Channel channel_;
    detail::AcceptQueue accepts_;
    Endpoint local_{""};
    dev_t device_   = 0;
    ino_t inode_    = 0;
    bool owns_path_ = false;
};
}  // namespace shm
#endif
