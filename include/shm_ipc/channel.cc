/**
 * @file channel.cc
 * @brief Channel 的注册与移动实现。
 *
 * Channel 只在已注册时才与 Reactor 交互，因此这里需要 Reactor 的完整定义。
 */

#include "shm_ipc/channel.h"

#include "shm_ipc/error.h"
#include "shm_ipc/reactor.h"

namespace shm {

Channel::Channel(Channel&& other) noexcept : fd_(other.fd_), events_(other.events_), revents_(other.revents_)
{
    // 已注册的 channel 不能原样搬走：源对象先注销，由调用方决定是否重新注册。
    other.Detach();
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
    if (reactor.Attach(*this) == ErrorCode::kOk)
        reactor_ = &reactor;
}

void Channel::Detach() noexcept
{
    if (!reactor_)
        return;
    reactor_->Detach(*this);
    reactor_ = nullptr;
}

}  // namespace shm
