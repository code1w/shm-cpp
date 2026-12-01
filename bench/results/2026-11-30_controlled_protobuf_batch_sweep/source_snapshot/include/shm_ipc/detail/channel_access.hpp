#ifndef SHM_IPC_DETAIL_CHANNEL_ACCESS_HPP_
#define SHM_IPC_DETAIL_CHANNEL_ACCESS_HPP_
#include "../ring_channel.hpp"

namespace shm::detail {
template <std::size_t Capacity>
struct channel_access
{
    using channel = RingChannel<Capacity>;
    using ring    = RingBuf<Capacity>;
    using writer  = typename ring::BatchWriter;
    static ErrorCode prepare(channel& ch, ChannelRole role) noexcept
    {
        auto ec = ch.CreateWriteRing(role == ChannelRole::kClient ? "client_to_server" : "server_to_client");
        if (ec != ErrorCode::kOk)
            return ec;
        return ch.CreateNotifyEventfd(nullptr);
    }
    static int local_fd(channel& ch, unsigned index) noexcept
    {
        return index ? ch.notify_read_fd_.Get() : ch.write_memfd_.Get();
    }
    static ErrorCode adopt(channel& ch, unsigned index, UniqueFd fd) noexcept
    {
        if (index == 0)
        {
            ch.read_memfd_ = std::move(fd);
            return ch.MapPeerRing(nullptr);
        }
        const auto ec = ValidateNotifyEventfd(fd.Get(), nullptr);
        if (ec == ErrorCode::kOk)
            ch.notify_write_fd_ = std::move(fd);
        return ec;
    }
    static writer start_write(channel& ch) noexcept
    {
        return writer(ch.write_region_.Get(), ch.write_region_.Mirrored());
    }
    static ErrorCode notify(channel& ch) noexcept
    {
        if (!ch.notify_write_fd_)
            return ErrorCode::kNotInitialized;
        if (!ring::ShouldNotify(ch.write_region_.Get()))
            return ErrorCode::kOk;
        uint64_t one = 1;
        ssize_t n;
        do
        {
            n = ::write(ch.notify_write_fd_.Get(), &one, sizeof(one));
        } while (n < 0 && errno == EINTR);
        if (n == sizeof(one) || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)))
            return ErrorCode::kOk;
        return n < 0 ? ErrnoToErrorCode(errno) : ErrorCode::kSystem;
    }
};
}  // namespace shm::detail
#endif
