#include <shm_ipc/async.hpp>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <limits>

using E = shm::ErrorCode;
#define CHECK(x)                                                 \
    do                                                           \
    {                                                            \
        if (!(x))                                                \
        {                                                        \
            std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); \
            std::abort();                                        \
        }                                                        \
    } while (0)
static int fail_after = -1;
extern "C" void* __real__ZnwmRKSt9nothrow_t(std::size_t, const std::nothrow_t&);
extern "C" void* __real__ZnamRKSt9nothrow_t(std::size_t, const std::nothrow_t&);
static bool allocation_fails() noexcept
{
    if (fail_after < 0)
        return false;
    if (!fail_after--)
    {
        fail_after = -1;
        return true;
    }
    return false;
}
extern "C" void* __wrap__ZnwmRKSt9nothrow_t(std::size_t size, const std::nothrow_t& tag) noexcept
{
    return allocation_fails() ? nullptr : __real__ZnwmRKSt9nothrow_t(size, tag);
}
extern "C" void* __wrap__ZnamRKSt9nothrow_t(std::size_t size, const std::nothrow_t& tag) noexcept
{
    return allocation_fails() ? nullptr : __real__ZnamRKSt9nothrow_t(size, tag);
}

static void deferred_stop_restart()
{
    shm::io_context context;
    int completed = 0;
    CHECK(context.post([&]() noexcept {
        CHECK(context.run() == E::kInvalidArgument);
        CHECK(context.restart() == E::kInvalidArgument);
        ++completed;
        CHECK(context.stop() == E::kOk);
    }) == E::kOk);
    CHECK(context.post([&]() noexcept { ++completed; }) == E::kOk);
    CHECK(completed == 0);
    std::size_t count = 0;
    CHECK(context.run(&count) == E::kOk && count == 1 && completed == 1);
    CHECK(context.run(&count) == E::kOk && count == 0);
    CHECK(context.restart() == E::kOk);
    CHECK(context.run(&count) == E::kOk && count == 1 && completed == 2 && context.stopped());
    void (*empty)() noexcept = nullptr;
    CHECK(context.post(empty) == E::kInvalidArgument);
}

static void timers()
{
    shm::io_context context;
    int cancelled = 0, success = 0;
    {
        shm::steady_timer timer(context);
        timer.expires_after(std::chrono::seconds(10));
        CHECK(timer.async_wait([&](E ec) noexcept {
            CHECK(ec == E::kCancelled);
            ++cancelled;
        }) == E::kOk);
        CHECK(timer.cancel() == 1 && timer.cancel() == 0);
        timer.expires_after(std::chrono::nanoseconds(-1));
        CHECK(timer.async_wait([&](E ec) noexcept {
            CHECK(ec == E::kOk);
            ++success;
        }) == E::kOk);
        CHECK(timer.async_wait([](E) noexcept {}) == E::kInvalidArgument);
        CHECK(cancelled == 0 && success == 0);
        CHECK(context.run() == E::kOk);
        CHECK(cancelled == 1 && success == 1);
        CHECK(context.restart() == E::kOk);
        CHECK(timer.async_wait([&](E ec) noexcept {
            CHECK(ec == E::kCancelled);
            ++cancelled;
        }) == E::kOk);
        // Destruction queues cancellation; it does not invoke application code.
    }
    CHECK(cancelled == 1);
    CHECK(context.run() == E::kOk && cancelled == 2);
}

struct repost
{
    shm::io_context* context;
    int* count;
    bool* timer_fired;
    void operator()() noexcept
    {
        ++*count;
        CHECK(*count < 100000);
        if (!*timer_fired)
            CHECK(context->post(*this) == E::kOk);
    }
};
static void fairness(bool busy)
{
    shm::io_context context;
    CHECK(context.set_busy_polling(busy) == E::kOk);
    shm::steady_timer timer(context);
    bool fired    = false;
    int callbacks = 0;
    timer.expires_after(std::chrono::nanoseconds(1));
    CHECK(timer.async_wait([&](E ec) noexcept {
        CHECK(ec == E::kOk);
        fired = true;
    }) == E::kOk);
    CHECK(context.post(repost{&context, &callbacks, &fired}) == E::kOk);
    CHECK(context.run() == E::kOk && fired && callbacks > 0);
}

static void timer_extremes()
{
    shm::io_context context;
    shm::steady_timer timer(context);
    timer.expires_after(std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN()));
    CHECK(timer.async_wait([](E) noexcept {}) == E::kInvalidArgument);
    timer.expires_at(shm::steady_timer::clock_type::time_point::min());
    bool fired = false;
    CHECK(timer.async_wait([&](E ec) noexcept {
        CHECK(ec == E::kOk);
        fired = true;
    }) == E::kOk);
    CHECK(context.run() == E::kOk && fired);
}

static void memory_failure()
{
    shm::io_context context;
    int completed = 0;
    fail_after    = 0;
    CHECK(context.post([&]() noexcept { ++completed; }) == E::kNoMemory);
    CHECK(completed == 0);
    CHECK(context.post([&]() noexcept { ++completed; }) == E::kOk);
    CHECK(context.run() == E::kOk && completed == 1);
    CHECK(context.restart() == E::kOk);
    auto large = [storage = std::array<char, 1024>{}, &completed]() noexcept {
        CHECK(storage[0] == 0);
        ++completed;
    };
    fail_after = 0;
    CHECK(context.post(large) == E::kNoMemory);
    CHECK(context.post(large) == E::kOk);
    CHECK(context.run() == E::kOk && completed == 2);

    shm::io_context next;
    shm::steady_timer timer(next);
    timer.expires_after(std::chrono::milliseconds(1));
    CHECK(timer.async_wait([&](E ec) noexcept {
        CHECK(ec == E::kOk);
        ++completed;
    }) == E::kOk);
    // Fail each of the two snapshot arrays. The wait must survive both errors.
    fail_after = 0;
    CHECK(next.run() == E::kNoMemory && completed == 2);
    fail_after = 1;
    CHECK(next.run() == E::kNoMemory && completed == 2);
    CHECK(next.run() == E::kOk && completed == 3);
}

struct producer
{
    shm::io_context* context;
    shm::executor_work_guard* work;
    int* completed;
};
static void* produce(void* argument)
{
    auto& p = *static_cast<producer*>(argument);
    for (int i = 0; i < 10000; ++i)
        CHECK(p.context->post([count = p.completed]() noexcept { ++*count; }) == E::kOk);
    CHECK(p.work->reset() == E::kOk);
    return nullptr;
}
static void cross_thread()
{
    shm::io_context context;
    auto work     = shm::make_work_guard(context.get_executor());
    int completed = 0;
    producer p{&context, &work, &completed};
    pthread_t thread;
    CHECK(::pthread_create(&thread, nullptr, produce, &p) == 0);
    CHECK(context.run() == E::kOk);
    CHECK(::pthread_join(thread, nullptr) == 0);
    CHECK(completed == 10000);
}

int main()
{
    deferred_stop_restart();
    timers();
    fairness(false);
    fairness(true);
    timer_extremes();
    memory_failure();
    cross_thread();
    std::puts("PASS: async context, timer cancellation, fairness, allocation recovery, cross-thread post");
}
