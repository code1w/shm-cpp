/**
 * @file error.h
 * @brief 公共错误码；新版异步操作通过返回值和完成回调交付错误。
 *
 * 系统调用可通过可选的 sys_errno 出参保留 errno。新版存储使用
 * 不抛异常的分配，失败返回 kNoMemory；不依赖异常捕获转换错误码。
 */

#ifndef SHM_IPC_ERROR_H_
#define SHM_IPC_ERROR_H_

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
const char* ErrorCodeName(ErrorCode ec) noexcept;
/** @brief errno → ErrorCode 归类 */
ErrorCode ErrnoToErrorCode(int err) noexcept;
/**
 * @brief 记录 errno 到可选出参并归类为 ErrorCode（失败路径的统一收尾）
 * @param err       系统 errno
 * @param sys_errno 可选出参，非空时写入 err
 */
ErrorCode ErrnoFailure(int err, int* sys_errno) noexcept;
/**
 * @brief 生成可读错误描述（仅失败路径使用，会分配 std::string）
 * @param ec        错误码
 * @param sys_errno 系统 errno，0 表示不附加
 */
std::string ErrorCodeMessage(ErrorCode ec, int sys_errno = 0);
}  // namespace shm

#endif  // SHM_IPC_ERROR_H_
