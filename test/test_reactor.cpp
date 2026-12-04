// Reactor / Channel 的 readiness 语义测试：
// 1. 没有注册 channel 时 Wait 只按超时返回
// 2. eventfd 可读时对应 channel 报告就绪，未就绪的 channel 保持不变
// 3. 注销后不再维护就绪状态，重复 Attach 被拒绝
// 4. 移动已注册的 channel 会自动注销
#include <shm_ipc/common.hpp>
#include <shm_ipc/ring_channel.hpp>
#include <shm_ipc/reactor.hpp>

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
        assert(reactor.Attach(ready_channel) == ErrorCode::kOk);
        assert(reactor.Attach(idle_channel) == ErrorCode::kOk);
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

    // 3. 注销与重复注册
    {
        Reactor reactor;
        shm::UniqueFd fd;
        assert(shm::CreateEventfd(&fd) == ErrorCode::kOk);
        Channel channel;
        channel.SetFd(fd.Get());
        channel.EnableReading();
        assert(reactor.Attach(channel) == ErrorCode::kOk);
        // 已注册的 channel 不能再次注册。
        assert(reactor.Attach(channel) == ErrorCode::kInvalidArgument);
        signal_eventfd(fd.Get());
        assert(reactor.Wait(1000) == ErrorCode::kOk && channel.ReadReady());

        reactor.Detach(channel);
        assert(reactor.Size() == 0 && !channel.Attached());
        assert(!channel.ReadReady());
        // 注销后 Wait 只按超时返回，不会被残留事件唤醒。
        assert(reactor.Wait(20) == ErrorCode::kOk);
        assert(!channel.ReadReady());
        // 未注册的 channel 注销无效果。
        reactor.Detach(channel);
        assert(reactor.Size() == 0);
    }
    std::printf("  PASS: detach clears readiness and rejects double attach\n");

    // 4. 移动已注册的 channel 会自动注销
    {
        Reactor reactor;
        shm::UniqueFd fd;
        assert(shm::CreateEventfd(&fd) == ErrorCode::kOk);
        Channel source;
        source.SetFd(fd.Get());
        source.EnableReading();
        assert(reactor.Attach(source) == ErrorCode::kOk);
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
        assert(reactor.Attach(channel) == ErrorCode::kInvalidArgument);
    }
    std::printf("  PASS: channel without fd cannot attach\n");

    std::printf("=== TEST PASSED ===\n");
    return 0;
}
