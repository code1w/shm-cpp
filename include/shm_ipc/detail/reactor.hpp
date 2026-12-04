#ifndef SHM_IPC_DETAIL_REACTOR_HPP_
#define SHM_IPC_DETAIL_REACTOR_HPP_

#include <poll.h>
#include <cerrno>
#include <cstdint>
#include <new>
#include <utility>
#include "../error.hpp"
#include "channel.hpp"

namespace shm::detail {
// Intrusive subscriptions: the I/O object owns the Channel, the reactor owns
// only its identity. Dispatch snapshots identities rather than object addresses.
class Reactor
{
 public:
    Reactor() noexcept                 = default;
    Reactor(const Reactor&)            = delete;
    Reactor& operator=(const Reactor&) = delete;
    ~Reactor()
    {
        delete[] pollfds_;
        delete[] identities_;
    }

    [[nodiscard]]
    ErrorCode Attach(Channel& channel) noexcept
    {
        if (channel.id_ || channel.fd_ < 0 || !channel.ready_ || !next_id_)
            return ErrorCode::kInvalidArgument;
        channel.id_   = next_id_++;
        channel.next_ = head_;
        head_         = &channel;
        ++size_;
        return ErrorCode::kOk;
    }

    void Detach(Channel& channel) noexcept
    {
        for (auto** link = &head_; *link; link = &(*link)->next_)
        {
            if (*link != &channel)
                continue;
            *link          = channel.next_;
            channel.id_    = 0;
            channel.next_  = nullptr;
            --size_;
            return;
        }
    }

    [[nodiscard]]
    ErrorCode Snapshot(int wake_fd) noexcept
    {
        if (capacity_ < size_ + 1)
        {
            const auto capacity = (size_ + 1) * 2;
            auto* fds           = new (std::nothrow) pollfd[capacity];
            if (!fds)
                return ErrorCode::kNoMemory;
            auto* ids = new (std::nothrow) uint64_t[capacity];
            if (!ids)
            {
                delete[] fds;
                return ErrorCode::kNoMemory;
            }
            delete[] pollfds_;
            delete[] identities_;
            pollfds_    = fds;
            identities_ = ids;
            capacity_   = capacity;
        }
        count_ = 0;
        for (auto* w = head_; w; w = w->next_)
        {
            pollfds_[count_]      = {w->fd_, w->events_, 0};
            identities_[count_++] = w->id_;
        }
        pollfds_[count_]      = {wake_fd, POLLIN, 0};
        identities_[count_++] = 0;
        return ErrorCode::kOk;
    }

    // A probe may unregister or destroy any slot. Never dereference it again.
    probe_status Probe() noexcept
    {
        auto retry = probe_status::idle;
        for (std::size_t i = 0; i + 1 < count_; ++i)
        {
            auto* w = Find(identities_[i]);
            if (w && w->probe_)
            {
                const auto result = w->probe_(w->object_);
                if (result > retry)
                    retry = result;
            }
        }
        return retry;
    }

    [[nodiscard]]
    ErrorCode Wait(int timeout_ms, int* sys_errno) noexcept
    {
        const auto rc = ::poll(pollfds_, static_cast<nfds_t>(count_), timeout_ms);
        if (rc >= 0 || errno == EINTR)
            return ErrorCode::kOk;
        if (sys_errno)
            *sys_errno = errno;
        return ErrnoToErrorCode(errno);
    }

    bool WakeReady() const noexcept
    {
        return pollfds_[count_ - 1].revents != 0;
    }

    void Dispatch() noexcept
    {
        for (std::size_t i = 0; i + 1 < count_; ++i)
        {
            if (!pollfds_[i].revents)
                continue;
            auto* w = Find(identities_[i]);
            if (w)
                w->ready_(w->object_, pollfds_[i].revents);
        }
    }

 private:
    Channel* Find(uint64_t id) noexcept
    {
        for (auto* w = head_; w; w = w->next_)
            if (w->id_ == id)
                return w;
        return nullptr;
    }
    Channel* head_ = nullptr;
    uint64_t next_id_   = 1;
    std::size_t size_ = 0, capacity_ = 0, count_ = 0;
    pollfd* pollfds_      = nullptr;
    uint64_t* identities_ = nullptr;
};

}  // namespace shm::detail
#endif
