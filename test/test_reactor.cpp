// Reactor / Channel 的 readiness 语义测试：
// 1. 没有注册 channel 时 Wait 只按超时返回
// 2. eventfd 可读时对应 channel 报告就绪，未就绪的 channel 保持不变
// 3. 注销后不再维护就绪状态，重复 Attach 被拒绝
// 4. 移动已注册的 channel 会自动注销
#include <shm_ipc/common.h>
#include <shm_ipc/ring_channel.h>
#include <shm_ipc/reactor.h>

#include <sys/eventfd.h>
#include <unistd.h>

#include <cassert>
#include <cstdio>

namespace {
using shm::Channel;
using shm::ErrorCode;
using shm::Reactor;

void signal_eventfd(int fd)
{
    uint64_t one = 1;
    assert(::write(fd, &one, sizeof(one)) == sizeof(one));
}
}  // namespace

int main()
{
    // 1. 空闲超时
    {
        Reactor reactor;
        assert(reactor.Size() == 0);
        assert(reactor.Wait(20) == ErrorCode::kOk);
    }
    std::printf("  PASS: empty reactor wait times out\n");

    // 2. 就绪只报告在对应 channel 上
    {
        Reactor reactor;
        shm::UniqueFd ready, idle;
        assert(shm::CreateEventfd(&ready) == ErrorCode::kOk);
        assert(shm::CreateEventfd(&idle) == ErrorCode::kOk);
        Channel ready_channel, idle_channel;
        ready_channel.SetFd(ready.Get());
        ready_channel.EnableReading();
        idle_channel.SetFd(idle.Get());
        idle_channel.EnableReading();
        ready_channel.Attach(reactor);
        idle_channel.Attach(reactor);
        assert(reactor.Size() == 2);

        assert(reactor.Wait(20) == ErrorCode::kOk);
        assert(!ready_channel.ReadReady() && !idle_channel.ReadReady());

        signal_eventfd(ready.Get());
        assert(reactor.Wait(1000) == ErrorCode::kOk);
        assert(ready_channel.ReadReady());
        assert(!idle_channel.ReadReady());

        // eventfd 计数未读走时会一直可读，读走后才会安静。
        assert(shm::DefaultRingChannel::DrainNotify(ready.Get()) == 1);
        assert(reactor.Wait(20) == ErrorCode::kOk);
        assert(!ready_channel.ReadReady());
    }
    std::printf("  PASS: readiness is reported per channel\n");

    // 3. 注销、重新注册与幂等性
    {
        Reactor reactor;
        shm::UniqueFd fd;
        assert(shm::CreateEventfd(&fd) == ErrorCode::kOk);
        Channel channel;
        channel.SetFd(fd.Get());
        channel.EnableReading();
        channel.Attach(reactor);
        assert(channel.Attached() && reactor.Size() == 1);
        // 重复注册是幂等的：先注销再注册，不会在 Reactor 里留下两份。
        channel.Attach(reactor);
        assert(channel.Attached() && reactor.Size() == 1);
        signal_eventfd(fd.Get());
        assert(reactor.Wait(1000) == ErrorCode::kOk && channel.ReadReady());

        channel.Detach();
        assert(reactor.Size() == 0 && !channel.Attached());
        assert(!channel.ReadReady());
        // 注销后 Wait 只按超时返回，不会被残留事件唤醒。
        assert(reactor.Wait(20) == ErrorCode::kOk);
        assert(!channel.ReadReady());
        // 未注册的 channel 注销无效果。
        channel.Detach();
        assert(reactor.Size() == 0);
    }
    std::printf("  PASS: detach clears readiness and re-attach is idempotent\n");

    // 4. 移动已注册的 channel 会自动注销
    {
        Reactor reactor;
        shm::UniqueFd fd;
        assert(shm::CreateEventfd(&fd) == ErrorCode::kOk);
        Channel source;
        source.SetFd(fd.Get());
        source.EnableReading();
        source.Attach(reactor);
        Channel moved(std::move(source));
        assert(!source.Attached() && !moved.Attached());
        assert(reactor.Size() == 0);
        assert(moved.Fd() == fd.Get());
        moved.Attach(reactor);
        assert(reactor.Size() == 1);
    }
    std::printf("  PASS: moving a registered channel detaches it\n");

    // 5. fd 未设置时无法注册
    {
        Reactor reactor;
        Channel channel;
        channel.Attach(reactor);
        assert(!channel.Attached() && reactor.Size() == 0);
    }
    std::printf("  PASS: channel without fd cannot attach\n");

    std::printf("=== TEST PASSED ===\n");
    return 0;
}
