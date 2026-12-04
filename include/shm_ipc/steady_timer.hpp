#ifndef SHM_IPC_STEADY_TIMER_HPP_
#define SHM_IPC_STEADY_TIMER_HPP_

#include <chrono>
#include <sys/timerfd.h>
#include "io_context.hpp"

namespace shm {
class SteadyTimer
{
 public:
    using ClockType = std::chrono::steady_clock;
    explicit SteadyTimer(IoContext& context) noexcept : context_(context) {}
    SteadyTimer(const SteadyTimer&)            = delete;
    SteadyTimer& operator=(const SteadyTimer&) = delete;
    ~SteadyTimer()
    {
        Cancel();
    }

    Executor GetExecutor() noexcept
    {
        return context_.GetExecutor();
    }
    std::size_t Cancel() noexcept
    {
        if (!pending_)
            return 0;
        Finish(ErrorCode::kCancelled);
        return 1;
    }
    void ExpiresAt(ClockType::time_point expiry) noexcept
    {
        Cancel();
        expiry_       = expiry;
        valid_expiry_ = true;
    }
    template <class Rep, class Period>
    void ExpiresAfter(std::chrono::duration<Rep, Period> delay) noexcept
    {
        const auto now       = ClockType::now();
        const auto remaining = ClockType::time_point::max() - now;
        const auto seconds   = std::chrono::duration<long double>(delay).count();
        if (seconds != seconds)
        {
            Cancel();
            valid_expiry_ = false;
            return;
        }
        if (seconds <= 0)
            ExpiresAt(now);
        else if (seconds >= std::chrono::duration<long double>(remaining).count())
            ExpiresAt(ClockType::time_point::max());
        else
            ExpiresAt(now + std::chrono::duration_cast<ClockType::duration>(delay));
    }

    template <class F>
    [[nodiscard]]
    ErrorCode AsyncWait(F&& function) noexcept
    {
        using Stored = std::decay_t<F>;
        static_assert(std::is_nothrow_invocable_r_v<void, Stored&, ErrorCode>, "wait handler must be noexcept");
        static_assert(std::is_nothrow_constructible_v<Stored, F&&>, "handler storage must be noexcept");
        if (pending_ || !valid_expiry_)
            return ErrorCode::kInvalidArgument;
        if constexpr (std::is_pointer_v<Stored>)
            if (!function)
                return ErrorCode::kInvalidArgument;
        if (context_.Status() != ErrorCode::kOk)
            return context_.Status();
        struct Operation : detail::AsyncOperation
        {
            Stored handler;
            explicit Operation(F&& f) noexcept : handler(std::forward<F>(f))
            {
                invoke = [](detail::AsyncOperation* p) noexcept {
                    auto* op = static_cast<Operation*>(p);
                    op->handler(op->result);
                };
            }
        };
        auto* op = context_.MakeOperation<Operation>(std::forward<F>(function));
        if (!op)
            return ErrorCode::kNoMemory;
        UniqueFd timer(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
        auto ec = timer ? ErrorCode::kOk : ErrnoToErrorCode(errno);
        if (ec == ErrorCode::kOk)
        {
            const auto now = ClockType::now();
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
            watch_.ready  = [](void* p, short events) noexcept { static_cast<SteadyTimer*>(p)->OnReady(events); };
            ec            = context_.Watch(watch_);
        }
        if (ec != ErrorCode::kOk)
        {
            op->destroy(context_, op);
            return ec;
        }
        fd_      = std::move(timer);
        pending_ = op;
        context_.BeginOperation();
        return ErrorCode::kOk;
    }

 private:
    void OnReady(short events) noexcept
    {
        if (!pending_)
            return;
        if (!(events & POLLIN))
        {
            Finish(ErrorCode::kSystem);
            return;
        }
        uint64_t count;
        ssize_t n;
        do
        {
            n = ::read(fd_.Get(), &count, sizeof(count));
        } while (n < 0 && errno == EINTR);
        if (n == sizeof(count))
            Finish(ErrorCode::kOk);
        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            Finish(ErrnoToErrorCode(errno));
    }
    void Finish(ErrorCode ec) noexcept
    {
        auto* op = std::exchange(pending_, nullptr);
        context_.Unwatch(watch_);
        fd_.Reset();
        context_.Complete(op, ec);
    }
    IoContext& context_;
    ClockType::time_point expiry_ = ClockType::now();
    UniqueFd fd_;
    detail::ReactorWatch watch_;
    detail::AsyncOperation* pending_ = nullptr;
    bool valid_expiry_               = true;
};
}  // namespace shm
#endif
