/**
 * @file ring_channel.hpp
 * @brief 双向共享内存环形通道（C++17）
 *
 * 封装一对字节流环形缓冲区（一写一读），并包含 memfd 创建、
 * 通知 eventfd 创建及 fd 交换握手逻辑。
 *
 * 通知机制：每个方向使用一个非阻塞 eventfd。读方保留本地 fd，并通过
 * SCM_RIGHTS 将其传给对端；写方发布数据后按 reader_wait 状态写入计数唤醒读方。
 * 两端必须保持共享 eventfd 的 O_NONBLOCK 属性，不得修改其阻塞模式。
 */

#ifndef SHM_IPC_RING_CHANNEL_HPP_
#define SHM_IPC_RING_CHANNEL_HPP_

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <cerrno>

#include "common.hpp"
#include "detail/fd_exchange.hpp"
#include "error.hpp"
#include "ringbuf.hpp"

namespace shm {

enum class ChannelRole
{
    kClient,  ///< 客户端：先建环发送
    kServer,  ///< 服务端：先接收
};

template <std::size_t Capacity>
class RingChannel;

// ---------------------------------------------------------------------------
// detail — RingChannel 的内部实现组件
// ---------------------------------------------------------------------------

namespace detail {

template <std::size_t Capacity>
struct ChannelAccess;

/**
 * @brief RAII 通道级批量写入器
 * @tparam Capacity 通道环形缓冲区容量
 */
template <std::size_t Capacity>
class ChannelBatchWriter
{
 public:
    ChannelBatchWriter() = default;
    ChannelBatchWriter(typename RingBuf<Capacity>::BatchWriter&& bw, const RingChannel<Capacity>* ch)
        : batch_(std::move(bw)), channel_(ch)
    {}

    ~ChannelBatchWriter()
    {
        Flush();
    }

    ChannelBatchWriter(ChannelBatchWriter&& o) noexcept : batch_(std::move(o.batch_)), channel_(o.channel_)
    {
        o.channel_ = nullptr;
    }

    ChannelBatchWriter& operator=(ChannelBatchWriter&& o) noexcept
    {
        if (this != &o)
        {
            batch_.Cancel();
            batch_     = std::move(o.batch_);
            channel_   = o.channel_;
            o.channel_ = nullptr;
        }
        return *this;
    }

    ChannelBatchWriter(const ChannelBatchWriter&)            = delete;
    ChannelBatchWriter& operator=(const ChannelBatchWriter&) = delete;

    int TryWrite(const void* data, uint32_t len)
    {
        return batch_.TryWrite(data, len);
    }

    /**
     * @brief 发布所有累积写入并通知对端
     */
    int Flush()
    {
        const int n = batch_.Flush();
        if (n > 0 && channel_)
            channel_->NotifyPeer();
        return n;
    }

    /** @brief 自上次 Flush 以来已成功 TryWrite 的次数 */
    [[nodiscard]]
    int Count() const noexcept
    {
        return batch_.Count();
    }

    /** @brief 自上次 Flush 以来已写入但尚未发布的字节数 */
    [[nodiscard]]
    uint64_t PendingBytes() const noexcept
    {
        return batch_.PendingBytes();
    }

    /** @brief 丢弃自上次 Flush 以来的所有未发布写入（析构时不再发布） */
    void Cancel() noexcept
    {
        batch_.Cancel();
    }

    /** @brief 回滚到之前的 PendingBytes/Count 状态（撤销最近一次帧写入） */
    void RewindTo(uint64_t pending, int count) noexcept
    {
        batch_.RewindTo(pending, count);
    }

    [[nodiscard]]
    uint64_t FreeBytes() const noexcept
    {
        return batch_.FreeBytes();
    }

    char* Reserve(uint32_t len)
    {
        return batch_.Reserve(len);
    }

    void CommitReserve(uint32_t len)
    {
        batch_.CommitReserve(len);
    }

 private:
    typename RingBuf<Capacity>::BatchWriter batch_;
    const RingChannel<Capacity>* channel_ = nullptr;
};

}  // namespace detail

/**
 * @brief 双向共享内存环形通道
 */
template <std::size_t Capacity = 8 * 1024 * 1024>
class RingChannel
{
    friend struct detail::ChannelAccess<Capacity>;

 public:
    using Ring               = RingBuf<Capacity>;
    using ChannelBatchWriter = detail::ChannelBatchWriter<Capacity>;

    RingChannel()                              = default;
    RingChannel(RingChannel&&)                 = default;
    RingChannel& operator=(RingChannel&&)      = default;
    RingChannel(const RingChannel&)            = delete;
    RingChannel& operator=(const RingChannel&) = delete;

    /**
     * @brief 创建双向环形通道（客户端/服务端统一入口）
     */
    [[nodiscard]]
    static ErrorCode CreateRingChannel(int socket_fd, ChannelRole role, RingChannel* out, int* sys_errno = nullptr,
                                       const detail::IoDeadline* shared_deadline = nullptr) noexcept
    {
        if (!out || socket_fd < 0)
            return ErrorCode::kInvalidArgument;

        RingChannel ch;
        const detail::IoDeadline local_deadline{5000};
        const detail::IoDeadline& deadline = shared_deadline ? *shared_deadline : local_deadline;

        ErrorCode ec = ErrorCode::kOk;
        if (role == ChannelRole::kClient)
        {
            ec = ch.CreateWriteRing("cpeer", sys_errno);
            if (ec != ErrorCode::kOk)
                return ec;
            ec = ch.CreateNotifyEventfd(sys_errno);
            if (ec != ErrorCode::kOk)
                return ec;
            ec = ch.SendLocalFds(socket_fd, sys_errno, &deadline);
            if (ec != ErrorCode::kOk)
                return ec;
            ec = ch.RecvPeerFds(socket_fd, sys_errno, &deadline);
            if (ec != ErrorCode::kOk)
                return ec;
        }
        else
        {
            ec = ch.RecvPeerFds(socket_fd, sys_errno, &deadline);
            if (ec != ErrorCode::kOk)
                return ec;
            ec = ch.CreateWriteRing("speer", sys_errno);
            if (ec != ErrorCode::kOk)
                return ec;
            ec = ch.CreateNotifyEventfd(sys_errno);
            if (ec != ErrorCode::kOk)
                return ec;
            ec = ch.SendLocalFds(socket_fd, sys_errno, &deadline);
            if (ec != ErrorCode::kOk)
                return ec;
        }

        *out = std::move(ch);
        return ErrorCode::kOk;
    }

    /**
     * @brief 尝试写入字节数据
     */
    int TryWrite(const void* data, uint32_t len)
    {
        if (!write_region_)
            return -1;
        if (write_region_.Mirrored())
            return Ring::TryWriteContig(write_region_.Get(), data, len);
        return Ring::TryWrite(write_region_.Get(), data, len);
    }

    /**
     * @brief 读取最多 max_len 字节
     */
    uint32_t TryRead(void* data, uint32_t max_len)
    {
        if (!read_region_)
            return 0;
        if (read_region_.Mirrored())
            return Ring::TryReadContig(read_region_.Get(), data, max_len);
        return Ring::TryRead(read_region_.Get(), data, max_len);
    }

    /**
     * @brief 精确读取 len 字节，数据不足时不消费任何字节
     */
    int ReadExact(void* data, uint32_t len)
    {
        if (!read_region_)
            return -1;
        if (read_region_.Mirrored())
            return Ring::ReadExactContig(read_region_.Get(), data, len);
        return Ring::ReadExact(read_region_.Get(), data, len);
    }

    /**
     * @brief 两段式零拷贝 Peek
     * @param seg1     输出：第一段数据指针
     * @param seg1_len 输出：第一段长度
     * @param seg2     输出：第二段数据指针（回绕部分）
     * @param seg2_len 输出：第二段长度
     * @return 0 有数据，-1 缓冲区为空，-2 控制头位置损坏
     */
    int Peek(const void** seg1, uint32_t* seg1_len, const void** seg2, uint32_t* seg2_len)
    {
        if (!read_region_)
            return -1;
        if (read_region_.Mirrored())
        {
            if (!seg1 || !seg1_len || !seg2 || !seg2_len)
                return -1;
            const int rc = Ring::PeekContig(read_region_.Get(), seg1, seg1_len);
            *seg2        = nullptr;
            *seg2_len    = 0;
            return rc;
        }
        return Ring::Peek(read_region_.Get(), seg1, seg1_len, seg2, seg2_len);
    }

    /**
     * @brief 提交读取，推进 read_pos
     */
    void CommitRead(uint32_t len)
    {
        if (!read_region_)
            return;
        Ring::CommitRead(read_region_.Get(), len);
    }

    /**
     * @brief 创建通道级批量写入器
     */
    [[nodiscard]]
    ErrorCode StartBatch(ChannelBatchWriter* out) noexcept
    {
        if (!out)
            return ErrorCode::kInvalidArgument;
        if (!write_region_)
            return ErrorCode::kNotInitialized;
        *out = ChannelBatchWriter(typename Ring::BatchWriter(write_region_.Get(), write_region_.Mirrored()), this);
        return ErrorCode::kOk;
    }

    /** @brief 返回读环中可读字节数（通道未初始化时为 0） */
    [[nodiscard]]
    uint64_t Readable() const
    {
        return read_region_ ? Ring::Available(read_region_.Get()) : 0;
    }

    /** @brief 返回写环中剩余可写字节数（通道未初始化时为 0） */
    [[nodiscard]]
    uint64_t WritableBytes() const
    {
        return write_region_ ? Ring::FreeSpace(write_region_.Get()) : 0;
    }

    /**
     * @brief 返回用于轮询（POLLIN）的通知 eventfd，对端写入时触发
     * @return 通知 eventfd 文件描述符
     */
    [[nodiscard]]
    int NotifyReadFd() const noexcept
    {
        return notify_read_fd_.Get();
    }

    /**
     * @brief 通知对端：我们已向写环写入新数据
     *
     * 必须在数据发布（write_pos 已 store）之后调用。对端若启用了按需通知
     * （调用过 PrepareWait），仅在其即将睡眠时才写通知 eventfd；处理中的读方
     * 无需唤醒，省掉一次 syscall。对端未启用时每次都写（与旧行为一致）。
     */
    void NotifyPeer() const
    {
        if (!notify_write_fd_)
            return;
        if (write_region_ && !Ring::ShouldNotify(write_region_.Get()))
            return;
        uint64_t v = 1;
        ssize_t r  = 0;
        do
        {
            r = ::write(notify_write_fd_.Get(), &v, sizeof(v));
        } while (r < 0 && errno == EINTR);
    }

    /**
     * @brief 读方：睡眠（回到 poll / 阻塞等待）前调用，声明需要被唤醒
     */
    [[nodiscard]]
    bool PrepareWait(uint64_t seen_write)
    {
        if (!read_region_)
            return true;
        return Ring::ArmReaderWait(read_region_.Get(), seen_write);
    }

    void SetReaderPolling()
    {
        if (read_region_)
            Ring::SetReaderPolling(read_region_.Get());
    }

    /** @brief 读环当前 write_pos（通道未初始化时为 0） */
    [[nodiscard]]
    uint64_t WritePos() const
    {
        return read_region_ ? Ring::WritePos(read_region_.Get()) : 0;
    }

    /** @brief 读环当前 read_pos（通道未初始化时为 0） */
    [[nodiscard]]
    uint64_t ReadPos() const
    {
        return read_region_ ? Ring::ReadPos(read_region_.Get()) : 0;
    }

    /**
     * @brief 非阻塞读取合并通知计数（在通知回调中调用）
     */
    static uint64_t DrainNotify(int fd)
    {
        uint64_t value = 0;
        ssize_t n;
        do
        {
            n = ::read(fd, &value, sizeof(value));
        } while (n < 0 && errno == EINTR);
        return n == sizeof(value) ? value : 0;
    }

    /// @brief 单次写入最大字节数
    static constexpr std::size_t kMaxWriteSize = Ring::kMaxWriteSize;

    /// @brief 读环数据区是否启用镜像映射（Peek 永远单段）
    [[nodiscard]]
    bool ReadMirrored() const noexcept
    {
        return read_region_.Mirrored();
    }

 private:
    ErrorCode CreateNotifyEventfd(int* sys_errno) noexcept
    {
        return CreateEventfd(&notify_read_fd_, sys_errno);
    }

    /// @brief 创建写环：memfd + mmap + 清零初始化
    ErrorCode CreateWriteRing(const char* name, int* sys_errno = nullptr) noexcept
    {
        ErrorCode ec = CreateMemfd(name, Ring::kShmSize, &write_memfd_, sys_errno);
        if (ec != ErrorCode::kOk)
            return ec;
        ec = write_region_.MapMirrored(write_memfd_.Get(), Ring::kShmSize, kRingDataOffset, Ring::kCapacity,
                                       PROT_READ | PROT_WRITE, MAP_SHARED, sys_errno);
        if (ec != ErrorCode::kOk)
        {
            ec = write_region_.Map(write_memfd_.Get(), Ring::kShmSize, PROT_READ | PROT_WRITE, MAP_SHARED, sys_errno);
            if (ec != ErrorCode::kOk)
                return ec;
        }
        Ring::Init(write_region_.Get());
        return ErrorCode::kOk;
    }

    /// @brief 发送本端 fd：写环 memfd + "唤醒自身"的通知 eventfd
    ErrorCode SendLocalFds(int socket_fd, int* sys_errno, const detail::IoDeadline* deadline) const noexcept
    {
        detail::FdExchange exchange;
        auto ec = exchange.Send(socket_fd, write_memfd_.Get(), FdTag::kMemfd, sys_errno, deadline);
        if (ec != ErrorCode::kOk)
            return ec;
        exchange.Reset();
        ec = exchange.Send(socket_fd, notify_read_fd_.Get(), FdTag::kEventfd, sys_errno, deadline);
        return ec;
    }

    /// @brief 接收对端 fd：读环 memfd（mmap 挂载）+ "唤醒对端"的通知 eventfd
    ErrorCode RecvPeerFds(int socket_fd, int* sys_errno, const detail::IoDeadline* deadline) noexcept
    {
        detail::FdExchange exchange;
        auto ec = exchange.Receive(socket_fd, FdTag::kMemfd, &read_memfd_, sys_errno, deadline);
        if (ec != ErrorCode::kOk)
        {
            return ec;
        }
        ec = MapPeerRing(sys_errno);
        if (ec != ErrorCode::kOk)
            return ec;
        exchange.Reset();
        ec = exchange.Receive(socket_fd, FdTag::kEventfd, &notify_write_fd_, sys_errno, deadline);
        if (ec != ErrorCode::kOk)
            return ec;
        return ValidateNotifyEventfd(notify_write_fd_.Get(), sys_errno);
    }

    ErrorCode MapPeerRing(int* sys_errno) noexcept
    {
        const int seals    = ::fcntl(read_memfd_.Get(), F_GET_SEALS);
        const int required = F_SEAL_SHRINK | F_SEAL_GROW;
        if (seals < 0 || (seals & required) != required)
        {
            return ErrorCode::kProtocol;
        }

        // 必须先校验对端 memfd 尺寸再 mmap/访问：
        // 两端 Capacity 不一致或对端发送 0 字节/被截断的 memfd 时，
        // 按本地 Ring::kShmSize 映射并在环尾读写会越过文件尾（SIGBUS）
        // 或越过本地映射（SIGSEGV）。
        struct stat st{};
        if (::fstat(read_memfd_.Get(), &st) != 0)
        {
            if (sys_errno)
            {
                *sys_errno = errno;
            }
            return ErrnoToErrorCode(errno);
        }
        if (!S_ISREG(st.st_mode) || st.st_size != static_cast<off_t>(Ring::kShmSize))
        {
            return ErrorCode::kSizeMismatch;
        }

        auto ec = read_region_.MapMirrored(read_memfd_.Get(), Ring::kShmSize, kRingDataOffset, Ring::kCapacity,
                                           PROT_READ | PROT_WRITE, MAP_SHARED, sys_errno);
        if (ec != ErrorCode::kOk)
        {
            ec = read_region_.Map(read_memfd_.Get(), Ring::kShmSize, PROT_READ | PROT_WRITE, MAP_SHARED, sys_errno);
            if (ec != ErrorCode::kOk)
            {
                return ec;
            }
        }
        return ErrorCode::kOk;
    }

    UniqueFd write_memfd_;     ///< 写环对应的 memfd
    MmapRegion write_region_;  ///< 写环的 mmap 映射区域
    UniqueFd read_memfd_;      ///< 读环对应的 memfd
    MmapRegion read_region_;   ///< 读环的 mmap 映射区域
    UniqueFd notify_write_fd_;  ///< 写入此通知 eventfd 以唤醒对端
    UniqueFd notify_read_fd_;   ///< 对端写入此通知 eventfd 以唤醒自身
};

using DefaultRingChannel = RingChannel<>;

}  // namespace shm

#endif  // SHM_IPC_RING_CHANNEL_HPP_
