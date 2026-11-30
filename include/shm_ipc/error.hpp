/**
 * @file error.hpp
 * @brief 公共错误码；新版异步操作通过返回值和完成回调交付错误。
 *
 * 系统调用可通过可选的 sys_errno 出参保留 errno。新版存储使用
 * 不抛异常的分配，失败返回 kNoMemory；不依赖异常捕获转换错误码。
 */

#ifndef SHM_IPC_ERROR_HPP_
#define SHM_IPC_ERROR_HPP_

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>

namespace shm {

/** @brief 统一错误码 */
enum class ErrorCode : int32_t
{
    kOk = 0,           ///< 成功
    kInvalidArgument,  ///< 参数非法（空出参、路径过长等）
    kSystem,           ///< 系统调用失败（errno 见 sys_errno 出参）
    kTimeout,          ///< EAGAIN/EWOULDBLOCK/ETIMEDOUT（连接、握手超时等）
    kPeerClosed,       ///< 对端关闭（EOF/EPIPE/ECONNRESET/ENOTCONN）
    kProtocol,         ///< 协议错误（tag 不符、非法控制消息、CTRUNC）
    kSizeMismatch,     ///< 对端环尺寸与本地 Capacity 不一致
    kNotInitialized,   ///< 在默认构造/moved-from 对象上操作
    kMultipleFds,      ///< 一条 SCM_RIGHTS 消息携带多个 fd
    kNoMemory,         ///< 内存分配失败
    kCancelled,        ///< 异步操作被显式取消
    kWouldBlock,       ///< 非阻塞操作当前无法继续；未接受异步操作
};

/** @brief 错误码名称（静态字符串，无分配） */
inline const char* ErrorCodeName(ErrorCode ec) noexcept
{
    switch (ec)
    {
        case ErrorCode::kOk:
            return "ok";
        case ErrorCode::kInvalidArgument:
            return "invalid argument";
        case ErrorCode::kSystem:
            return "system error";
        case ErrorCode::kTimeout:
            return "timeout";
        case ErrorCode::kPeerClosed:
            return "peer closed";
        case ErrorCode::kProtocol:
            return "protocol error";
        case ErrorCode::kSizeMismatch:
            return "size mismatch";
        case ErrorCode::kNotInitialized:
            return "not initialized";
        case ErrorCode::kMultipleFds:
            return "multiple fds";
        case ErrorCode::kNoMemory:
            return "out of memory";
        case ErrorCode::kCancelled:
            return "operation cancelled";
        case ErrorCode::kWouldBlock:
            return "would block";
    }
    return "unknown error";
}

/** @brief errno → ErrorCode 归类 */
inline ErrorCode ErrnoToErrorCode(int err) noexcept
{
    switch (err)
    {
        case ETIMEDOUT:
        case EAGAIN:
#if EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
            return ErrorCode::kTimeout;
        case EPIPE:
        case ECONNRESET:
        case ENOTCONN:
            return ErrorCode::kPeerClosed;
        default:
            return ErrorCode::kSystem;
    }
}

/**
 * @brief 记录 errno 到可选出参并归类为 ErrorCode（失败路径的统一收尾）
 * @param err       系统 errno
 * @param sys_errno 可选出参，非空时写入 err
 */
inline ErrorCode ErrnoFailure(int err, int* sys_errno) noexcept
{
    if (sys_errno)
    {
        *sys_errno = err;
    }
    return ErrnoToErrorCode(err);
}

/**
 * @brief 生成可读错误描述（仅失败路径使用，会分配 std::string）
 * @param ec        错误码
 * @param sys_errno 系统 errno，0 表示不附加
 */
inline std::string ErrorCodeMessage(ErrorCode ec, int sys_errno = 0)
{
    std::string msg = ErrorCodeName(ec);
    if (sys_errno != 0)
    {
        msg += ": ";
        msg += std::strerror(sys_errno);
    }
    return msg;
}

}  // namespace shm

#endif  // SHM_IPC_ERROR_HPP_
