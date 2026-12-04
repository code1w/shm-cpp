/**
 * @file acceptor.cc
 * @brief 监听 Unix socket 并以非阻塞方式接受连接。
 */

#include "shm_ipc/acceptor.h"

namespace shm {

Acceptor::~Acceptor()
{
    Close();
}

ErrorCode Acceptor::Open(const Endpoint& local, int backlog) noexcept
{
    if (!local.Valid() || backlog <= 0 || IsListening())
        return ErrorCode::kInvalidArgument;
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
    device_          = st.st_dev;
    inode_           = st.st_ino;
    owns_path_       = true;
    const auto flags = ::fcntl(fd.Get(), F_GETFL);
    if (flags < 0 || ::fcntl(fd.Get(), F_SETFL, flags | O_NONBLOCK) < 0)
    {
        ec = ErrnoToErrorCode(errno);
        return AbortOpen(fd, ec);
    }
    socket_ = std::move(fd);
    channel_.SetFd(socket_.Get());
    channel_.EnableReading();
    if (reactor_)
        (void)reactor_->Attach(channel_);
    return ErrorCode::kOk;
}

void Acceptor::Attach(Reactor& reactor) noexcept
{
    Detach();
    reactor_ = &reactor;
    if (socket_)
        (void)reactor_->Attach(channel_);
}

void Acceptor::Detach() noexcept
{
    if (reactor_)
        reactor_->Detach(channel_);
    reactor_ = nullptr;
}

ErrorCode Acceptor::TryAccept(Connection* peer, ConnectionOptions options) noexcept
{
    if (!peer || !IsListening())
        return ErrorCode::kInvalidArgument;
    const int fd = ::accept4(socket_.Get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
    {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return ErrorCode::kWouldBlock;
        return ErrnoToErrorCode(errno);
    }
    UniqueFd accepted(fd);
    peer->Close();
    const auto ec =
        peer->BeginHandshake(std::move(accepted), ChannelRole::kServer, options.handshake_timeout, false);
    if (ec != ErrorCode::kOk)
        peer->Close(ec);
    else if (reactor_)
        peer->Attach(*reactor_);
    return ec;
}

void Acceptor::Close() noexcept
{
    Detach();
    channel_.DisableAll();
    socket_.Reset();
    CleanupPath();
}

ErrorCode Acceptor::CleanupPath() noexcept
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

ErrorCode Acceptor::AbortOpen(UniqueFd& fd, ErrorCode ec) noexcept
{
    fd.Reset();
    CleanupPath();
    return ec;
}

}  // namespace shm
