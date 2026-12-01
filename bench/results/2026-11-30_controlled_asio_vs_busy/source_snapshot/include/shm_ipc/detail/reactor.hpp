#ifndef SHM_IPC_DETAIL_REACTOR_HPP_
#define SHM_IPC_DETAIL_REACTOR_HPP_

#include <poll.h>
#include <cerrno>
#include <cstdint>
#include <new>
#include <utility>
#include "../error.hpp"

namespace shm::detail {
enum class probe_status
{
    idle,
    retry_later,
    ready
};

// Intrusive subscriptions: the I/O object owns the slot, the reactor owns only
// its identity. Dispatch snapshots identities rather than object addresses.
struct reactor_watch
{
    reactor_watch* next                   = nullptr;
    uint64_t id                           = 0;
    int fd                                = -1;
    short events                          = 0;
    void* object                          = nullptr;
    void (*ready)(void*, short) noexcept  = nullptr;
    probe_status (*probe)(void*) noexcept = nullptr;
};

class reactor
{
 public:
    reactor() noexcept                 = default;
    reactor(const reactor&)            = delete;
    reactor& operator=(const reactor&) = delete;
    ~reactor()
    {
        delete[] pollfds_;
        delete[] identities_;
    }

    [[nodiscard]]
    ErrorCode attach(reactor_watch& watch) noexcept
    {
        if (watch.id || watch.fd < 0 || !watch.ready || !next_id_)
            return ErrorCode::kInvalidArgument;
        watch.id   = next_id_++;
        watch.next = head_;
        head_      = &watch;
        ++size_;
        return ErrorCode::kOk;
    }

    void detach(reactor_watch& watch) noexcept
    {
        for (auto** link = &head_; *link; link = &(*link)->next)
        {
            if (*link != &watch)
                continue;
            *link      = watch.next;
            watch.id   = 0;
            watch.next = nullptr;
            --size_;
            return;
        }
    }

    [[nodiscard]]
    ErrorCode snapshot(int wake_fd) noexcept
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
        for (auto* w = head_; w; w = w->next)
        {
            pollfds_[count_]      = {w->fd, w->events, 0};
            identities_[count_++] = w->id;
        }
        pollfds_[count_]      = {wake_fd, POLLIN, 0};
        identities_[count_++] = 0;
        return ErrorCode::kOk;
    }

    // A probe may unregister or destroy any slot. Never dereference it again.
    probe_status probe() noexcept
    {
        auto retry = probe_status::idle;
        for (std::size_t i = 0; i + 1 < count_; ++i)
        {
            auto* w = find(identities_[i]);
            if (w && w->probe)
            {
                const auto result = w->probe(w->object);
                if (result > retry)
                    retry = result;
            }
        }
        return retry;
    }

    [[nodiscard]]
    ErrorCode wait(int timeout_ms, int* sys_errno) noexcept
    {
        const auto rc = ::poll(pollfds_, static_cast<nfds_t>(count_), timeout_ms);
        if (rc >= 0 || errno == EINTR)
            return ErrorCode::kOk;
        if (sys_errno)
            *sys_errno = errno;
        return ErrnoToErrorCode(errno);
    }

    bool wake_ready() const noexcept { return pollfds_[count_ - 1].revents != 0; }

    void dispatch(const bool* stop = nullptr) noexcept
    {
        for (std::size_t i = 0; i + 1 < count_; ++i)
        {
            if (stop && *stop)
                break;
            if (!pollfds_[i].revents)
                continue;
            auto* w = find(identities_[i]);
            if (w)
                w->ready(w->object, pollfds_[i].revents);
        }
    }

 private:
    reactor_watch* find(uint64_t id) noexcept
    {
        for (auto* w = head_; w; w = w->next)
            if (w->id == id)
                return w;
        return nullptr;
    }
    reactor_watch* head_ = nullptr;
    uint64_t next_id_    = 1;
    std::size_t size_ = 0, capacity_ = 0, count_ = 0;
    pollfd* pollfds_      = nullptr;
    uint64_t* identities_ = nullptr;
};

}  // namespace shm::detail
#endif
