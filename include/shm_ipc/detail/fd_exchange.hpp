#ifndef SHM_IPC_DETAIL_FD_EXCHANGE_HPP_
#define SHM_IPC_DETAIL_FD_EXCHANGE_HPP_
#include "../common.hpp"

namespace shm::detail {
// Same 256-byte tagged SCM_RIGHTS records as the RingChannel handshake, but every
// syscall is nonblocking and partial progress survives a readiness suspension.
class fd_exchange
{
 public:
    void reset() noexcept
    {
        offset_ = 0;
        received_.Reset();
        data_.fill(0);
    }
    ErrorCode send(int socket, int fd, FdTag tag) noexcept
    {
        const auto value = static_cast<uint32_t>(tag);
        std::memcpy(data_.data(), &value, sizeof(value));
        while (offset_ < data_.size())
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
            const auto n = ::sendmsg(socket, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                return ErrorCode::kWouldBlock;
            if (n <= 0)
                return n ? ErrnoToErrorCode(errno) : ErrorCode::kPeerClosed;
            offset_ += static_cast<std::size_t>(n);
        }
        return ErrorCode::kOk;
    }
    ErrorCode receive(int socket, FdTag expected, UniqueFd* out) noexcept
    {
        while (offset_ < data_.size())
        {
            iovec io{data_.data() + offset_, data_.size() - offset_};
            // Always receive ancillary data, including later fragments, so a
            // malicious second SCM_RIGHTS cannot be discarded and leak an fd.
            alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
            msghdr msg{};
            msg.msg_iov        = &io;
            msg.msg_iovlen     = 1;
            msg.msg_control    = control.data();
            msg.msg_controllen = control.size();
            const auto n       = ::recvmsg(socket, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                return ErrorCode::kWouldBlock;
            if (n <= 0)
                return n ? ErrnoToErrorCode(errno) : ErrorCode::kPeerClosed;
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
        }
        uint32_t tag;
        std::memcpy(&tag, data_.data(), sizeof(tag));
        if (tag != static_cast<uint32_t>(expected))
            return ErrorCode::kProtocol;
        *out = std::move(received_);
        return ErrorCode::kOk;
    }

 private:
    std::array<char, 256> data_{};
    std::size_t offset_ = 0;
    UniqueFd received_;
};
}  // namespace shm::detail
#endif
