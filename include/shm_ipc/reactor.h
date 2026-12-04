/**
 * @file reactor.h
 * @brief readiness 多路复用器
 *
 * Reactor 只回答"哪些 fd 就绪了"，不调用任何用户代码：Wait 返回后由调用方
 * 查询各 Channel 的 ReadReady() / WriteReady()，再决定做什么。没有回调、
 * 没有完成队列、没有操作对象。
 */

#ifndef SHM_IPC_REACTOR_H_
#define SHM_IPC_REACTOR_H_

#include <poll.h>

#include <cerrno>
#include <cstdint>
#include <new>

#include "channel.h"
#include "detail/non_copyable.h"
#include "error.h"

namespace shm {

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
