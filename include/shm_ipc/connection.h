/**
 * @file connection.h
 * @brief 一条已握手的双向通道（readiness 模型，无回调）
 *
 * 握手由 Reactor 驱动：Connect 发起非阻塞连接并交换 SCM_RIGHTS，之后每次
 * socket 就绪时推进一次，HandshakeDone() 为 true 即可收发。
 *
 * 收发都是非阻塞的：环空或环满返回 kWouldBlock，由调用方决定是重试还是
 * 等待 Reactor。数据面沿用批量收割与批量发布，快路径不产生系统调用。
 */

#ifndef SHM_IPC_CONNECTION_H_
#define SHM_IPC_CONNECTION_H_

#include <sys/timerfd.h>

#include <chrono>
#include <cstring>

#include "buffer.h"
#include "codec.h"
#include "common.h"
#include "detail/channel_access.h"
#include "detail/fd_exchange.h"
#include "detail/non_copyable.h"
#include "endpoint.h"
#include "error.h"
#include "message_codec.h"
#include "message_header.h"
#include "reactor.h"
#include "ring_channel.h"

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
    Connection(Connection&& other) noexcept;
    Connection& operator=(Connection&& other) noexcept;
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
    ErrorCode Connect(const Endpoint& remote, ConnectionOptions options = {}) noexcept;

    /// @brief 注册到 Reactor：握手期间监听 socket 与超时，建立后监听通知与 socket
    void Attach(Reactor& reactor) noexcept;
    /// @brief 从 Reactor 注销；未注册时无效果
    void Detach() noexcept;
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
    [[nodiscard]] [[nodiscard]]
    ErrorCode Progress() noexcept;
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
        // 因装满调用方数组而退出时不会经过上面的 ArmWait 分支，reader_wait 会停在
        // kReaderAwake；此时若环已被取空、调用方直接去 poll，写方后续发布会因为
        // "读方醒着"而不写 eventfd，唤醒就永久丢失了。所以这里补一次复查：环确实
        // 空了才声明等待，还有数据则什么都不做（调用方处理完还会再来）。
        if (delivered == max && !busy_polling_)
        {
            const uint64_t seen        = channel_.WritePos();
            const void* first          = nullptr;
            const void* second         = nullptr;
            uint32_t first_size = 0, second_size = 0;
            if (channel_.Peek(&first, &first_size, &second, &second_size))
                (void)ArmWait(seen);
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
    /// @brief 零拷贝发送：在写环里预留一帧的空间，调用方直接写入 payload
    ///
    /// 与 CommitSend 配对使用。帧头在预留时写入，payload 区由调用方填充，
    /// 在 CommitSend 之前整帧对对端不可见。预留期间其他发送接口返回
    /// kWouldBlock——写位置已被本次预留占用。
    ///
    /// 省掉的是"调用方缓冲区 → 环"那一次 memcpy，适合消息体较大、或序列化
    /// 本身就能直接写进目标地址的场景（例如 protobuf 的 SerializeToArray）。
    /// 1 KiB 左右的小消息收益有限（拷贝只占每条消息成本的 5–10%）。
    ///
    /// @param payload_len payload 字节数（不含 8 字节帧头）
    /// @param out         输出：可直接写入的环内连续空间
    /// @return kOk 成功；kWouldBlock 环空间不足、已有未提交的预留，或非镜像
    ///         映射下该帧跨越环尾无法连续预留
    [[nodiscard]]
    ErrorCode ReserveSend(std::size_t payload_len, MutableBuffer* out) noexcept
    {
        if (out)
            *out = {};
        if (!out || !payload_len || payload_len > kMaxPayloadSize)
            return ErrorCode::kInvalidArgument;
        if (!established_ || closed_)
            return closed_ ? terminal_ : ErrorCode::kNotInitialized;
        if (send_reserved_)
            return ErrorCode::kWouldBlock;
        const auto size = static_cast<uint32_t>(sizeof(MsgHeader) + payload_len);
        auto* direct    = send_batch_.Reserve(size);
        if (!direct)
        {
            // 环空间不足，或非镜像映射下跨环尾没有连续空间：调用方可改用 TrySend。
            return ErrorCode::kWouldBlock;
        }
        const MsgHeader header{static_cast<uint32_t>(payload_len), sequence_};
        std::memcpy(direct, &header, sizeof(header));
        reserved_size_ = size;
        send_reserved_ = true;
        *out           = MutableBuffer{direct + sizeof(MsgHeader), payload_len};
        return ErrorCode::kOk;
    }
    /// @brief 提交 ReserveSend 的预留，发布 write_pos 并写通知 eventfd
    [[nodiscard]]
    ErrorCode CommitSend() noexcept
    {
        const auto ec = CommitSendDeferred();
        if (ec != ErrorCode::kOk)
            return ec;
        return NotifyPeer();
    }
    /// @brief 提交 ReserveSend 的预留但不发布：write_pos 留到 NotifyPeer() 统一发布
    ///
    /// 逐帧 CommitSendDeferred() 只推进写位置；整批写完后调用一次 NotifyPeer()，
    /// 用单次 write_pos release store 发布整批，再写一次通知 eventfd。
    /// 调用 NotifyPeer() 之前，已提交的帧对对端不可见。
    [[nodiscard]]
    ErrorCode CommitSendDeferred() noexcept
    {
        if (!send_reserved_)
            return ErrorCode::kInvalidArgument;
        send_batch_.CommitReserve(reserved_size_);
        send_reserved_ = false;
        ++sequence_;
        return ErrorCode::kOk;
    }
    /// @brief 唤醒对端：一次发布多帧后调用一次（配合 CommitSendDeferred()）
    ///
    /// 逐帧 CommitSendDeferred() 只推进写位置，不发布 write_pos；整批写完后调用
    /// 本函数，先把累积的写位置一次性发布（单次 release store），再写一次通知
    /// eventfd。对端醒着时仍按 reader_wait 状态跳过，不会多写。
    [[nodiscard]]
    ErrorCode NotifyPeer() noexcept
    {
        // 有未提交的预留时不能 Flush：Flush() 会清掉 reserved_，导致后续 CommitSend
        // 的 CommitReserve 静默失效。此时已提交的帧留到 CommitSend()/CancelSend()
        // 再统一发布。
        if (!send_reserved_)
            send_batch_.Flush();  // 发布 CommitSendDeferred() 累积的帧；无待发布写入时为空操作
        const auto notified = Access::Notify(channel_);
        if (notified != ErrorCode::kOk)
            Close(notified);
        return notified;
    }
    /// @brief 放弃当前预留；未预留时无效果
    ///
    /// 此前 CommitSendDeferred() 已提交的帧会先被发布，不会因本次取消而丢失。
    void CancelSend() noexcept
    {
        if (!send_reserved_)
            return;
        send_batch_.Flush();  // 先发布已提交的帧，避免 Cancel() 以 w_start_ 为边界一并回滚
        send_reserved_ = false;
        send_batch_.Cancel();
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
    void Close(ErrorCode ec) noexcept;
    // 把当前有意义的 channel 注册到 Reactor。
    void RegisterChannels() noexcept;
    [[nodiscard]]
    ErrorCode BeginHandshake(UniqueFd fd, ChannelRole role, std::chrono::milliseconds budget,
                             bool connect_pending = false) noexcept;
    void ProgressHandshake() noexcept;

    using Access = detail::ChannelAccess<SHM_IPC_RING_CAPACITY>;
    using Writer = typename Access::Writer;

    /// @brief 单条消息的最大长度（不含帧头）
    static constexpr uint32_t kMaxMessageSize = SHM_IPC_RING_CAPACITY - sizeof(MsgHeader);
    /// @brief ReserveSend 可预留的最大 payload 长度（受环的单次写入上限约束）
    static constexpr std::size_t kMaxPayloadSize = DefaultRingChannel::kMaxWriteSize - sizeof(MsgHeader);

    // 把当前有意义的 channel 注册到 Reactor。
    [[nodiscard]]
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
        if (send_reserved_)
            return ErrorCode::kWouldBlock;  // 写位置已被 ReserveSend 占用
        // 先发布此前 CommitSendDeferred() 累积的帧：下面的 Cancel()/RewindTo() 以
        // w_start_ 为回滚边界，若不先 Flush，失败路径会把已提交的零拷贝帧一并丢弃。
        send_batch_.Flush();
        // 写入器随连接长期持有：读位置快照跨批发复用，不必每条消息都重读对端缓存行。
        auto& batch      = send_batch_;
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
    Writer send_batch_;               ///< 写侧批量写入器，握手完成后绑定、随连接长期持有
    uint32_t reserved_size_ = 0;      ///< 当前预留的整帧长度（含帧头）
    bool send_reserved_     = false;  ///< 是否有未提交的预留
};
}  // namespace shm
#endif  // SHM_IPC_CONNECTION_H_
