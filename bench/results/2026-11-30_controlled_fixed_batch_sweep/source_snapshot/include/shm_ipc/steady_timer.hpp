#ifndef SHM_IPC_STEADY_TIMER_HPP_
#define SHM_IPC_STEADY_TIMER_HPP_

#include <chrono>
#include <sys/timerfd.h>
#include "io_context.hpp"

namespace shm {
class steady_timer
{
 public:
    using clock_type = std::chrono::steady_clock;
    explicit steady_timer(io_context& context) noexcept : context_(context) {}
    steady_timer(const steady_timer&)            = delete;
    steady_timer& operator=(const steady_timer&) = delete;
    ~steady_timer() { cancel(); }

    executor get_executor() noexcept { return context_.get_executor(); }
    std::size_t cancel() noexcept
    {
        if (!pending_)
            return 0;
        finish(ErrorCode::kCancelled);
        return 1;
    }
    void expires_at(clock_type::time_point expiry) noexcept
    {
        cancel();
        expiry_       = expiry;
        valid_expiry_ = true;
    }
    template <class Rep, class Period>
    void expires_after(std::chrono::duration<Rep, Period> delay) noexcept
    {
        // Saturate instead of overflowing when an application supplies a large duration.
        const auto now       = clock_type::now();
        const auto remaining = clock_type::time_point::max() - now;
        const auto seconds   = std::chrono::duration<long double>(delay).count();
        if (seconds != seconds)
        {
            cancel();
            valid_expiry_ = false;
            return;
        }
        if (seconds <= 0)
            expires_at(now);
        else if (seconds >= std::chrono::duration<long double>(remaining).count())
            expires_at(clock_type::time_point::max());
        else
            expires_at(now + std::chrono::duration_cast<clock_type::duration>(delay));
    }

    template <class F>
    [[nodiscard]]
    ErrorCode async_wait(F&& function) noexcept
    {
        using stored = std::decay_t<F>;
        static_assert(std::is_nothrow_invocable_r_v<void, stored&, ErrorCode>, "wait handler must be noexcept");
        static_assert(std::is_nothrow_constructible_v<stored, F&&>, "handler storage must be noexcept");
        if (pending_ || !valid_expiry_)
            return ErrorCode::kInvalidArgument;
        if constexpr (std::is_pointer_v<stored>)
            if (!function)
                return ErrorCode::kInvalidArgument;
        if (context_.status() != ErrorCode::kOk)
            return context_.status();
        struct operation : detail::async_operation
        {
            stored handler;
            explicit operation(F&& f) noexcept : handler(std::forward<F>(f))
            {
                invoke = [](detail::async_operation* p) noexcept {
                    auto* op = static_cast<operation*>(p);
                    op->handler(op->result);
                };
            }
        };
        auto* op = context_.make_operation<operation>(std::forward<F>(function));
        if (!op)
            return ErrorCode::kNoMemory;
        UniqueFd timer(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
        auto ec = timer ? ErrorCode::kOk : ErrnoToErrorCode(errno);
        if (ec == ErrorCode::kOk)
        {
            const auto now = clock_type::now();
            const auto ns =
                expiry_ > now ? std::chrono::duration_cast<std::chrono::nanoseconds>(expiry_ - now).count() : 1;
            itimerspec specification{};
            specification.it_value.tv_sec  = ns / 1000000000;
            specification.it_value.tv_nsec = ns % 1000000000;
            if (::timerfd_settime(timer.Get(), 0, &specification, nullptr) < 0)
                ec = ErrnoToErrorCode(errno);
        }
        if (ec == ErrorCode::kOk)
        {
            watch_.fd     = timer.Get();
            watch_.events = POLLIN;
            watch_.object = this;
            watch_.ready  = [](void* p, short events) noexcept { static_cast<steady_timer*>(p)->on_ready(events); };
            ec            = context_.watch(watch_);
        }
        if (ec != ErrorCode::kOk)
        {
            op->destroy(context_, op);
            return ec;
        }
        fd_      = std::move(timer);
        pending_ = op;
        context_.begin_operation();
        return ErrorCode::kOk;
    }

 private:
    void on_ready(short events) noexcept
    {
        if (!pending_)
            return;
        if (!(events & POLLIN))
        {
            finish(ErrorCode::kSystem);
            return;
        }
        uint64_t count;
        ssize_t n;
        do
        {
            n = ::read(fd_.Get(), &count, sizeof(count));
        } while (n < 0 && errno == EINTR);
        if (n == sizeof(count))
            finish(ErrorCode::kOk);
        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            finish(ErrnoToErrorCode(errno));
    }
    void finish(ErrorCode ec) noexcept
    {
        auto* op = std::exchange(pending_, nullptr);
        context_.unwatch(watch_);
        fd_.Reset();
        context_.complete(op, ec);
    }
    io_context& context_;
    clock_type::time_point expiry_ = clock_type::now();
    UniqueFd fd_;
    detail::reactor_watch watch_;
    detail::async_operation* pending_ = nullptr;
    bool valid_expiry_                = true;
};
}  // namespace shm
#endif
