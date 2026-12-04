/**
 * @file channel.cc
 * @brief Channel 的注册与移动实现。
 *
 * Channel 只在已注册时才与 Reactor 交互，因此这里需要 Reactor 的完整定义。
 */

#include "shm_ipc/channel.h"

#include "shm_ipc/reactor.h"

namespace shm {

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
