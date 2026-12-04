/**
 * @file reactor.cc
 * @brief readiness 多路复用器的实现。
 *
 * Wait 只做一次 poll 并把 revents 写回各 Channel，不调用任何用户代码，
 * 因此等待期间不会有 channel 被注销或销毁。
 */

#include "shm_ipc/reactor.h"

namespace shm {

Reactor::~Reactor()
{
    delete[] pollfds_;
    delete[] identities_;
}

ErrorCode Reactor::Attach(Channel& channel) noexcept
{
    if (channel.reactor_ || channel.fd_ < 0 || !next_id_)
        return ErrorCode::kInvalidArgument;
    channel.reactor_ = this;
    channel.id_      = next_id_++;
    channel.next_    = head_;
    head_            = &channel;
    ++size_;
    return ErrorCode::kOk;
}

void Reactor::Detach(Channel& channel) noexcept
{
    if (channel.reactor_ != this)
        return;
    for (auto** link = &head_; *link; link = &(*link)->next_)
    {
        if (*link != &channel)
            continue;
        *link            = channel.next_;
        channel.next_    = nullptr;
        channel.id_      = 0;
        channel.revents_ = 0;
        channel.reactor_ = nullptr;
        --size_;
        return;
    }
}

ErrorCode Reactor::Wait(int timeout_ms, int* sys_errno) noexcept
{
    const auto ec = Snapshot();
    if (ec != ErrorCode::kOk)
        return ec;
    for (auto* c = head_; c; c = c->next_)
        c->revents_ = 0;
    const int rc = ::poll(pollfds_, static_cast<nfds_t>(count_), timeout_ms);
    if (rc < 0)
    {
        if (errno == EINTR)
            return ErrorCode::kOk;
        return ErrnoFailure(errno, sys_errno);
    }
    // 按注册身份回填，Channel 地址在 Wait 期间不会失效。
    for (std::size_t i = 0; i < count_; ++i)
    {
        if (!pollfds_[i].revents)
            continue;
        if (auto* c = Find(identities_[i]))
            c->revents_ = pollfds_[i].revents;
    }
    return ErrorCode::kOk;
}

ErrorCode Reactor::Snapshot() noexcept
{
    if (capacity_ < size_)
    {
        const auto capacity = size_ + size_ / 2 + 4;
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
    for (auto* c = head_; c; c = c->next_)
    {
        pollfds_[count_]      = {c->fd_, c->events_, 0};
        identities_[count_++] = c->id_;
    }
    return ErrorCode::kOk;
}

Channel* Reactor::Find(uint64_t id) const noexcept
{
    for (auto* c = head_; c; c = c->next_)
        if (c->id_ == id)
            return c;
    return nullptr;
}

Channel::Channel(Channel&& other) noexcept
    : reactor_(other.reactor_),
      next_(other.next_),
      id_(other.id_),
      fd_(other.fd_),
      events_(other.events_),
      revents_(other.revents_)
{
    // 已注册的 channel 不能原样搬走：先注销，由调用方决定是否重新注册。
    if (reactor_)
    {
        reactor_->Detach(*this);
        other.reactor_->Detach(other);
        reactor_ = nullptr;
    }
    other.next_ = nullptr;
    other.id_   = 0;
}

Channel& Channel::operator=(Channel&& other) noexcept
{
    if (this == &other)
        return *this;
    Detach();
    fd_      = other.fd_;
    events_  = other.events_;
    revents_ = other.revents_;
    other.Detach();
    return *this;
}

Channel::~Channel()
{
    Detach();
}

void Channel::Attach(Reactor& reactor) noexcept
{
    Detach();
    // fd 尚未设置时注册会失败，调用方稍后重新 Attach 即可。
    (void)reactor.Attach(*this);
}

void Channel::Detach() noexcept
{
    if (reactor_)
        reactor_->Detach(*this);
}

}  // namespace shm
