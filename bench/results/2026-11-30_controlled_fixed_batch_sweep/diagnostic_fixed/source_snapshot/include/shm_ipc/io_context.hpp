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
class io_context;
class executor;
class executor_work_guard;
class connection;
class acceptor;
class steady_timer;
namespace detail {
struct connection_state;
struct async_operation
{
    bool external                                           = false;
    async_operation* next                                   = nullptr;
    ErrorCode result                                        = ErrorCode::kOk;
    void (*invoke)(async_operation*) noexcept               = nullptr;
    void (*destroy)(io_context&, async_operation*) noexcept = nullptr;
};

class spin_guard
{
 public:
    explicit spin_guard(std::atomic_flag& flag) noexcept : flag_(flag)
    {
        while (flag_.test_and_set(std::memory_order_acquire))
        {
        }
    }
    ~spin_guard() { flag_.clear(std::memory_order_release); }

 private:
    std::atomic_flag& flag_;
};
}  // namespace detail

// One run thread; post and stop may be called by other threads. The context
// must outlive its I/O objects, executors, operations and concurrent callers.
class io_context
{
 public:
    io_context() noexcept { initialization_ = CreateEventfd(&wake_fd_); }
    io_context(const io_context&)            = delete;
    io_context& operator=(const io_context&) = delete;
    ~io_context()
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
        while (chunks_)
        {
            auto* chunk = chunks_;
            chunks_     = chunk->next;
            delete chunk;
        }
    }

    executor get_executor() noexcept;
    ErrorCode status() const noexcept { return initialization_; }
    bool stopped() const noexcept { return stopped_.load(std::memory_order_acquire); }

    [[nodiscard]]
    ErrorCode set_busy_polling(bool enabled, uint32_t control_interval = 256) noexcept
    {
        if (running_.load() || owner_work_ || work_.load() || !control_interval)
            return ErrorCode::kInvalidArgument;
        busy_             = enabled;
        control_interval_ = control_interval;
        return ErrorCode::kOk;
    }
    bool busy_polling() const noexcept { return busy_; }

    [[nodiscard]]
    ErrorCode stop() noexcept
    {
        stopped_.store(true, std::memory_order_release);
        return signal();
    }
    [[nodiscard]]
    ErrorCode restart() noexcept
    {
        if (running_.load(std::memory_order_acquire))
            return ErrorCode::kInvalidArgument;
        stopped_.store(false, std::memory_order_release);
        return ErrorCode::kOk;
    }

    [[nodiscard]]
    ErrorCode run(std::size_t* completed = nullptr, int* sys_errno = nullptr) noexcept
    {
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            return ErrorCode::kInvalidArgument;
        struct guard
        {
            std::atomic<bool>& flag;
            ~guard() { flag.store(false, std::memory_order_release); }
        } active{running_};
        std::size_t count = 0;
        struct result_guard
        {
            std::size_t* out;
            std::size_t& value;
            ~result_guard()
            {
                if (out)
                    *out = value;
            }
        } output{completed, count};
        if (initialization_ != ErrorCode::kOk)
            return initialization_;
        uint32_t spins = 0;
        while (!stopped())
        {
            collect_posted();
            // Include continuations queued by handlers, avoiding a reactor
            // syscall between every buffered message. The budget still bounds
            // re-posting chains and gives timers/control I/O a fair turn.
            std::size_t dispatched = 0;
            while (dispatched < 256 && !stopped())
            {
                auto* op = pop();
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
            if (stopped())
                break;
            if (!owner_work_ && !work_.load(std::memory_order_acquire))
            {
                stopped_.store(true, std::memory_order_release);
                break;
            }
            auto ec = reactor_.snapshot(wake_fd_.Get());
            if (ec != ErrorCode::kOk)
                return ec;
            const auto retry = reactor_.probe();
            const bool ready = has_ready();
            if (busy_ && !dispatched && retry != detail::probe_status::ready && ++spins < control_interval_)
                continue;
            spins = 0;
            // Probes may change fd interests or unregister slots.
            ec = reactor_.snapshot(wake_fd_.Get());
            if (ec != ErrorCode::kOk)
                return ec;
            ec = reactor_.wait(busy_ || ready || retry == detail::probe_status::ready ? 0
                               : retry == detail::probe_status::retry_later           ? 1
                                                                                      : -1,
                               sys_errno);
            if (ec != ErrorCode::kOk)
                return ec;
            if (reactor_.wake_ready())
                drain_wake();
            reactor_.dispatch();
        }
        return ErrorCode::kOk;
    }

    template <class F>
    [[nodiscard]]
    ErrorCode post(F&& function) noexcept
    {
        using stored = std::decay_t<F>;
        static_assert(std::is_nothrow_invocable_r_v<void, stored&>, "posted handler must be noexcept");
        static_assert(std::is_nothrow_constructible_v<stored, F&&>, "handler storage must be noexcept");
        if constexpr (std::is_pointer_v<stored>)
            if (!function)
                return ErrorCode::kInvalidArgument;
        if (initialization_ != ErrorCode::kOk)
            return initialization_;
        struct operation : detail::async_operation
        {
            stored function;
            explicit operation(F&& f) noexcept : function(std::forward<F>(f))
            {
                invoke = [](detail::async_operation* p) noexcept { static_cast<operation*>(p)->function(); };
            }
        };
        // Cross-thread posts have separate storage; they never touch the
        // owner-thread operation pool or its completion queue.
        auto* op = new (std::nothrow) operation(std::forward<F>(function));
        if (!op)
            return ErrorCode::kNoMemory;
        op->external = true;
        op->destroy  = [](io_context&, detail::async_operation* p) noexcept { delete static_cast<operation*>(p); };
        ErrorCode ec;
        {
            detail::spin_guard lock(lock_);
            // Signal before publication while holding the queue lock. The run
            // thread cannot consume the signal without also seeing this node.
            ec = signal();
            if (ec == ErrorCode::kOk)
            {
                work_.fetch_add(1);
                append_unlocked(op);
            }
        }
        if (ec != ErrorCode::kOk)
            op->destroy(*this, op);
        return ec;
    }

 private:
    friend class connection;
    friend class acceptor;
    friend class steady_timer;
    friend class executor_work_guard;
    friend struct detail::connection_state;
    // Internal operation and reactor services. These do not invoke handlers.
    template <class T, class... Args>
    T* make_operation(Args&&... args) noexcept
    {
        static_assert(std::is_nothrow_constructible_v<T, Args&&...>, "operation storage must be noexcept");
        static_assert(std::is_nothrow_destructible_v<T>, "operation destruction must be noexcept");
        if constexpr (sizeof(T) <= slot_size && alignof(T) <= alignof(std::max_align_t))
        {
            auto* storage = acquire_slot();
            if (!storage)
                return nullptr;
            auto* op    = new (storage->storage) T(std::forward<Args>(args)...);
            op->destroy = [](io_context& context, detail::async_operation* p) noexcept {
                auto* object = static_cast<T*>(p);
                object->~T();
                context.release_slot(reinterpret_cast<slot*>(object));
            };
            return op;
        }
        else
        {
            auto* op = new (std::nothrow) T(std::forward<Args>(args)...);
            if (op)
                op->destroy = [](io_context&, detail::async_operation* p) noexcept { delete static_cast<T*>(p); };
            return op;
        }
    }
    void begin_operation() noexcept { ++owner_work_; }
    void complete(detail::async_operation* op, ErrorCode ec) noexcept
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
    ErrorCode watch(detail::reactor_watch& w) noexcept
    {
        return initialization_ == ErrorCode::kOk ? reactor_.attach(w) : initialization_;
    }
    void unwatch(detail::reactor_watch& w) noexcept { reactor_.detach(w); }

 private:
    static constexpr std::size_t slot_size = 256;
    struct alignas(std::max_align_t) slot
    {
        unsigned char storage[slot_size];
        slot* next;
    };
    struct chunk
    {
        chunk* next = nullptr;
        slot slots[64];
    };
    slot* acquire_slot() noexcept
    {
        if (!free_)
        {
            auto* next = new (std::nothrow) chunk;
            if (!next)
                return nullptr;
            next->next = chunks_;
            chunks_    = next;
            for (auto& s : next->slots)
            {
                s.next = free_;
                free_  = &s;
            }
        }
        auto* s = free_;
        free_   = s->next;
        return s;
    }
    void release_slot(slot* s) noexcept
    {
        s->next = free_;
        free_   = s;
    }
    void append_unlocked(detail::async_operation* op) noexcept
    {
        op->next = nullptr;
        if (ready_tail_)
            ready_tail_->next = op;
        else
            ready_head_ = op;
        ready_tail_ = op;
    }
    detail::async_operation* pop() noexcept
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
    void collect_posted() noexcept
    {
        detail::spin_guard lock(lock_);
        if (!ready_head_)
            return;
        if (local_tail_)
            local_tail_->next = ready_head_;
        else
            local_head_ = ready_head_;
        local_tail_ = ready_tail_;
        ready_head_ = ready_tail_ = nullptr;
    }
    bool has_ready() noexcept
    {
        if (local_head_)
            return true;
        detail::spin_guard lock(lock_);
        return ready_head_ != nullptr;
    }
    [[nodiscard]]
    ErrorCode signal() noexcept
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
    void drain_wake() noexcept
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
    detail::reactor reactor_;
    std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
    std::atomic<bool> running_{false}, stopped_{false};
    std::atomic<std::size_t> work_{0};
    std::size_t owner_work_              = 0;
    detail::async_operation* ready_head_ = nullptr;
    detail::async_operation* ready_tail_ = nullptr;
    detail::async_operation* local_head_ = nullptr;
    detail::async_operation* local_tail_ = nullptr;
    chunk* chunks_                       = nullptr;
    slot* free_                          = nullptr;
    bool busy_                           = false;
    uint32_t control_interval_           = 256;
};

class executor
{
 public:
    explicit executor(io_context& context) noexcept : context_(&context) {}
    io_context& context() const noexcept { return *context_; }
    template <class F>
    [[nodiscard]]
    ErrorCode post(F&& f) const noexcept
    {
        return context_->post(std::forward<F>(f));
    }

 private:
    io_context* context_;
};
class executor_work_guard
{
 public:
    explicit executor_work_guard(executor executor) noexcept : context_(&executor.context())
    {
        context_->work_.fetch_add(1, std::memory_order_release);
    }
    executor_work_guard(const executor_work_guard&)            = delete;
    executor_work_guard& operator=(const executor_work_guard&) = delete;
    executor_work_guard(executor_work_guard&& other) noexcept : context_(std::exchange(other.context_, nullptr)) {}
    ~executor_work_guard()
    {
        const auto ec = reset();
        (void)ec;
    }
    [[nodiscard]]
    ErrorCode reset() noexcept
    {
        if (!context_)
            return ErrorCode::kOk;
        auto* context = std::exchange(context_, nullptr);
        context->work_.fetch_sub(1, std::memory_order_release);
        return context->signal();
    }

 private:
    io_context* context_;
};
inline executor_work_guard make_work_guard(executor executor) noexcept { return executor_work_guard(executor); }
inline executor io_context::get_executor() noexcept { return executor(*this); }
template <class F>
[[nodiscard]]
ErrorCode post(executor executor, F&& f) noexcept
{
    return executor.post(std::forward<F>(f));
}

}  // namespace shm
#endif
