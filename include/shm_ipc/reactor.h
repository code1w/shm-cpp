/**
 * @file reactor.h
 * @brief readiness 多路复用器（C++17，纯头文件）
 *
 * Reactor 只回答"哪些 fd 就绪了"，不调用任何用户代码：Wait 返回后由调用方
 * 查询各 Channel 的 ReadReady() / WriteReady()，再决定做什么。没有回调、
 * 没有完成队列、没有操作对象。
 *
 * Channel 是侵入式注册对象，由 I/O 对象（Acceptor / Connection）持有；
 * 移动时会自动从 Reactor 注销，避免 Reactor 持有旧地址。
 */

#ifndef SHM_IPC_REACTOR_H_
#define SHM_IPC_REACTOR_H_

#include <poll.h>

#include <cerrno>
#include <cstdint>
#include <new>

#include "detail/non_copyable.h"
#include "error.h"

namespace shm {

class Reactor;

/// @brief 一个 fd 的就绪订阅：关注哪些事件、上一次 poll 的结果
///
/// 注册到 Reactor 后，Reactor::Wait 把 revents 写回本对象，调用方用
/// ReadReady() / WriteReady() 查询。Channel 不拥有 fd。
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
    /// @brief 消费掉当前的就绪状态
    ///
    /// 就绪状态只在 Reactor::Wait 时刷新。busy 轮询的调用方不会调用 Wait，
    /// 处理完一次就绪后应清掉，否则会反复按同一次事件做系统调用。
    void ClearReady() noexcept
    {
        revents_ = 0;
    }

 private:
    friend class Reactor;
    Reactor* reactor_ = nullptr;
    Channel* next_    = nullptr;
    uint64_t id_      = 0;
    int fd_           = -1;
    short events_     = 0;
    short revents_    = 0;
};

/// @brief readiness 多路复用器：一次 poll 等待所有已注册的 fd
///
/// 典型用法：
/// @code
/// reactor.Wait(-1);                       // 阻塞到任一 fd 就绪
/// if (acceptor.ReadReady()) { ... }
/// for (auto& peer : peers)
///     if (peer.ReadReady())
///         while (peer.TryReceive(&view) == ErrorCode::kOk) { ... }
/// @endcode
///
/// busy 轮询不需要特殊支持：调用方在自己的循环里反复调用 TryReceive，
/// 只在返回 kWouldBlock 时才调用 Wait。
class Reactor : public detail::NonCopyable
{
 public:
    Reactor() noexcept = default;
    ~Reactor();

    /// @brief 注册一个 channel；重复注册返回 kInvalidArgument
    [[nodiscard]]
    ErrorCode Attach(Channel& channel) noexcept;
    /// @brief 注销一个 channel；未注册时无效果
    void Detach(Channel& channel) noexcept;
    /// @brief poll 所有已注册的 fd，把结果写回各 channel
    ///
    /// 本函数不调用任何用户代码，因此 Wait 期间不会有 channel 被注销或销毁。
    /// @param timeout_ms 等待上限，< 0 表示一直等到有 fd 就绪，0 表示立即返回
    /// @param sys_errno  可选：poll 失败时的 errno
    [[nodiscard]]
    ErrorCode Wait(int timeout_ms, int* sys_errno = nullptr) noexcept;
    /// @brief 已注册的 channel 数量
    [[nodiscard]]
    std::size_t Size() const noexcept
    {
        return size_;
    }

 private:
    [[nodiscard]]
    ErrorCode Snapshot() noexcept;
    Channel* Find(uint64_t id) const noexcept;
    Channel* head_        = nullptr;
    uint64_t next_id_     = 1;
    std::size_t size_     = 0;
    std::size_t capacity_ = 0;
    std::size_t count_    = 0;
    pollfd* pollfds_      = nullptr;
    uint64_t* identities_ = nullptr;
};
}  // namespace shm
#endif  // SHM_IPC_REACTOR_H_
