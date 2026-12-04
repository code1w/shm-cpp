/**
 * @file channel.h
 * @brief 一个 fd 的就绪订阅
 *
 * Channel 只保存"关注哪些事件、上一次 poll 的结果"，不拥有 fd。注册到
 * Reactor 后，Reactor::Wait 把 revents 写回本对象，调用方用 ReadReady() /
 * WriteReady() 查询，再决定做什么。
 *
 * 取值函数保持 inline：busy 轮询的调用方每次自旋都要读它们。
 */

#ifndef SHM_IPC_CHANNEL_H_
#define SHM_IPC_CHANNEL_H_

#include <poll.h>

#include <cstdint>

#include "detail/non_copyable.h"

namespace shm {

class Reactor;

/// @brief 一个 fd 的就绪订阅：关注哪些事件、上一次 poll 的结果
///
/// Channel 由 I/O 对象（Acceptor / Connection）持有，注册关系则由 Reactor
/// 维护——Channel 自身不携带链表指针。移动或析构时会自动从 Reactor 注销，
/// 避免 Reactor 持有旧地址。
class Channel : public detail::NonCopyable
{
 public:
    Channel() noexcept = default;
    Channel(Channel&& other) noexcept;
    Channel& operator=(Channel&& other) noexcept;
    ~Channel();

    /// @brief 设置要监听的 fd；已注册时立即生效
    void SetFd(int fd) noexcept
    {
        fd_ = fd;
    }
    int Fd() const noexcept
    {
        return fd_;
    }
    /// @brief 只关注可读事件
    void EnableReading() noexcept
    {
        events_ = POLLIN;
    }
    /// @brief 只关注可写事件
    void EnableWriting() noexcept
    {
        events_ = POLLOUT;
    }
    /// @brief 直接指定关注的事件集，握手期间按阶段在读写之间切换
    void SetEvents(short events) noexcept
    {
        events_ = events;
    }
    /// @brief 当前关注的事件集
    short Events() const noexcept
    {
        return events_;
    }
    /// @brief 取消全部关注，poll 不再因该 fd 唤醒
    void DisableAll() noexcept
    {
        events_ = 0;
    }
    /// @brief 注册到 Reactor，之后由 Reactor::Wait 维护就绪状态
    void Attach(Reactor& reactor) noexcept;
    /// @brief 从 Reactor 注销；未注册时无效果
    void Detach() noexcept;
    bool Attached() const noexcept
    {
        return reactor_ != nullptr;
    }
    /// @brief 上一次 Wait 之后是否可读（含 POLLHUP / POLLERR）
    bool ReadReady() const noexcept
    {
        return (revents_ & (POLLIN | POLLHUP | POLLERR)) != 0;
    }
    /// @brief 上一次 Wait 之后是否可写
    bool WriteReady() const noexcept
    {
        return (revents_ & POLLOUT) != 0;
    }
    /// @brief 上一次 Wait 的原始 revents，需要区分 POLLHUP 等细节时使用
    short ReadyEvents() const noexcept
    {
        return revents_;
    }
    /// @brief 写入本次 poll 的结果；由 Reactor::Wait 调用
    void SetReadyEvents(short revents) noexcept
    {
        revents_ = revents;
    }
    /// @brief 消费掉当前的就绪状态
    ///
    /// 就绪状态只在 Reactor::Wait 时刷新。busy 轮询的调用方不会调用 Wait，
    /// 处理完一次就绪后应清掉，否则会反复按同一次事件做系统调用。
    void ClearReady() noexcept
    {
        revents_ = 0;
    }

 private:
    Reactor* reactor_ = nullptr;
    int fd_           = -1;
    short events_     = 0;
    short revents_    = 0;
};
}  // namespace shm
#endif  // SHM_IPC_CHANNEL_H_
