#ifndef SHM_IPC_DETAIL_CHANNEL_HPP_
#define SHM_IPC_DETAIL_CHANNEL_HPP_

#include <poll.h>
#include <cstdint>

#include "non_copyable.hpp"

namespace shm::detail {
// Reactor 每轮探针的三种结果：本轮无事可做、仍有未完成工作需尽快重试、已收割到数据。
enum class probe_status
{
    idle,
    retry_later,
    ready
};

/// @brief 一个 fd 的就绪分发，对标 muduo::net::Channel（内部类，与公共同步接口 shm::Channel 无关）。
///
/// 不拥有 fd，只保存关注的事件集与就绪回调。回调是普通函数指针而非虚函数：
/// 类型擦除只在 Bind / BindProbe 中各发生一次，调用点与直接成员调用一致，
/// 数据面每轮 poll 的开销不变。next_/id_ 是 Reactor 维护的侵入式注册身份，
/// 就绪分发按身份而不是对象地址，回调里注销或析构都不会分发到旧地址。
class ReactorChannel : public NonCopyable
{
 public:
    ReactorChannel() noexcept = default;

    /// @brief 绑定就绪回调，Owner 与成员指针需显式指定。
    /// @param owner 回调接收者，生命周期必须覆盖本 ReactorChannel。
    template <class Owner, void (Owner::*Ready)(short) noexcept>
    void Bind(Owner* owner) noexcept
    {
        object_ = owner;
        ready_  = [](void* p, short events) noexcept { (static_cast<Owner*>(p)->*Ready)(events); };
    }
    /// @brief 绑定 busy 轮询探针，接收者必须与 Bind 相同。
    /// @param owner 回调接收者，生命周期必须覆盖本 ReactorChannel。
    template <class Owner, probe_status (Owner::*Probe)() noexcept>
    void BindProbe(Owner* owner) noexcept
    {
        object_ = owner;
        probe_  = [](void* p) noexcept { return (static_cast<Owner*>(p)->*Probe)(); };
    }
    /// @brief 登记要监听的 fd；须在 IoContext::Watch 之前调用。
    void SetFd(int fd) noexcept
    {
        fd_ = fd;
    }
    /// @brief 只关注可读事件。
    void EnableReading() noexcept
    {
        events_ = POLLIN;
    }
    /// @brief 只关注可写事件。
    void EnableWriting() noexcept
    {
        events_ = POLLOUT;
    }
    /// @brief 直接指定关注的事件集，握手期间按阶段在读写之间切换。
    void SetEvents(short events) noexcept
    {
        events_ = events;
    }
    /// @brief 取消全部关注， poll 不再因该 fd 唤醒。
    void DisableAll() noexcept
    {
        events_ = 0;
    }
    int Fd() const noexcept
    {
        return fd_;
    }
    short Events() const noexcept
    {
        return events_;
    }

 private:
    friend class Reactor;
    ReactorChannel* next_                         = nullptr;
    uint64_t id_                           = 0;
    int fd_                                = -1;
    short events_                          = 0;
    void* object_                          = nullptr;
    void (*ready_)(void*, short) noexcept  = nullptr;
    probe_status (*probe_)(void*) noexcept = nullptr;
};
}  // namespace shm::detail
#endif
