/**
 * @file ringbuf.h
 * @brief 字节级无锁 SPSC 环形缓冲区（C++17）
 *
 * 纯字节流环形缓冲区，无消息帧头、无哨兵、无对齐填充。
 * 消息边界由上层（codec.h）管理。
 *
 * 内存布局：
 * @code
 * ┌──────────────────────────────────────────────┐
 * │ RingHeader（控制区，缓存行对齐填充）          │
 * ├──────────────────────────────────────────────┤
 * │ [byte][byte][byte] ...                       │
 * │         （连续字节环）                        │
 * └──────────────────────────────────────────────┘
 * @endcode
 *
 * 回绕处理：写入数据跨越环尾时自动拆分为两段 memcpy（尾部 + 头部），
 * 读取同理。无需哨兵标记。
 */

#ifndef SHM_IPC_RINGBUF_H_
#define SHM_IPC_RINGBUF_H_

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <new>

namespace shm {

inline constexpr uint32_t kReaderAwake        = 0;
inline constexpr uint32_t kReaderWaiting      = 1;
inline constexpr uint32_t kReaderNotifyAlways = 2;
inline constexpr uint32_t kReaderPolling      = 3;  ///< 读方忙轮询，永不睡眠

struct alignas(64) RingHeader
{
    std::atomic<uint64_t> write_pos;
    char pad1[64 - sizeof(std::atomic<uint64_t>)];
    std::atomic<uint64_t> read_pos;
    char pad2[64 - sizeof(std::atomic<uint64_t>)];
    std::atomic<uint32_t> reader_wait;
    char pad3[64 - sizeof(std::atomic<uint32_t>)];
};

static_assert(sizeof(RingHeader) == 192, "RingHeader must be 192 bytes (3 cache lines)");
static_assert(alignof(RingHeader) == 64, "RingHeader must be aligned to 64 bytes");
static_assert(std::atomic<uint32_t>::is_always_lock_free, "lock-free atomics are required for cross-process shm");

/// @brief 数据区起始偏移（页对齐，供 RingChannel 建立数据区镜像映射）
inline constexpr std::size_t kRingDataOffset = 4096;
static_assert(kRingDataOffset >= sizeof(RingHeader), "data offset must leave room for RingHeader");

// ---------------------------------------------------------------------------
// detail — RingBuf 的内部实现组件
// ---------------------------------------------------------------------------

namespace detail {

inline RingHeader* RingHdr(void* shm)
{
    return static_cast<RingHeader*>(shm);
}
inline const RingHeader* RingHdr(const void* shm)
{
    return static_cast<const RingHeader*>(shm);
}
inline char* RingData(void* shm)
{
    return static_cast<char*>(shm) + kRingDataOffset;
}
inline const char* RingData(const void* shm)
{
    return static_cast<const char*>(shm) + kRingDataOffset;
}
template <std::size_t Capacity>
constexpr std::size_t RingPhys(uint64_t pos)
{
    return static_cast<std::size_t>(pos & (Capacity - 1));
}

/**
 * @brief 从环形缓冲区拷贝数据到线性缓冲区（处理回绕）
 */
template <std::size_t Capacity>
void RingCopyOut(const char* base, std::size_t phys_r, void* dst, uint32_t len)
{
    const std::size_t contig = Capacity - phys_r;
    auto* d                  = static_cast<char*>(dst);
    if (len <= contig)
    {
        std::memcpy(d, base + phys_r, len);
    }
    else
    {
        std::memcpy(d, base + phys_r, contig);
        std::memcpy(d + contig, base, len - contig);
    }
}

/**
 * @brief RAII 批量写入器，减少原子操作次数
 * @tparam Capacity 环形缓冲区容量（字节），必须为 2 的幂
 */
template <std::size_t Capacity>
class BatchWriter
{
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of 2");
    static_assert(Capacity >= 1024, "Capacity must be at least 1024 bytes");

 public:
    static constexpr std::size_t kMaxWriteSize = Capacity / 2;
    BatchWriter()                              = default;
    explicit BatchWriter(void* shm, bool mirrored = false)
        : hdr_(RingHdr(shm)),
          base_(RingData(shm)),
          mirrored_(mirrored),
          w_(hdr_->write_pos.load(std::memory_order_relaxed)),
          r_(hdr_->read_pos.load(std::memory_order_acquire)),
          w_start_(w_)
    {}

    ~BatchWriter()
    {
        Flush();
    }
    BatchWriter(BatchWriter&& o) noexcept
        : hdr_(o.hdr_),
          base_(o.base_),
          mirrored_(o.mirrored_),
          w_(o.w_),
          r_(o.r_),
          w_start_(o.w_start_),
          count_(o.count_),
          reserved_(o.reserved_),
          reserved_len_(o.reserved_len_)
    {
        o.hdr_  = nullptr;
        o.base_ = nullptr;
        o.w_ = o.r_ = o.w_start_ = 0;
        o.count_                 = 0;
        o.reserved_              = nullptr;
        o.reserved_len_          = 0;
    }

    BatchWriter& operator=(BatchWriter&& o) noexcept
    {
        if (this != &o)
        {
            Cancel();
            hdr_          = o.hdr_;
            base_         = o.base_;
            mirrored_     = o.mirrored_;
            w_            = o.w_;
            r_            = o.r_;
            w_start_      = o.w_start_;
            count_        = o.count_;
            reserved_     = o.reserved_;
            reserved_len_ = o.reserved_len_;

            o.hdr_  = nullptr;
            o.base_ = nullptr;
            o.w_ = o.r_ = o.w_start_ = 0;
            o.count_                 = 0;
            o.reserved_              = nullptr;
            o.reserved_len_          = 0;
        }
        return *this;
    }
    BatchWriter(const BatchWriter&)            = delete;
    BatchWriter& operator=(const BatchWriter&) = delete;

    /**
     * @brief 尝试写入一段数据到批量缓冲区（不触发原子 store）
     */
    int TryWrite(const void* data, uint32_t len)
    {
        if (!hdr_ || !base_)
            return -1;
        if (len == 0 || len > kMaxWriteSize)
            return -1;
        if (data == nullptr)
            return -1;

        RefreshReadPos();
        if (w_ - r_ > Capacity || len > Capacity - (w_ - r_))
        {
            return -1;
        }

        const std::size_t phys_w = RingPhys<Capacity>(w_);
        const std::size_t tail   = Capacity - phys_w;

        auto* src = static_cast<const char*>(data);
        if (mirrored_ || len <= tail)
        {
            // 镜像映射下数据区连续两圈，跨尾也可单次 memcpy
            std::memcpy(base_ + phys_w, src, len);
        }
        else
        {
            std::memcpy(base_ + phys_w, src, tail);
            std::memcpy(base_, src + tail, len - tail);
        }

        w_ += len;
        ++count_;
        reserved_     = nullptr;
        reserved_len_ = 0;
        return 0;
    }

    /**
     * @brief 将累积的写入发布到共享内存（一次 release store）
     * @return 自上次 Flush 以来的 TryWrite 成功调用次数
     */
    int Flush()
    {
        if (!hdr_)
            return 0;
        const int n = count_;
        if (w_ != w_start_)
        {
            hdr_->write_pos.store(w_, std::memory_order_release);
            w_start_ = w_;
        }
        count_        = 0;
        reserved_     = nullptr;
        reserved_len_ = 0;
        return n;
    }

    /** @brief 自上次 Flush 以来已成功 TryWrite 的次数 */
    [[nodiscard]]
    int Count() const noexcept
    {
        return count_;
    }

    /** @brief 自上次 Flush 以来已写入但尚未发布的字节数 */
    [[nodiscard]]
    uint64_t PendingBytes() const noexcept
    {
        return w_ - w_start_;
    }

    /**
     * @brief 丢弃自上次 Flush 以来的所有未发布写入
     *
     * 未发布的数据对对端不可见（write_pos 未推进），丢弃是安全的。
     */
    void Cancel() noexcept
    {
        w_            = w_start_;
        count_        = 0;
        reserved_     = nullptr;
        reserved_len_ = 0;
    }

    /**
     * @brief 回滚到之前的 PendingBytes/Count 状态（撤销最近一次帧写入）
     */
    void RewindTo(uint64_t pending, int count) noexcept
    {
        if (!hdr_)
            return;
        assert(pending <= PendingBytes());
        if (pending > PendingBytes())
            pending = PendingBytes();
        w_            = w_start_ + pending;
        count_        = (count < 0) ? 0 : count;
        reserved_     = nullptr;
        reserved_len_ = 0;
    }

    /** @brief 当前可写入的剩余字节数（环看似过半时才重新读取对端读位置） */
    [[nodiscard]]
    uint64_t FreeBytes() noexcept
    {
        RefreshReadPos();
        const uint64_t used = w_ - r_;
        return used <= Capacity ? Capacity - used : 0;
    }

    /**
     * @brief 预留 len 字节连续写入区域，返回直写指针
     */
    char* Reserve(uint32_t len)
    {
        if (!hdr_ || !base_)
            return nullptr;
        if (len == 0 || len > kMaxWriteSize)
            return nullptr;
        RefreshReadPos();
        if (w_ - r_ > Capacity || len > Capacity - (w_ - r_))
            return nullptr;
        const std::size_t phys_w = RingPhys<Capacity>(w_);
        const std::size_t tail   = Capacity - phys_w;
        if (!mirrored_ && len > tail)
            return nullptr;  // 非镜像映射跨环尾，调用者应回退
        reserved_     = base_ + phys_w;
        reserved_len_ = len;
        return reserved_;
    }

    /**
     * @brief 提交 Reserve 预留的写入
     */
    void CommitReserve(uint32_t len)
    {
        if (!hdr_ || !reserved_ || len != reserved_len_)
            return;
        w_ += len;
        ++count_;
        reserved_     = nullptr;
        reserved_len_ = 0;
    }

 private:
    // 对端只会推进 read_pos，旧快照算出的占用是安全上界；环未过半时任何合法写入
    // （≤ Capacity/2）必然放得下，写侧因此不必每条消息都重读对端刚写过的缓存行。
    void RefreshReadPos() noexcept
    {
        if (w_ - r_ > Capacity / 2)
            r_ = hdr_->read_pos.load(std::memory_order_acquire);
    }

    RingHeader* hdr_       = nullptr;  ///< 为空表示惰性写入器
    char* base_            = nullptr;  ///< 数据区起始指针
    bool mirrored_         = false;    ///< 数据区是否做了镜像映射（可单次跨尾拷贝）
    uint64_t w_            = 0;        ///< 本地追踪的写位置（不触发原子 store）
    uint64_t r_            = 0;        ///< 快照的读位置（整批只读一次 acquire）
    uint64_t w_start_      = 0;        ///< Flush 前的写位置，用于判断是否有新数据
    int count_             = 0;        ///< 自上次 Flush 以来已写入次数计数
    char* reserved_        = nullptr;  ///< 当前未提交的预留区起始指针
    uint32_t reserved_len_ = 0;        ///< 当前未提交的预留长度
};

}  // namespace detail

// ---------------------------------------------------------------------------
// RingBuf<Capacity>
// ---------------------------------------------------------------------------

/**
 * @brief 环容量的缺省值（字节）
 *
 * 构建时可用 -DSHM_IPC_RING_CAPACITY=<字节数> 覆盖，CMake 侧对应
 * SHM_IPC_RING_CAPACITY_KB。两端必须编译成同一个值：握手会校验对端 memfd
 * 尺寸，不一致直接返回 kSizeMismatch，不会带着错误的环容量通信。
 */
#ifndef SHM_IPC_RING_CAPACITY
#define SHM_IPC_RING_CAPACITY (4 * 1024 * 1024)
#endif

/**
 * @brief 无锁 SPSC 字节流环形缓冲区
 *
 * 所有操作均为静态方法，接受原始共享内存指针。
 * 环形缓冲区为纯 POD 内存布局，完全位于共享内存中——无虚表、无堆、无跨进程指针。
 *
 * write_pos / read_pos 为单调递增字节偏移。
 * 物理偏移 = pos & (Capacity - 1)（Capacity 必须为 2 的幂）。
 *
 * @tparam Capacity 环形缓冲区容量（字节），必须为 2 的幂，默认 4MB
 */
template <std::size_t Capacity = SHM_IPC_RING_CAPACITY>
class RingBuf
{
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of 2");
    static_assert(Capacity >= 1024, "Capacity must be at least 1024 bytes");
    static_assert(Capacity <= UINT32_MAX, "Capacity must fit in uint32_t (length fields are u32)");
    static_assert(std::atomic<uint64_t>::is_always_lock_free, "lock-free atomics are required for cross-process shm");

 public:
    static constexpr std::size_t kCapacity     = Capacity;
    static constexpr std::size_t kShmSize      = kRingDataOffset + Capacity;
    static constexpr std::size_t kMaxWriteSize = Capacity / 2;
    using BatchWriter                          = detail::BatchWriter<Capacity>;

    /**
     * @brief 初始化共享内存区域（清零）
     */
    static void Init(void* shm)
    {
        assert(reinterpret_cast<uintptr_t>(shm) % alignof(RingHeader) == 0);
        auto* hdr = new (shm) RingHeader{};
        hdr->write_pos.store(0, std::memory_order_relaxed);
        hdr->read_pos.store(0, std::memory_order_relaxed);
        hdr->reader_wait.store(kReaderNotifyAlways, std::memory_order_relaxed);
        std::memset(static_cast<char*>(shm) + sizeof(RingHeader), 0, kShmSize - sizeof(RingHeader));
    }

    /**
     * @brief 尝试写入字节数据，缓冲区空间不足或数据过大时返回 -1
     */
    static int TryWrite(void* shm, const void* data, uint32_t len)
    {
        if (len == 0 || len > kMaxWriteSize)
            return -1;
        if (!data)
            return -1;

        auto* hdr        = detail::RingHdr(shm);
        char* base       = detail::RingData(shm);
        const uint64_t w = hdr->write_pos.load(std::memory_order_relaxed);
        const uint64_t r = hdr->read_pos.load(std::memory_order_acquire);

        if (w - r > Capacity || len > Capacity - (w - r))
            return -1;

        const std::size_t phys_w = detail::RingPhys<Capacity>(w);
        const std::size_t tail   = Capacity - phys_w;

        auto* src = static_cast<const char*>(data);
        if (len <= tail)
        {
            std::memcpy(base + phys_w, src, len);
        }
        else
        {
            std::memcpy(base + phys_w, src, tail);
            std::memcpy(base, src + tail, len - tail);
        }

        hdr->write_pos.store(w + len, std::memory_order_release);
        return 0;
    }

    /**
     * @brief 读取最多 max_len 字节，缓冲区空时返回 0
     */
    static uint32_t TryRead(void* shm, void* data, uint32_t max_len)
    {
        if (!data)
            return 0;

        auto* hdr        = detail::RingHdr(shm);
        const char* base = detail::RingData(shm);

        const uint64_t r     = hdr->read_pos.load(std::memory_order_relaxed);
        const uint64_t w     = hdr->write_pos.load(std::memory_order_acquire);
        const uint64_t avail = w - r;

        if (avail == 0 || avail > Capacity)
            return 0;

        const uint32_t to_read = (avail < max_len) ? static_cast<uint32_t>(avail) : max_len;
        if (to_read == 0)
            return 0;
        detail::RingCopyOut<Capacity>(base, detail::RingPhys<Capacity>(r), data, to_read);
        hdr->read_pos.store(r + to_read, std::memory_order_release);
        return to_read;
    }

    /**
     * @brief 精确读取 len 字节，数据不足时返回 -1 且不消费任何字节
     */
    static int ReadExact(void* shm, void* data, uint32_t len)
    {
        if (len == 0)
            return 0;
        if (!data)
            return -1;

        auto* hdr            = detail::RingHdr(shm);
        const char* base     = detail::RingData(shm);
        const uint64_t r     = hdr->read_pos.load(std::memory_order_relaxed);
        const uint64_t w     = hdr->write_pos.load(std::memory_order_acquire);
        const uint64_t avail = w - r;

        if (avail > Capacity || avail < len)
            return -1;

        detail::RingCopyOut<Capacity>(base, detail::RingPhys<Capacity>(r), data, len);
        hdr->read_pos.store(r + len, std::memory_order_release);
        return 0;
    }

    /// @brief 镜像映射下写入任意长度（单次 memcpy，可跨环尾）
    static int TryWriteContig(void* shm, const void* data, uint32_t len)
    {
        if (len == 0 || len > kMaxWriteSize || !data)
            return -1;

        auto* hdr        = detail::RingHdr(shm);
        char* base       = detail::RingData(shm);
        const uint64_t w = hdr->write_pos.load(std::memory_order_relaxed);
        const uint64_t r = hdr->read_pos.load(std::memory_order_acquire);
        if (w - r > Capacity || len > Capacity - (w - r))
            return -1;

        std::memcpy(base + detail::RingPhys<Capacity>(w), data, len);
        hdr->write_pos.store(w + len, std::memory_order_release);
        return 0;
    }

    /// @brief 镜像映射下读取最多 max_len 字节（单次 memcpy）
    static uint32_t TryReadContig(void* shm, void* data, uint32_t max_len)
    {
        if (!data)
            return 0;

        auto* hdr            = detail::RingHdr(shm);
        const char* base     = detail::RingData(shm);
        const uint64_t r     = hdr->read_pos.load(std::memory_order_relaxed);
        const uint64_t w     = hdr->write_pos.load(std::memory_order_acquire);
        const uint64_t avail = w - r;
        if (avail == 0 || avail > Capacity)
            return 0;

        const uint32_t to_read = (avail < max_len) ? static_cast<uint32_t>(avail) : max_len;
        if (to_read == 0)
            return 0;

        std::memcpy(data, base + detail::RingPhys<Capacity>(r), to_read);
        hdr->read_pos.store(r + to_read, std::memory_order_release);
        return to_read;
    }

    /// @brief 镜像映射下精确读取 len 字节（单次 memcpy）
    static int ReadExactContig(void* shm, void* data, uint32_t len)
    {
        if (len == 0)
            return 0;
        if (!data)
            return -1;

        auto* hdr        = detail::RingHdr(shm);
        const char* base = detail::RingData(shm);
        const uint64_t r = hdr->read_pos.load(std::memory_order_relaxed);
        const uint64_t w = hdr->write_pos.load(std::memory_order_acquire);
        if (w - r > Capacity || w - r < len)
            return -1;

        std::memcpy(data, base + detail::RingPhys<Capacity>(r), len);
        hdr->read_pos.store(r + len, std::memory_order_release);
        return 0;
    }

    /// @brief 镜像映射下单段 Peek（永远返回一段，最多 Capacity 字节）
    static int PeekContig(const void* shm, const void** data, uint32_t* len)
    {
        if (!data || !len)
            return -1;

        auto* hdr            = detail::RingHdr(shm);
        const char* base     = detail::RingData(shm);
        const uint64_t r     = hdr->read_pos.load(std::memory_order_relaxed);
        const uint64_t w     = hdr->write_pos.load(std::memory_order_acquire);
        const uint64_t avail = w - r;
        if (avail > Capacity)
            return -2;
        if (avail == 0)
            return -1;

        *data = base + detail::RingPhys<Capacity>(r);
        *len  = static_cast<uint32_t>(avail);
        return 0;
    }

    /**
     * @brief 两段式零拷贝 Peek：返回可读数据的一或两个连续段指针
     */
    static int Peek(const void* shm, const void** seg1, uint32_t* seg1_len, const void** seg2, uint32_t* seg2_len)
    {
        if (!seg1 || !seg1_len || !seg2 || !seg2_len)
            return -1;

        auto* hdr            = detail::RingHdr(shm);
        const char* base     = detail::RingData(shm);
        const uint64_t r     = hdr->read_pos.load(std::memory_order_relaxed);
        const uint64_t w     = hdr->write_pos.load(std::memory_order_acquire);
        const uint64_t avail = w - r;

        if (avail > Capacity)
            return -2;
        if (avail == 0)
            return -1;

        const std::size_t phys_r = detail::RingPhys<Capacity>(r);
        const std::size_t contig = Capacity - phys_r;

        if (avail <= contig)
        {
            *seg1     = base + phys_r;
            *seg1_len = static_cast<uint32_t>(avail);
            *seg2     = nullptr;
            *seg2_len = 0;
        }
        else
        {
            *seg1     = base + phys_r;
            *seg1_len = static_cast<uint32_t>(contig);
            *seg2     = base;
            *seg2_len = static_cast<uint32_t>(avail - contig);
        }
        return 0;
    }

    /**
     * @brief 提交读取：推进 read_pos
     */
    static void CommitRead(void* shm, uint32_t len)
    {
        auto* hdr            = detail::RingHdr(shm);
        const uint64_t r     = hdr->read_pos.load(std::memory_order_relaxed);
        const uint64_t avail = hdr->write_pos.load(std::memory_order_acquire) - r;
        if (avail > Capacity)
            return;
        assert(static_cast<uint64_t>(len) <= avail);
        if (static_cast<uint64_t>(len) > avail)
            len = static_cast<uint32_t>(avail);
        hdr->read_pos.store(r + len, std::memory_order_release);
    }

    /**
     * @brief 返回环中可读字节数
     */
    static uint64_t Available(const void* shm)
    {
        auto* hdr            = detail::RingHdr(shm);
        const uint64_t w     = hdr->write_pos.load(std::memory_order_acquire);
        const uint64_t r     = hdr->read_pos.load(std::memory_order_acquire);
        const uint64_t avail = w - r;
        return avail <= Capacity ? avail : 0;
    }

    static uint64_t WritePos(const void* shm)
    {
        return detail::RingHdr(shm)->write_pos.load(std::memory_order_acquire);
    }

    static uint64_t ReadPos(const void* shm)
    {
        return detail::RingHdr(shm)->read_pos.load(std::memory_order_acquire);
    }

    static void SetReaderPolling(void* shm)
    {
        auto* hdr = detail::RingHdr(shm);
        hdr->reader_wait.store(kReaderPolling, std::memory_order_relaxed);
    }

    /**
     * @brief 读方：声明即将睡眠，并复查是否有新数据（读方调用）
     */
    static bool ArmReaderWait(void* shm, uint64_t seen_write)
    {
        auto* hdr = detail::RingHdr(shm);
        hdr->reader_wait.store(kReaderWaiting, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (hdr->write_pos.load(std::memory_order_acquire) != seen_write)
        {
            hdr->reader_wait.store(kReaderAwake, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    /**
     * @brief 写方：发布数据后判断是否需要通知对端（写方调用）
     */
    static bool ShouldNotify(void* shm)
    {
        auto* hdr = detail::RingHdr(shm);
        // 轮询读方永不睡眠，与本次发布不构成 Dekker 竞争：免栅栏、免通知。
        if (hdr->reader_wait.load(std::memory_order_relaxed) == kReaderPolling)
            return false;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const uint32_t v = hdr->reader_wait.load(std::memory_order_relaxed);
        if (v == kReaderAwake)
            return false;
        if (v == kReaderNotifyAlways)
            return true;
        return hdr->reader_wait.exchange(kReaderAwake, std::memory_order_acq_rel) != kReaderAwake;
    }

    /**
     * @brief 返回环中剩余可写字节数
     */
    static uint64_t FreeSpace(const void* shm)
    {
        auto* hdr           = detail::RingHdr(shm);
        const uint64_t w    = hdr->write_pos.load(std::memory_order_relaxed);
        const uint64_t r    = hdr->read_pos.load(std::memory_order_acquire);
        const uint64_t used = w - r;
        return used <= Capacity ? Capacity - used : 0;
    }
};

using DefaultRingBuf = RingBuf<>;

}  // namespace shm

#endif  // SHM_IPC_RINGBUF_H_
