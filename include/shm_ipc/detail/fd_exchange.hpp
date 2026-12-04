#ifndef SHM_IPC_DETAIL_FD_EXCHANGE_HPP_
#define SHM_IPC_DETAIL_FD_EXCHANGE_HPP_
#include "../common.hpp"

namespace shm::detail {
// The single implementation of the 256-byte tagged SCM_RIGHTS record used by the
// handshake: [tag u32][252 zero bytes], the fd rides on the first byte. Every
// syscall is nonblocking and partial progress survives a readiness suspension.
// With a deadline, kWouldBlock turns into a poll wait, so the synchronous
// RingChannel handshake and the readiness-driven Connection handshake share one
// wire protocol and one parser.
class FdExchange
{
 public:
    void Reset() noexcept
    {
        offset_ = 0;
        received_.Reset();
        data_.fill(0);
    }
    [[nodiscard]]
    ErrorCode Send(int socket, int fd, FdTag tag, int* sys_errno = nullptr,
                   const IoDeadline* deadline = nullptr) noexcept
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
    [[nodiscard]]
    ErrorCode Receive(int socket, FdTag expected, UniqueFd* out, int* sys_errno = nullptr,
                      const IoDeadline* deadline = nullptr) noexcept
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

 private:
    // SCM_RIGHTS rides on the first byte; the remaining bytes are plain sends.
    ErrorCode SendOnce(int socket, int fd, int* sys_errno) noexcept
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
    // Ancillary data is accepted on every fragment, so a malicious second
    // SCM_RIGHTS is closed by TakeRightsFd instead of leaking.
    ErrorCode ReceiveOnce(int socket, int* sys_errno) noexcept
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
    std::array<char, 256> data_{};
    std::size_t offset_ = 0;
    UniqueFd received_;
};
}  // namespace shm::detail
#endif
