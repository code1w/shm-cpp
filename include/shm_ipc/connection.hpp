/**
 * @file connection.hpp
 * @brief 一条已握手的双向通道（readiness 模型，无回调）
 *
 * 握手由 Reactor 驱动：Connect 发起非阻塞连接并交换 SCM_RIGHTS，之后每次
 * socket 就绪时推进一次，HandshakeDone() 为 true 即可收发。
 *
 * 收发都是非阻塞的：环空或环满返回 kWouldBlock，由调用方决定是重试还是
 * 等待 Reactor。数据面沿用批量收割与批量发布，快路径不产生系统调用。
 */

#ifndef SHM_IPC_CONNECTION_HPP_
#define SHM_IPC_CONNECTION_HPP_

#include <sys/timerfd.h>

#include <chrono>
#include <cstring>

#include "buffer.hpp"
#include "codec.hpp"
#include "common.hpp"
#include "detail/channel_access.hpp"
#include "detail/fd_exchange.hpp"
#include "detail/non_copyable.hpp"
#include "endpoint.hpp"
#include "error.hpp"
#include "message_codec.hpp"
#include "message_header.hpp"
#include "reactor.hpp"
#include "ring_channel.hpp"

namespace shm {

struct ConnectionOptions
{
    std::chrono::milliseconds handshake_timeout{5000};
};

/// @brief 一条双向通道：非阻塞收发，握手由 Reactor 驱动
///
/// 生命周期：可移动（移动会自动从 Reactor 注销，需重新 Attach）；析构即关闭。
/// 借用视图只在下一次 TryReceive 之前有效，需要跨调用保存请自行拷贝。
class Connection : public detail::NonCopyable
{
    friend class Acceptor;

 public:
    Connection() noexcept = default;
    Connection(Connection&& other) noexcept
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
          reactor_(other.reactor_)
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
        if (reactor_)
            RegisterChannels();
    }
    Connection& operator=(Connection&& other) noexcept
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
        if (reactor_)
            RegisterChannels();
        return *this;
    }
    ~Connection()
    {
        Close();
        delete[] fallback_;
        delete[] write_buffer_;
    }

    /// @brief 发起非阻塞连接并开始握手
    /// @param remote   服务端 endpoint
    /// @param options  握手期限
    /// @return 非 kOk 表示连接未能发起；稍后的握手失败由超时或 Progress 报告
    [[nodiscard]]
    ErrorCode Connect(const Endpoint& remote, ConnectionOptions options = {}) noexcept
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
    void Attach(Reactor& reactor) noexcept
    {
        Detach();
        reactor_ = &reactor;
        RegisterChannels();
    }
    /// @brief 从 Reactor 注销；未注册时无效果
    void Detach() noexcept
    {
        if (!reactor_)
            return;
        reactor_->Detach(socket_channel_);
        reactor_->Detach(notify_channel_);
        reactor_->Detach(timeout_channel_);
        reactor_ = nullptr;
    }
    /// @brief 握手是否已完成
    bool HandshakeDone() const noexcept
    {
        return established_;
    }
    /// @brief 握手完成且未关闭
    bool IsOpen() const noexcept
    {
        return established_ && !closed_;
    }
    /// @brief 是否已经终止（从未建立、出错或对端退出）
    ///
    /// 握手进行中的连接既不是 IsOpen 也不是 Closed，需要单独判断。
    bool Closed() const noexcept
    {
        return closed_;
    }
    /// @brief 上一次 Reactor::Wait 之后本连接是否有事可做
    ///
    /// 握手期间看 socket，建立后看通知 fd 与 socket（后者用于发现对端退出）。
    bool ReadReady() const noexcept
    {
        return socket_channel_.ReadReady() || notify_channel_.ReadReady();
    }
    /// @brief 推进握手；握手期间收到就绪后调用
    /// @return kOk 握手已完成；kNotInitialized 仍在进行；其余为失败原因
    [[nodiscard]]
    ErrorCode Progress() noexcept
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
    /// @brief 开启后本端持续轮询，对端随即不再写通知 eventfd
    ///
    /// 一旦开启就不能退回 poll 等待：对端已不再发通知，阻塞读会永久等待。
    /// 需要恢复时请重新建连。
    void SetBusyPolling(bool enabled) noexcept
    {
        busy_polling_ = enabled;
        if (enabled && established_)
            channel_.SetReaderPolling();
    }

    /// @brief 非阻塞接收一条消息
    /// @param out 输出：消息体与序号，视图在下一次 TryReceive 前有效
    /// @return kOk 取到消息；kWouldBlock 环空；kNotInitialized 握手未完成；其余为终止原因
    [[nodiscard]]
    ErrorCode TryReceive(MessageView* out) noexcept
    {
        std::size_t count = 0;
        const auto ec     = TryReceiveBatch(out, 1, &count);
        return ec;
    }

    /// @brief 非阻塞批量接收：一次 Peek、循环解析、最后一次 CommitRead
    /// @param out   输出数组，容量至少为 max
    /// @param max   本轮最多接收条数
    /// @param count 输出：实际接收条数，先置零
    /// @return kOk 至少取到一条；kWouldBlock 环空；其余为终止原因
    [[nodiscard]]
    ErrorCode TryReceiveBatch(MessageView* out, std::size_t max, std::size_t* count) noexcept
    {
        if (count)
            *count = 0;
        if (!out || !max)
            return ErrorCode::kInvalidArgument;
        if (!established_ || closed_)
            return closed_ ? terminal_ : ErrorCode::kNotInitialized;
        std::size_t delivered = 0;
        while (delivered < max)
        {
            // seen 必须在读取之前取：否则"取基线 → 读环"之间到达的写入会被
            // PrepareWait 误判为已看到，导致丢唤醒。
            const uint64_t seen = channel_.WritePos();
            const void* first   = nullptr;
            const void* second  = nullptr;
            uint32_t first_size = 0, second_size = 0;
            const int rc = channel_.Peek(&first, &first_size, &second, &second_size);
            if (rc == -2)
            {
                Close(ErrorCode::kProtocol);
                return ErrorCode::kProtocol;
            }
            if (rc)
            {
                // 环空：先确认对端是否已经退出，再声明等待。
                const auto peer = CheckPeer();
                if (peer != ErrorCode::kOk)
                    return peer;
                if (busy_polling_ || ArmWait(seen))
                    break;
                continue;  // seen 之后有新数据，再读一轮
            }
            const uint32_t available = first_size + second_size;
            const char* bytes        = static_cast<const char*>(first);
            if (second_size)
            {
                // 非镜像映射下帧可能跨环尾，把本次视图线性化。
                const auto ec = Reserve(fallback_, fallback_size_, available);
                if (ec != ErrorCode::kOk)
                {
                    Close(ec);
                    return ec;
                }
                std::memcpy(fallback_, first, first_size);
                std::memcpy(fallback_ + first_size, second, second_size);
                bytes = fallback_;
            }
            uint32_t offset = 0;
            while (available - offset >= sizeof(MsgHeader) && delivered < max)
            {
                MsgHeader header;
                std::memcpy(&header, bytes + offset, sizeof(header));
                if (header.len > kMaxMessageSize)
                {
                    if (offset)
                        channel_.CommitRead(offset);
                    Close(ErrorCode::kProtocol);
                    return ErrorCode::kProtocol;
                }
                if (header.len > available - offset - sizeof(header))
                    break;  // 帧不完整，留在环中等下一次
                const MessageView view{{header.len ? bytes + offset + sizeof(header) : nullptr, header.len},
                                       header.seq};
                out[delivered++] = view;
                offset += sizeof(header) + header.len;
            }
            if (offset)
                channel_.CommitRead(offset);
            // 未达批量上限且环已取空时进入下一轮，由 ArmWait 分支收尾。
        }
        if (count)
            *count = delivered;
        return delivered ? ErrorCode::kOk : ErrorCode::kWouldBlock;
    }

    /// @brief 非阻塞发送一条消息
    [[nodiscard]]
    ErrorCode TrySend(ConstBuffer payload) noexcept
    {
        return TrySendMessages(&payload, 1, nullptr);
    }
    /// @brief 可写缓冲区重载：避免模板重载决议把缓冲区当成 POD 消息
    [[nodiscard]]
    ErrorCode TrySend(MutableBuffer payload) noexcept
    {
        return TrySend(ConstBuffer{payload.data, payload.size});
    }
    /// @brief 非阻塞发送一个 POD 消息（带类型标签）
    template <class T>
    [[nodiscard]]
    ErrorCode TrySend(const T& message) noexcept
    {
        PodMessageCodec<T> codec;
        std::size_t committed = 0;
        return Publish(codec, &message, 1, &committed);
    }
    /// @brief 非阻塞批量发送：一次编码多帧，只发布一次写位置
    ///
    /// 环空间不足时发布已完成的完整前缀，committed 给出前缀长度；
    /// 调用方只能重发 [committed, count)，已发布部分不可撤回。
    /// @param payloads  消息体数组，count 为 0 时可以为 nullptr
    /// @param count     消息条数
    /// @param committed 输出：已发布的消息条数
    [[nodiscard]]
    ErrorCode TrySendMessages(const ConstBuffer* payloads, std::size_t count, std::size_t* committed) noexcept
    {
        if (committed)
            *committed = 0;
        if (!payloads && count)
            return ErrorCode::kInvalidArgument;
        RawMessageCodec codec;
        return Publish(codec, payloads, count, committed);
    }

    /// @brief 读环中尚未消费的字节数
    [[nodiscard]]
    uint64_t ReadableBytes() const noexcept
    {
        return IsOpen() ? channel_.Readable() : 0;
    }
    /// @brief 写环中剩余可写字节数
    [[nodiscard]]
    uint64_t WritableBytes() const noexcept
    {
        return IsOpen() ? channel_.WritableBytes() : 0;
    }
    /// @brief 关闭连接；之后收发返回关闭时的原因
    void Close() noexcept
    {
        Close(ErrorCode::kNotInitialized);
    }

 private:
    using Access = detail::ChannelAccess<8 * 1024 * 1024>;

    /// @brief 单条消息的最大长度（不含帧头）
    static constexpr uint32_t kMaxMessageSize = 8 * 1024 * 1024 - sizeof(MsgHeader);

    void Close(ErrorCode ec) noexcept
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
        channel_      = DefaultRingChannel{};
        busy_polling_ = false;
    }
    // 把当前有意义的 channel 注册到 Reactor。
    void RegisterChannels() noexcept
    {
        if (!reactor_)
            return;
        if (handshaking_)
        {
            (void)reactor_->Attach(timeout_channel_);
            (void)reactor_->Attach(socket_channel_);
        }
        else if (established_)
        {
            (void)reactor_->Attach(notify_channel_);
            (void)reactor_->Attach(socket_channel_);
        }
    }
    [[nodiscard]]
    ErrorCode BeginHandshake(UniqueFd fd, ChannelRole role, std::chrono::milliseconds budget,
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
    void ProgressHandshake() noexcept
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
            reactor_->Detach(timeout_channel_);
        notify_channel_.SetFd(channel_.NotifyReadFd());
        notify_channel_.EnableReading();
        if (busy_polling_)
            channel_.SetReaderPolling();
        socket_channel_.EnableReading();
        handshaking_ = false;
        established_ = true;
        RegisterChannels();
    }
    // 握手期间关注的方向：客户端先发后收，服务端相反。
    [[nodiscard]]
    short Interest() const noexcept
    {
        return (side_ == ChannelRole::kClient ? stage_ < 2 : stage_ >= 2) ? POLLOUT : POLLIN;
    }
    // 环空时调用：读走通知计数并声明等待，让对端下次写入时唤醒本端。
    // 返回 true 表示可以进入 poll，false 表示 seen 之后已有新数据。
    [[nodiscard]]
    bool ArmWait(uint64_t seen) noexcept
    {
        DefaultRingChannel::DrainNotify(channel_.NotifyReadFd());
        return channel_.PrepareWait(seen);
    }
    // 对端是否已经退出：握手 socket 读到 EOF 表示对端关闭，读到数据属于协议违规。
    // 只在 socket 报告就绪时探测，并消费掉该就绪状态，避免 busy 轮询时反复系统调用。
    [[nodiscard]]
    ErrorCode CheckPeer() noexcept
    {
        if (!socket_channel_.ReadReady())
            return ErrorCode::kOk;
        socket_channel_.ClearReady();
        char byte;
        const auto n = ::recv(socket_.Get(), &byte, 1, MSG_DONTWAIT | MSG_PEEK);
        if (n == 0)
        {
            Close(ErrorCode::kPeerClosed);
            return ErrorCode::kPeerClosed;
        }
        if (n > 0)
        {
            Close(ErrorCode::kProtocol);
            return ErrorCode::kProtocol;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        {
            const auto ec = ErrnoToErrorCode(errno);
            Close(ec);
            return ec;
        }
        return ErrorCode::kOk;
    }
    // 一次批量写入：逐帧编码，空间不足时撤销当前帧并发布已完成的完整前缀。
    template <class Codec, class Message>
    [[nodiscard]]
    ErrorCode Publish(Codec& codec, const Message* messages, std::size_t count, std::size_t* committed) noexcept
    {
        if (!count)
            return ErrorCode::kOk;
        if (!established_ || closed_)
            return closed_ ? terminal_ : ErrorCode::kNotInitialized;
        auto batch       = Access::StartWrite(channel_);
        ErrorCode result = ErrorCode::kOk;
        std::size_t done = 0;
        while (done < count)
        {
            const auto& message = messages[done];
            const auto length   = codec.EncodedSize(message);
            if (length > DefaultRingChannel::kMaxWriteSize - sizeof(MsgHeader))
            {
                result = ErrorCode::kInvalidArgument;
                break;
            }
            const auto size = static_cast<uint32_t>(sizeof(MsgHeader) + length);
            if (batch.FreeBytes() < size)
            {
                result = ErrorCode::kWouldBlock;
                break;
            }
            const auto pending = batch.PendingBytes();
            const auto writes  = batch.Count();
            const MsgHeader header{static_cast<uint32_t>(length), sequence_ + static_cast<uint32_t>(done)};
            auto* direct = batch.Reserve(size);
            if (direct)
            {
                std::memcpy(direct, &header, sizeof(header));
                result = codec.Encode(message, {direct + sizeof(header), length});
                if (result == ErrorCode::kOk)
                    batch.CommitReserve(size);
            }
            else
            {
                // 普通映射只有跨环尾的帧需要暂存；镜像映射总是走 Reserve。
                result = Reserve(write_buffer_, write_buffer_size_, length);
                if (result == ErrorCode::kOk)
                    result = codec.Encode(message, {write_buffer_, length});
                if (result == ErrorCode::kOk &&
                    (batch.TryWrite(&header, sizeof(header)) != 0 ||
                     (length && batch.TryWrite(write_buffer_, static_cast<uint32_t>(length)) != 0)))
                    result = ErrorCode::kWouldBlock;
            }
            if (result == ErrorCode::kOk)
            {
                ++done;
                continue;
            }
            // 保留前面完整的帧，只丢弃当前这一帧。
            batch.RewindTo(pending, writes);
            break;
        }
        if (committed)
            *committed = done;
        if (!done)
        {
            batch.Cancel();
            return result;
        }
        batch.Flush();
        sequence_ += static_cast<uint32_t>(done);
        const auto notified = Access::Notify(channel_);
        if (notified != ErrorCode::kOk)
            Close(notified);
        return notified != ErrorCode::kOk ? notified : result;
    }
    static ErrorCode Reserve(char*& buffer, std::size_t& capacity, std::size_t length) noexcept
    {
        if (capacity >= length)
            return ErrorCode::kOk;
        auto* memory = new (std::nothrow) char[length];
        if (!memory)
            return ErrorCode::kNoMemory;
        delete[] buffer;
        buffer   = memory;
        capacity = length;
        return ErrorCode::kOk;
    }

    DefaultRingChannel channel_;
    UniqueFd socket_;
    UniqueFd timeout_;
    Channel socket_channel_;
    Channel notify_channel_;
    Channel timeout_channel_;
    detail::FdExchange exchange_;
    char* fallback_                = nullptr;
    std::size_t fallback_size_     = 0;
    char* write_buffer_            = nullptr;
    std::size_t write_buffer_size_ = 0;
    uint32_t sequence_             = 0;
    ErrorCode terminal_            = ErrorCode::kNotInitialized;
    ChannelRole side_              = ChannelRole::kClient;
    unsigned stage_                = 0;
    bool closed_                   = true;
    bool established_              = false;
    bool handshaking_              = false;
    bool local_prepared_           = false;
    bool socket_connect_pending_   = false;
    bool busy_polling_             = false;
    Reactor* reactor_              = nullptr;
};
}  // namespace shm
#endif  // SHM_IPC_CONNECTION_HPP_
