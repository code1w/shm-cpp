#ifndef SHM_IPC_DETAIL_CHANNEL_ACCESS_HPP_
#define SHM_IPC_DETAIL_CHANNEL_ACCESS_HPP_
#include "../ring_channel.hpp"

namespace shm::detail {
template <std::size_t Capacity>
struct ChannelAccess
{
    using Channel = RingChannel<Capacity>;
    using Ring    = RingBuf<Capacity>;
    using Writer  = typename Ring::BatchWriter;
    static ErrorCode Prepare(Channel& ch, ChannelRole role) noexcept
    {
        auto ec = ch.CreateWriteRing(role == ChannelRole::kClient ? "cpeer" : "speer");
        if (ec != ErrorCode::kOk)
            return ec;
        return ch.CreateNotifyEventfd(nullptr);
    }
    static int LocalFd(Channel& ch, unsigned index) noexcept
    {
        return index ? ch.notify_read_fd_.Get() : ch.write_memfd_.Get();
    }
    static ErrorCode Adopt(Channel& ch, unsigned index, UniqueFd fd) noexcept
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
    static Writer StartWrite(Channel& ch) noexcept
    {
        return Writer(ch.write_region_.Get(), ch.write_region_.Mirrored());
    }
    static ErrorCode Notify(Channel& ch) noexcept
    {
        if (!ch.notify_write_fd_)
            return ErrorCode::kNotInitialized;
        if (!Ring::ShouldNotify(ch.write_region_.Get()))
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
