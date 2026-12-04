/**
 * @file reactor.cc
 * @brief readiness 多路复用器的实现。
 *
 * Reactor 持有一张 Channel 指针表（非侵入式，Channel 自身不带链表指针）。
 * Wait 只做一次 poll 并把 revents 写回各 Channel，不调用任何用户代码，
 * 因此等待期间不会有 channel 被注销或销毁。
 */

#include "shm_ipc/reactor.h"

namespace shm {

Reactor::~Reactor()
{
    delete[] channels_;
    delete[] pollfds_;
}

ErrorCode Reactor::Reserve(std::size_t capacity) noexcept
{
    auto** channels = new (std::nothrow) Channel*[capacity];
    if (!channels)
        return ErrorCode::kNoMemory;
    auto* fds = new (std::nothrow) pollfd[capacity];
    if (!fds)
    {
        delete[] channels;
        return ErrorCode::kNoMemory;
    }
    for (std::size_t i = 0; i < size_; ++i)
        channels[i] = channels_[i];
    delete[] channels_;
    delete[] pollfds_;
    channels_ = channels;
    pollfds_  = fds;
    capacity_ = capacity;
    return ErrorCode::kOk;
}

ErrorCode Reactor::Attach(Channel& channel) noexcept
{
    if (channel.Attached() || channel.Fd() < 0)
        return ErrorCode::kInvalidArgument;
    if (size_ == capacity_)
    {
        const auto ec = Reserve(capacity_ ? capacity_ * 2 : 8);
        if (ec != ErrorCode::kOk)
            return ec;
    }
    channels_[size_++] = &channel;
    return ErrorCode::kOk;
}

void Reactor::Detach(Channel& channel) noexcept
{
    for (std::size_t i = 0; i < size_; ++i)
    {
        if (channels_[i] != &channel)
            continue;
        // 用最后一个补位，摘除是 O(1)；poll 不关心注册顺序。
        channels_[i] = channels_[--size_];
        // 注销后不再维护就绪状态，清掉避免调用方按陈旧事件行动。
        channel.ClearReady();
        return;
    }
}

ErrorCode Reactor::Wait(int timeout_ms, int* sys_errno) noexcept
{
    for (std::size_t i = 0; i < size_; ++i)
    {
        channels_[i]->SetReadyEvents(0);
        pollfds_[i] = {channels_[i]->Fd(), channels_[i]->Events(), 0};
    }
    const int rc = ::poll(pollfds_, static_cast<nfds_t>(size_), timeout_ms);
    if (rc < 0)
    {
        if (errno == EINTR)
            return ErrorCode::kOk;
        return ErrnoFailure(errno, sys_errno);
    }
    // Wait 期间不调用用户代码，channels_ 里的指针不会失效，可以直接回填。
    for (std::size_t i = 0; i < size_; ++i)
        if (pollfds_[i].revents)
            channels_[i]->SetReadyEvents(pollfds_[i].revents);
    return ErrorCode::kOk;
}

}  // namespace shm
