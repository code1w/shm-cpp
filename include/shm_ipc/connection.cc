/**
 * @file connection.cc
 * @brief 连接的握手与生命周期实现。
 *
 * 数据面（TryReceiveBatch / Publish / ReserveSend / CommitSend）留在头文件里：
 * 它们在每条消息的路径上，跨编译单元会失去内联。
 */

#include "shm_ipc/connection.h"

namespace shm {

Connection::Connection(Connection&& other) noexcept
    : channel_(std::move(other.channel_)),
      socket_(std::move(other.socket_)),
      timeout_(std::move(other.timeout_)),
      socket_channel_(std::move(other.socket_channel_)),
      notify_channel_(std::move(other.notify_channel_)),
      timeout_channel_(std::move(other.timeout_channel_)),
      exchange_(std::move(other.exchange_)),
      fallback_(other.fallback_),
      fallback_size_(other.fallback_size_),
      write_buffer_(other.write_buffer_),
      write_buffer_size_(other.write_buffer_size_),
      sequence_(other.sequence_),
      terminal_(other.terminal_),
      side_(other.side_),
      stage_(other.stage_),
      closed_(other.closed_),
      established_(other.established_),
      handshaking_(other.handshaking_),
      local_prepared_(other.local_prepared_),
      socket_connect_pending_(other.socket_connect_pending_),
      busy_polling_(other.busy_polling_),
      reactor_(other.reactor_),
      send_batch_(std::move(other.send_batch_))
{
    // 通道对象已经接管 fd 与映射，原对象只剩一个"已关闭"的空壳。
    other.fallback_          = nullptr;
    other.fallback_size_     = 0;
    other.write_buffer_      = nullptr;
    other.write_buffer_size_ = 0;
    other.closed_            = true;
    other.established_       = false;
    other.handshaking_       = false;
    other.reactor_           = nullptr;
    // 未提交的零拷贝预留随移动一起作废：写位置不再归本对象所有。
    other.send_reserved_ = false;
    if (reactor_)
        RegisterChannels();
}

Connection& Connection::operator=(Connection&& other) noexcept
{
    if (this == &other)
        return *this;
    Close();
    delete[] fallback_;
    delete[] write_buffer_;
    fallback_                = nullptr;
    fallback_size_           = 0;
    write_buffer_            = nullptr;
    write_buffer_size_       = 0;
    channel_                 = std::move(other.channel_);
    send_batch_              = std::move(other.send_batch_);
    socket_                  = std::move(other.socket_);
    timeout_                 = std::move(other.timeout_);
    socket_channel_          = std::move(other.socket_channel_);
    notify_channel_          = std::move(other.notify_channel_);
    timeout_channel_         = std::move(other.timeout_channel_);
    exchange_                = std::move(other.exchange_);
    fallback_                = other.fallback_;
    fallback_size_           = other.fallback_size_;
    write_buffer_            = other.write_buffer_;
    write_buffer_size_       = other.write_buffer_size_;
    sequence_                = other.sequence_;
    terminal_                = other.terminal_;
    side_                    = other.side_;
    stage_                   = other.stage_;
    closed_                  = other.closed_;
    established_             = other.established_;
    handshaking_             = other.handshaking_;
    local_prepared_          = other.local_prepared_;
    socket_connect_pending_  = other.socket_connect_pending_;
    busy_polling_            = other.busy_polling_;
    reactor_                 = other.reactor_;
    other.fallback_          = nullptr;
    other.fallback_size_     = 0;
    other.write_buffer_      = nullptr;
    other.write_buffer_size_ = 0;
    other.closed_            = true;
    other.established_       = false;
    other.handshaking_       = false;
    other.reactor_           = nullptr;
    other.send_reserved_     = false;
    if (reactor_)
        RegisterChannels();
    return *this;
}

ErrorCode Connection::Connect(const Endpoint& remote, ConnectionOptions options) noexcept
{
    if (!remote.Valid() || options.handshake_timeout.count() <= 0 || handshaking_ || established_)
        return ErrorCode::kInvalidArgument;
    Close();
    UniqueFd socket(::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!socket)
        return ErrnoToErrorCode(errno);
    const auto& address = remote.Address();
    const auto rc       = ::connect(socket.Get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    const bool pending  = rc < 0 && errno == EINPROGRESS;
    if (rc < 0 && !pending)
        return ErrnoToErrorCode(errno);
    const auto ec = BeginHandshake(std::move(socket), ChannelRole::kClient, options.handshake_timeout, pending);
    if (ec != ErrorCode::kOk)
        Close(ec);
    return ec;
}

/// @brief 注册到 Reactor：握手期间监听 socket 与超时，建立后监听通知与 socket

void Connection::Attach(Reactor& reactor) noexcept
{
    Detach();
    reactor_ = &reactor;
    RegisterChannels();
}

void Connection::Detach() noexcept
{
    if (!reactor_)
        return;
    socket_channel_.Detach();
    notify_channel_.Detach();
    timeout_channel_.Detach();
    reactor_ = nullptr;
}

ErrorCode Connection::Progress() noexcept
{
    if (closed_)
        return terminal_;
    if (handshaking_)
    {
        if (timeout_channel_.ReadReady())
        {
            Close(ErrorCode::kTimeout);
            return ErrorCode::kTimeout;
        }
        ProgressHandshake();
    }
    return established_ ? ErrorCode::kOk : ErrorCode::kNotInitialized;
}

void Connection::Close(ErrorCode ec) noexcept
{
    closed_      = true;
    established_ = false;
    handshaking_ = false;
    terminal_    = ec;
    Detach();
    socket_channel_.DisableAll();
    notify_channel_.DisableAll();
    timeout_channel_.DisableAll();
    socket_.Reset();
    timeout_.Reset();
    exchange_.Reset();
    send_reserved_ = false;
    send_batch_    = Writer{};  // 只清理本地字段，不触碰已解除的映射
    channel_       = DefaultRingChannel{};
    busy_polling_  = false;
}

void Connection::RegisterChannels() noexcept
{
    if (!reactor_)
        return;
    if (handshaking_)
    {
        timeout_channel_.Attach(*reactor_);
        socket_channel_.Attach(*reactor_);
    }
    else if (established_)
    {
        notify_channel_.Attach(*reactor_);
        socket_channel_.Attach(*reactor_);
    }
}

ErrorCode Connection::BeginHandshake(UniqueFd fd, ChannelRole role, std::chrono::milliseconds budget,
                                     bool connect_pending) noexcept
{
    socket_                 = std::move(fd);
    side_                   = role;
    stage_                  = 0;
    local_prepared_         = false;
    socket_connect_pending_ = connect_pending;
    closed_                 = false;
    terminal_               = ErrorCode::kNotInitialized;
    socket_channel_.SetFd(socket_.Get());
    socket_channel_.SetEvents(connect_pending ? POLLOUT : Interest());
    timeout_.Reset(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
    if (!timeout_)
        return ErrnoToErrorCode(errno);
    itimerspec spec{};
    spec.it_value.tv_sec  = budget.count() / 1000;
    spec.it_value.tv_nsec = (budget.count() % 1000) * 1000000;
    if (::timerfd_settime(timeout_.Get(), 0, &spec, nullptr) < 0)
        return ErrnoToErrorCode(errno);
    timeout_channel_.SetFd(timeout_.Get());
    timeout_channel_.EnableReading();
    handshaking_ = true;
    RegisterChannels();
    if (!socket_connect_pending_)
        ProgressHandshake();
    return ErrorCode::kOk;
}

void Connection::ProgressHandshake() noexcept
{
    if (socket_connect_pending_)
    {
        if (!socket_channel_.WriteReady() && !socket_channel_.ReadReady())
            return;
        int error        = 0;
        socklen_t length = sizeof(error);
        if (::getsockopt(socket_.Get(), SOL_SOCKET, SO_ERROR, &error, &length) < 0)
        {
            Close(ErrnoToErrorCode(errno));
            return;
        }
        if (error)
        {
            Close(ErrnoToErrorCode(error));
            return;
        }
        socket_connect_pending_ = false;
    }
    while (handshaking_ && stage_ < 4)
    {
        const bool send      = side_ == ChannelRole::kClient ? stage_ < 2 : stage_ >= 2;
        const unsigned index = stage_ % 2;
        if (send && index == 0 && !local_prepared_)
        {
            const auto ec = Access::Prepare(channel_, side_);
            if (ec != ErrorCode::kOk)
            {
                Close(ec);
                return;
            }
            local_prepared_ = true;
        }
        const auto tag = index ? FdTag::kEventfd : FdTag::kMemfd;
        UniqueFd received;
        auto ec = send ? exchange_.Send(socket_.Get(), Access::LocalFd(channel_, index), tag)
                       : exchange_.Receive(socket_.Get(), tag, &received);
        if (ec == ErrorCode::kWouldBlock)
        {
            socket_channel_.SetEvents(Interest());
            return;
        }
        if (ec == ErrorCode::kOk && !send)
            ec = Access::Adopt(channel_, index, std::move(received));
        if (ec != ErrorCode::kOk)
        {
            Close(ec);
            return;
        }
        exchange_.Reset();
        ++stage_;
    }
    if (!handshaking_)
        return;
    // 握手完成：换掉关注对象，改为监听对端的通知 fd。
    timeout_channel_.DisableAll();
    timeout_.Reset();
    if (reactor_)
        timeout_channel_.Detach();
    notify_channel_.SetFd(channel_.NotifyReadFd());
    notify_channel_.EnableReading();
    if (busy_polling_)
        channel_.SetReaderPolling();
    socket_channel_.EnableReading();
    handshaking_ = false;
    established_ = true;
    send_batch_ = Access::StartWrite(channel_);
    RegisterChannels();
}

}  // namespace shm
