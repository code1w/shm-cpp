/**
 * @file error.cc
 * @brief 错误码与 errno 归类的实现。
 *
 * 只在失败路径被调用，集中放在一个编译单元里，避免每个使用方重复编译。
 */

#include "shm_ipc/error.h"

namespace shm {

const char* ErrorCodeName(ErrorCode ec) noexcept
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

ErrorCode ErrnoToErrorCode(int err) noexcept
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

ErrorCode ErrnoFailure(int err, int* sys_errno) noexcept
{
    if (sys_errno)
    {
        *sys_errno = err;
    }
    return ErrnoToErrorCode(err);
}

std::string ErrorCodeMessage(ErrorCode ec, int sys_errno)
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
