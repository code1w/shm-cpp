/**
 * @file common.h
 * @brief RAII 封装与 IPC 辅助工具（C++17，纯头文件）
 *
 * 本文件所有接口均不抛显式异常：失败时返回 shm::ErrorCode，系统调用
 * 的 errno 通过可选的 int* sys_errno 出参返回。
 */

#ifndef SHM_IPC_COMMON_H_
#define SHM_IPC_COMMON_H_

#include <fcntl.h>
#include <poll.h>
#include <linux/memfd.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <utility>

#include "detail/non_copyable.h"
#include "error.h"

namespace shm {

#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0004U
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033      ///< UAPI: fcntl 命令，为文件添加 seal
#define F_SEAL_SHRINK 0x0002  ///< 禁止 ftruncate 缩小文件
#define F_SEAL_GROW 0x0004    ///< 禁止 ftruncate 扩大文件
#endif

#ifndef F_GET_SEALS
#define F_GET_SEALS 1034
#endif

class [[nodiscard]] UniqueFd
{
 public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd()
    {
        Reset();
    }

    UniqueFd(UniqueFd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&& o) noexcept
    {
        if (this != &o)
        {
            Reset();
            fd_ = std::exchange(o.fd_, -1);
        }
        return *this;
    }
    UniqueFd(const UniqueFd&)            = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    [[nodiscard]]
    int Get() const noexcept
    {
        return fd_;
    }

    int Release() noexcept
    {
        return std::exchange(fd_, -1);
    }

    void Reset(int fd = -1) noexcept
    {
        if (fd_ >= 0)
        {
            ::close(fd_);
        }
        fd_ = fd;
    }

    explicit operator bool() const noexcept
    {
        return fd_ >= 0;
    }

 private:
    int fd_ = -1;  ///< 持有的文件描述符，-1 表示无效
};

// ---------------------------------------------------------------------------
// MmapRegion — 移动语义 RAII mmap 区域包装
// ---------------------------------------------------------------------------

/** @brief 移动语义 RAII mmap 区域包装，禁止复制；通过 Map() 建立映射 */
class MmapRegion
{
 public:
    MmapRegion() = default;
    ~MmapRegion();
    MmapRegion(MmapRegion&& o) noexcept;
    MmapRegion& operator=(MmapRegion&& o) noexcept;
    MmapRegion(const MmapRegion&)            = delete;
    MmapRegion& operator=(const MmapRegion&) = delete;

    /**
     * @brief 建立映射（替换已有映射；失败时保留原映射不变）
     * @return kOk 成功；kInvalidArgument 参数非法；否则映射失败（errno 出参）
     */
    [[nodiscard]]
    ErrorCode Map(int fd, std::size_t size, int prot, int flags, int* sys_errno = nullptr) noexcept;

    /**
     * @brief 建立"数据区镜像"映射：同一 memfd 的 data 区连续映射两圈
     *
     * 文件布局要求：[0, data_offset) 为 header/填充页，data_offset 页对齐；
     * [data_offset, data_offset+capacity) 为数据区。映射后：
     *   base            → 文件 [0, file_size)
     *   base + file_size → 文件 [data_offset, data_offset+capacity)
     * 因此 data 区在 VA 上连续两圈，任何不超过 capacity 的窗口都连续，
     * 跨环尾的读写可用单次 memcpy。
     *
     * @param fd           memfd
     * @param file_size    文件大小（= data_offset + capacity）
     * @param data_offset  数据区在文件中的页对齐偏移
     * @param capacity     数据区大小（= 环容量，建议页对齐）
     * @param sys_errno    可选：失败时的 errno
     */
    [[nodiscard]]
    ErrorCode MapMirrored(int fd, std::size_t file_size, std::size_t data_offset, std::size_t capacity, int prot,
                          int flags, int* sys_errno = nullptr) noexcept;

    [[nodiscard]]
    void* Get() const noexcept
    {
        return addr_;
    }
    [[nodiscard]]
    std::size_t Size() const noexcept
    {
        return size_;
    }
    /// @brief 是否建立了数据区镜像映射
    [[nodiscard]]
    bool Mirrored() const noexcept
    {
        return mirrored_;
    }
    explicit operator bool() const noexcept
    {
        return addr_ != MAP_FAILED;
    }

 private:
    void* addr_       = MAP_FAILED;  ///< mmap 起始地址（镜像时为 VA 预留起点）
    std::size_t size_ = 0;           ///< munmap 长度（镜像时为 VA 预留长度）
    bool mirrored_    = false;       ///< 数据区是否两圈镜像
};

// ---------------------------------------------------------------------------
// FdTag — 随 SCM_RIGHTS 传递的文件描述符类型标签
// ---------------------------------------------------------------------------

/// @brief 文件描述符类型标签，随 iovec 数据一并传输
enum class FdTag : uint32_t
{
    kMemfd   = 0x4D454D46,  ///< "MEMF"
    kEventfd = 0x45564644,  ///< "EVFD"：通道与独立 eventfd 传递工具
};

// ---------------------------------------------------------------------------
// 辅助函数
// ---------------------------------------------------------------------------

namespace detail {

// 所有 fd 交换共用同一个 steady_clock 截止时间；EINTR/短读不重置预算。
struct IoDeadline
{
    std::chrono::steady_clock::time_point end;
    explicit IoDeadline(int timeout_ms) : end(std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms))
    {}

    ErrorCode Wait(int fd, short events, int* sys_errno) const noexcept;
};

/**
 * @brief 从已收到的消息中解析唯一的 SCM_RIGHTS fd 并交给 UniqueFd 接管
 *
 * 控制消息被截断、缺失、过短返回 kProtocol；携带多个 fd 时关闭全部并返回 kMultipleFds
 * （只取第一个会泄漏其余 fd，属协议违规）。
 *
 * @param msg   recvmsg 返回的消息头
 * @param owned 成功时接管收到的 fd
 */
ErrorCode TakeRightsFd(const msghdr& msg, UniqueFd* owned) noexcept;

}  // namespace detail

namespace detail {}  // namespace detail

/**
 * @brief 创建匿名 memfd 并 ftruncate 到指定大小
 *
 * 创建后立即以 F_SEAL_SHRINK|F_SEAL_GROW 封印尺寸：memfd 经 SCM_RIGHTS
 * 发给对端后，任何持有 fd 者（含创建者）都无法再 ftruncate 改变大小，
 * 防止恶意对端握手后缩小文件使接收方映射读越界（SIGBUS）。
 * seal 不影响已建立的可写映射，本库创建后也不再改文件大小。
 * 内核不支持封印或添加封印失败时返回错误，不创建缺少尺寸保护的环。
 *
 * @param name       memfd 名称（调试用，需 NUL 结尾）
 * @param size       文件大小（字节）
 * @param out        成功时写入持有 memfd 的 UniqueFd
 * @param sys_errno  可选：失败时的 errno
 */
[[nodiscard]]
ErrorCode CreateMemfd(const char* name, std::size_t size, UniqueFd* out, int* sys_errno = nullptr) noexcept;

/**
 * @brief 创建用于跨进程通知的非阻塞 eventfd
 * @param out       成功时写入 UniqueFd
 * @param sys_errno 可选：失败时的 errno
 */
[[nodiscard]]
ErrorCode CreateEventfd(UniqueFd* out, int* sys_errno = nullptr) noexcept;

/** @brief 验证 Linux eventfd 的内核类型及非阻塞属性，失败即拒绝握手。
 * /proc/self/fd 不可访问时返回系统错误，不能仅相信对端提供的类型标签。
 */
[[nodiscard]]
ErrorCode ValidateNotifyEventfd(int fd, int* sys_errno = nullptr) noexcept;

/**
 * @brief 从 uri 中提取 Unix socket 路径
 *
 * 支持 "shm:///path"、"uds:///path"、"unix:///path" 形式，无 scheme 时原样返回。
 * 返回 view，不分配内存；调用方需保证 uri 在 view 使用期间有效。
 */
[[nodiscard]]
std::string_view UriToPath(std::string_view uri) noexcept;

/**
 * @brief 路径写入栈上的 NUL 结尾缓冲区
 * @return false 表示路径过长、为空、含嵌入 NUL 或输出缓冲非法
 */
bool CopyUnixPath(std::string_view path, char* buf, std::size_t buf_size) noexcept;

/**
 * @brief 创建并绑定 Unix domain socket 监听端
 * @param path       socket 文件路径（已存在则返回错误，绝不替换已有入口）
 * @param out        成功时写入监听 socket
 * @param backlog    listen 积压队列长度
 * @param sys_errno  可选：失败时的 errno
 */
[[nodiscard]]
ErrorCode ListenUnixSocket(std::string_view path, UniqueFd* out, int backlog = 16, int* sys_errno = nullptr) noexcept;

/**
 * @brief 连接到指定路径的 Unix domain socket
 * @param path       socket 文件路径
 * @param out        成功时写入已连接的 socket
 * @param sys_errno  可选：失败时的 errno
 * @param shared_deadline 可选：与后续握手共享的截止时间；默认连接超时 5 秒
 */
[[nodiscard]]
ErrorCode ConnectUnixSocket(std::string_view path, UniqueFd* out, int* sys_errno = nullptr,
                            const detail::IoDeadline* shared_deadline = nullptr) noexcept;
}  // namespace shm

#endif  // SHM_IPC_COMMON_H_
