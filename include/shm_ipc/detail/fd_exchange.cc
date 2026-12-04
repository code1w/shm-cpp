/**
 * @file fd_exchange.cc
 * @brief 握手 SCM_RIGHTS 记录收发的实现。
 *
 * 每个 syscall 都是非阻塞的，短读短写的进度保留在 offset_ 里，
 * 由调用方在就绪后继续。
 */

#include "shm_ipc/detail/fd_exchange.h"

namespace shm::detail {

ErrorCode FdExchange::Send(int socket, int fd, FdTag tag, int* sys_errno, const IoDeadline* deadline) noexcept
{
    const auto value = static_cast<uint32_t>(tag);
    std::memcpy(data_.data(), &value, sizeof(value));
    while (offset_ < data_.size())
    {
        const auto ec = SendOnce(socket, fd, sys_errno);
        if (ec == ErrorCode::kOk)
            continue;
        if (ec != ErrorCode::kWouldBlock)
            return ec;
        const auto waited = deadline ? deadline->Wait(socket, POLLOUT, sys_errno) : ErrorCode::kWouldBlock;
        if (waited != ErrorCode::kOk)
            return waited;
    }
    return ErrorCode::kOk;
}

ErrorCode FdExchange::Receive(int socket, FdTag expected, UniqueFd* out, int* sys_errno,
                              const IoDeadline* deadline) noexcept
{
    while (offset_ < data_.size())
    {
        const auto ec = ReceiveOnce(socket, sys_errno);
        if (ec == ErrorCode::kOk)
            continue;
        if (ec != ErrorCode::kWouldBlock)
            return ec;
        const auto waited = deadline ? deadline->Wait(socket, POLLIN, sys_errno) : ErrorCode::kWouldBlock;
        if (waited != ErrorCode::kOk)
            return waited;
    }
    uint32_t tag;
    std::memcpy(&tag, data_.data(), sizeof(tag));
    if (tag != static_cast<uint32_t>(expected))
        return ErrorCode::kProtocol;
    *out = std::move(received_);
    return ErrorCode::kOk;
}

ErrorCode FdExchange::SendOnce(int socket, int fd, int* sys_errno) noexcept
{
    iovec io{data_.data() + offset_, data_.size() - offset_};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
    msghdr msg{};
    msg.msg_iov    = &io;
    msg.msg_iovlen = 1;
    if (!offset_)
    {
        msg.msg_control    = control.data();
        msg.msg_controllen = control.size();
        auto* c            = CMSG_FIRSTHDR(&msg);
        c->cmsg_level      = SOL_SOCKET;
        c->cmsg_type       = SCM_RIGHTS;
        c->cmsg_len        = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(c), &fd, sizeof(fd));
    }
    ssize_t n;
    do
    {
        n = ::sendmsg(socket, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return ErrorCode::kWouldBlock;
    if (n <= 0)
        return n ? ErrnoFailure(errno, sys_errno) : ErrorCode::kPeerClosed;
    offset_ += static_cast<std::size_t>(n);
    return ErrorCode::kOk;
}

ErrorCode FdExchange::ReceiveOnce(int socket, int* sys_errno) noexcept
{
    iovec io{data_.data() + offset_, data_.size() - offset_};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
    msghdr msg{};
    msg.msg_iov        = &io;
    msg.msg_iovlen     = 1;
    msg.msg_control    = control.data();
    msg.msg_controllen = control.size();
    ssize_t n;
    do
    {
        n = ::recvmsg(socket, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return ErrorCode::kWouldBlock;
    if (n <= 0)
        return n ? ErrnoFailure(errno, sys_errno) : ErrorCode::kPeerClosed;
    if (!offset_ || CMSG_FIRSTHDR(&msg) || (msg.msg_flags & MSG_CTRUNC))
    {
        UniqueFd next;
        const auto ec = TakeRightsFd(msg, &next);
        if (ec != ErrorCode::kOk)
            return ec;
        if (offset_)
            return ErrorCode::kProtocol;
        received_ = std::move(next);
    }
    offset_ += static_cast<std::size_t>(n);
    return ErrorCode::kOk;
}

}  // namespace shm::detail
