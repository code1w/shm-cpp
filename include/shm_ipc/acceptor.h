/**
 * @file acceptor.h
 * @brief 监听 Unix socket 并以非阻塞方式接受连接（readiness 模型）
 */

#ifndef SHM_IPC_ACCEPTOR_H_
#define SHM_IPC_ACCEPTOR_H_
#include "connection.h"

namespace shm {
/// @brief 监听 Unix socket，readiness 就绪后由调用方 TryAccept
///
/// 典型用法：
/// @code
/// shm::Acceptor acceptor;
/// acceptor.Open(shm::Endpoint("/tmp/x.sock"));
/// acceptor.Attach(reactor);
/// for (;;)
/// {
///     reactor.Wait(-1);
///     if (acceptor.ReadReady())
///     {
///         shm::Connection peer;
///         if (acceptor.TryAccept(&peer) == shm::ErrorCode::kOk)
///             peers.push_back(std::move(peer));
///     }
/// }
/// @endcode
///
/// 每个被接受的连接独立握手并受 ConnectionOptions::handshake_timeout 约束，
/// 慢客户端不阻塞其他 accept。
class Acceptor : public detail::NonCopyable
{
 public:
    Acceptor() noexcept = default;
    ~Acceptor();

    /// @brief 创建监听入口；已有同名路径不被替换
    /// @param local   本地 endpoint，路径必须合法
    /// @param backlog 内核监听队列长度
    [[nodiscard]]
    ErrorCode Open(const Endpoint& local, int backlog = 16) noexcept;

    bool IsListening() const noexcept
    {
        return bool(socket_);
    }
    /// @brief 注册到 Reactor，之后由 Reactor::Wait 维护就绪状态
    void Attach(Reactor& reactor) noexcept;
    /// @brief 从 Reactor 注销
    void Detach() noexcept;
    /// @brief 上一次 Reactor::Wait 之后是否有连接等待接受
    bool ReadReady() const noexcept
    {
        return channel_.ReadReady();
    }

    /// @brief 非阻塞接受一个连接并开始握手
    /// @param peer    输出：接受了连接后开始握手的通道
    /// @param options 握手期限
    /// @return kOk 已接受并开始握手（握手进度由 peer 自行推进）；kWouldBlock
    ///         表示当前没有连接；其余为系统调用或握手失败
    [[nodiscard]]
    ErrorCode TryAccept(Connection* peer, ConnectionOptions options = {}) noexcept;

    /// @brief 停止监听并删除自己创建的路径
    void Close() noexcept;

 private:
    // 只删除自己创建且未被替换的路径；路径已被别的对象接手时保留。
    ErrorCode CleanupPath() noexcept;
    // Open 中途失败：释放已创建的 socket 与路径，再返回原始错误。
    ErrorCode AbortOpen(UniqueFd& fd, ErrorCode ec) noexcept;

    UniqueFd socket_;
    Channel channel_;
    Endpoint local_{""};
    dev_t device_     = 0;
    ino_t inode_      = 0;
    bool owns_path_   = false;
    Reactor* reactor_ = nullptr;
};
}  // namespace shm
#endif
