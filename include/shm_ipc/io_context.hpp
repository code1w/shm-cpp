#ifndef SHM_IPC_IO_CONTEXT_HPP_
#define SHM_IPC_IO_CONTEXT_HPP_

#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>
#include "common.hpp"
#include "detail/reactor.hpp"

namespace shm {
class IoContext;
class Executor;
class ExecutorWorkGuard;
class Connection;
class Acceptor;
class SteadyTimer;
namespace detail {
struct ConnectionState;
struct AsyncOperation
{
    bool external                                         = false;
    AsyncOperation* next                                  = nullptr;
    ErrorCode result                                      = ErrorCode::kOk;
    void (*invoke)(AsyncOperation*) noexcept              = nullptr;
    void (*destroy)(IoContext&, AsyncOperation*) noexcept = nullptr;
};

/// @brief 只带 ErrorCode 的完成回调；定时器等待等一次性通知使用。
template <class Callback>
struct WaitHandler : AsyncOperation
{
    Callback handler;
    template <class F>
    explicit WaitHandler(F&& callback) noexcept : handler(std::forward<F>(callback))
    {
        invoke = [](AsyncOperation* p) noexcept { static_cast<WaitHandler*>(p)->handler(p->result); };
    }
};

/// @brief 跨线程或延迟投递的无参回调。
template <class Callback>
struct PostedHandler : AsyncOperation
{
    Callback function;
    template <class F>
    explicit PostedHandler(F&& callback) noexcept : function(std::forward<F>(callback))
    {
        invoke = [](AsyncOperation* p) noexcept { static_cast<PostedHandler*>(p)->function(); };
    }
};

class SpinGuard
{
 public:
    explicit SpinGuard(std::atomic_flag& flag) noexcept : flag_(flag)
    {
        while (flag_.test_and_set(std::memory_order_acquire))
        {
        }
    }
    ~SpinGuard()
    {
        flag_.clear(std::memory_order_release);
    }

 private:
    std::atomic_flag& flag_;
};
}  // namespace detail

class IoContext
{
 public:
    IoContext() noexcept
    {
        initialization_ = CreateEventfd(&wake_fd_);
    }
    IoContext(const IoContext&)            = delete;
    IoContext& operator=(const IoContext&) = delete;
    ~IoContext()
    {
        while (local_head_)
        {
            auto* op    = local_head_;
            local_head_ = op->next;
            op->destroy(*this, op);
        }
        while (ready_head_)
        {
            auto* op    = ready_head_;
            ready_head_ = op->next;
            op->destroy(*this, op);
        }
    }

    Executor GetExecutor() noexcept;
    ErrorCode Status() const noexcept
    {
        return initialization_;
    }

    bool Stopped() const noexcept
    {
        return stopped_.load(std::memory_order_acquire);
    }

    [[nodiscard]]
    ErrorCode SetBusyPolling(bool enabled, uint32_t control_interval = 256) noexcept
    {
        if (running_.load() || owner_work_ || work_.load() || !control_interval)
            return ErrorCode::kInvalidArgument;
        busy_             = enabled;
        control_interval_ = control_interval;
        return ErrorCode::kOk;
    }

    bool BusyPolling() const noexcept
    {
        return busy_;
    }

    [[nodiscard]]
    ErrorCode Stop() noexcept
    {
        stopped_.store(true, std::memory_order_release);
        return Signal();
    }

    [[nodiscard]]
    ErrorCode Restart() noexcept
    {
        if (running_.load(std::memory_order_acquire))
            return ErrorCode::kInvalidArgument;
        stopped_.store(false, std::memory_order_release);
        return ErrorCode::kOk;
    }

    [[nodiscard]]
    ErrorCode Run(std::size_t* completed = nullptr, int* sys_errno = nullptr) noexcept
    {
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            return ErrorCode::kInvalidArgument;
        struct Guard
        {
            std::atomic<bool>& flag;
            ~Guard()
            {
                flag.store(false, std::memory_order_release);
            }
        } active{running_};
        std::size_t count = 0;
        struct ResultGuard
        {
            std::size_t* out;
            std::size_t& value;
            ~ResultGuard()
            {
                if (out)
                    *out = value;
            }
        } output{completed, count};
        if (initialization_ != ErrorCode::kOk)
            return initialization_;
        uint32_t spins = 0;
        while (!Stopped())
        {
            CollectPosted();
            std::size_t dispatched = 0;
            while (dispatched < 256 && !Stopped())
            {
                auto* op = Pop();
                if (!op)
                    break;
                const bool external = op->external;
                op->invoke(op);
                op->destroy(*this, op);
                if (external)
                    work_.fetch_sub(1, std::memory_order_release);
                else
                    --owner_work_;
                ++count;
                ++dispatched;
            }
            if (Stopped())
                break;
            if (!owner_work_ && !work_.load(std::memory_order_acquire))
            {
                stopped_.store(true, std::memory_order_release);
                break;
            }
            auto ec = reactor_.Snapshot(wake_fd_.Get());
            if (ec != ErrorCode::kOk)
                return ec;
            const auto retry = reactor_.Probe();
            const bool ready = HasReady();
            if (busy_ && !dispatched && retry != detail::probe_status::ready && ++spins < control_interval_)
                continue;
            spins = 0;
            ec = reactor_.Snapshot(wake_fd_.Get());
            if (ec != ErrorCode::kOk)
                return ec;
            ec = reactor_.Wait(busy_ || ready || retry == detail::probe_status::ready ? 0
                               : retry == detail::probe_status::retry_later           ? 1
                                                                                      : -1,
                               sys_errno);
            if (ec != ErrorCode::kOk)
                return ec;
            if (reactor_.WakeReady())
                DrainWake();
            reactor_.Dispatch();
        }
        return ErrorCode::kOk;
    }

    template <class F>
    [[nodiscard]]
    ErrorCode Post(F&& function) noexcept
    {
        using Stored = std::decay_t<F>;
        static_assert(std::is_nothrow_invocable_r_v<void, Stored&>, "posted handler must be noexcept");
        static_assert(std::is_nothrow_constructible_v<Stored, F&&>, "handler storage must be noexcept");
        if constexpr (std::is_pointer_v<Stored>)
            if (!function)
                return ErrorCode::kInvalidArgument;
        if (initialization_ != ErrorCode::kOk)
            return initialization_;
        // Cross-thread posts have separate storage; they never touch the
        // owner-thread operation pool or its completion queue.
        auto* op = new (std::nothrow) detail::PostedHandler<Stored>(std::forward<F>(function));
        if (!op)
            return ErrorCode::kNoMemory;
        op->external = true;
        op->destroy  = [](IoContext&, detail::AsyncOperation* p) noexcept {
            delete static_cast<detail::PostedHandler<Stored>*>(p);
        };
        ErrorCode ec;
        {
            detail::SpinGuard lock(lock_);
            // Signal before publication while holding the queue lock. The run
            // thread cannot consume the signal without also seeing this node.
            ec = Signal();
            if (ec == ErrorCode::kOk)
            {
                work_.fetch_add(1);
                AppendUnlocked(op);
            }
        }
        if (ec != ErrorCode::kOk)
            op->destroy(*this, op);
        return ec;
    }

 private:
    friend class Connection;
    friend class Acceptor;
    friend class SteadyTimer;
    friend class ExecutorWorkGuard;
    friend struct detail::ConnectionState;
    // Internal operation and reactor services. These do not invoke handlers.
    template <class T, class... Args>
    T* MakeOperation(Args&&... args) noexcept
    {
        static_assert(std::is_nothrow_constructible_v<T, Args&&...>, "operation storage must be noexcept");
        static_assert(std::is_nothrow_destructible_v<T>, "operation destruction must be noexcept");
        auto* op = new (std::nothrow) T(std::forward<Args>(args)...);
        if (op)
            op->destroy = [](IoContext&, detail::AsyncOperation* p) noexcept { delete static_cast<T*>(p); };
        return op;
    }
    void BeginOperation() noexcept
    {
        ++owner_work_;
    }
    void Complete(detail::AsyncOperation* op, ErrorCode ec) noexcept
    {
        op->result = ec;
        op->next   = nullptr;
        if (local_tail_)
            local_tail_->next = op;
        else
            local_head_ = op;
        local_tail_ = op;
    }
    [[nodiscard]]
    ErrorCode Watch(detail::Channel& channel) noexcept
    {
        return initialization_ == ErrorCode::kOk ? reactor_.Attach(channel) : initialization_;
    }
    void Unwatch(detail::Channel& channel) noexcept
    {
        reactor_.Detach(channel);
    }

 private:
    void AppendUnlocked(detail::AsyncOperation* op) noexcept
    {
        op->next = nullptr;
        if (ready_tail_)
            ready_tail_->next = op;
        else
            ready_head_ = op;
        ready_tail_ = op;
    }
    detail::AsyncOperation* Pop() noexcept
    {
        auto* op = local_head_;
        if (op)
        {
            local_head_ = op->next;
            if (!local_head_)
                local_tail_ = nullptr;
        }
        return op;
    }
    void CollectPosted() noexcept
    {
        detail::SpinGuard lock(lock_);
        if (!ready_head_)
            return;
        if (local_tail_)
            local_tail_->next = ready_head_;
        else
            local_head_ = ready_head_;
        local_tail_ = ready_tail_;
        ready_head_ = ready_tail_ = nullptr;
    }
    bool HasReady() noexcept
    {
        if (local_head_)
            return true;
        detail::SpinGuard lock(lock_);
        return ready_head_ != nullptr;
    }
    [[nodiscard]]
    ErrorCode Signal() noexcept
    {
        if (!wake_fd_)
            return initialization_;
        uint64_t one = 1;
        ssize_t n;
        do
        {
            n = ::write(wake_fd_.Get(), &one, sizeof(one));
        } while (n < 0 && errno == EINTR);
        if (n == sizeof(one) || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)))
            return ErrorCode::kOk;
        return n < 0 ? ErrnoToErrorCode(errno) : ErrorCode::kSystem;
    }
    void DrainWake() noexcept
    {
        uint64_t count;
        ssize_t n;
        do
        {
            n = ::read(wake_fd_.Get(), &count, sizeof(count));
        } while (n < 0 && errno == EINTR);
    }
    UniqueFd wake_fd_;
    ErrorCode initialization_ = ErrorCode::kOk;
    detail::Reactor reactor_;
    std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
    std::atomic<bool> running_{false}, stopped_{false};
    std::atomic<std::size_t> work_{0};
    std::size_t owner_work_             = 0;
    detail::AsyncOperation* ready_head_ = nullptr;
    detail::AsyncOperation* ready_tail_ = nullptr;
    detail::AsyncOperation* local_head_ = nullptr;
    detail::AsyncOperation* local_tail_ = nullptr;
    bool busy_                          = false;
    uint32_t control_interval_          = 256;
};

class Executor
{
 public:
    explicit Executor(IoContext& context) noexcept : context_(&context) {}
    IoContext& Context() const noexcept
    {
        return *context_;
    }
    template <class F>
    [[nodiscard]]
    ErrorCode Post(F&& f) const noexcept
    {
        return context_->Post(std::forward<F>(f));
    }

 private:
    IoContext* context_;
};
class ExecutorWorkGuard
{
 public:
    explicit ExecutorWorkGuard(Executor executor) noexcept : context_(&executor.Context())
    {
        context_->work_.fetch_add(1, std::memory_order_release);
    }
    ExecutorWorkGuard(const ExecutorWorkGuard&)            = delete;
    ExecutorWorkGuard& operator=(const ExecutorWorkGuard&) = delete;
    ExecutorWorkGuard(ExecutorWorkGuard&& other) noexcept : context_(std::exchange(other.context_, nullptr)) {}
    ~ExecutorWorkGuard()
    {
        const auto ec = Reset();
        (void)ec;
    }
    [[nodiscard]]
    ErrorCode Reset() noexcept
    {
        if (!context_)
            return ErrorCode::kOk;
        auto* context = std::exchange(context_, nullptr);
        context->work_.fetch_sub(1, std::memory_order_release);
        return context->Signal();
    }

 private:
    IoContext* context_;
};
inline ExecutorWorkGuard MakeWorkGuard(Executor executor) noexcept
{
    return ExecutorWorkGuard(executor);
}
inline Executor IoContext::GetExecutor() noexcept
{
    return Executor(*this);
}
template <class F>
[[nodiscard]]
ErrorCode Post(Executor executor, F&& f) noexcept
{
    return executor.Post(std::forward<F>(f));
}

}  // namespace shm
#endif
