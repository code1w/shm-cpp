#ifndef SHM_IPC_DETAIL_FD_EXCHANGE_H_
#define SHM_IPC_DETAIL_FD_EXCHANGE_H_
#include "../common.h"

namespace shm::detail {
// The single implementation of the 256-byte tagged SCM_RIGHTS record used by the
// handshake: [tag u32][252 zero bytes], the fd rides on the first byte. Every
// syscall is nonblocking and partial progress survives a readiness suspension.
// With a deadline, kWouldBlock turns into a poll wait, so the synchronous
// RingChannel handshake and the readiness-driven Connection handshake share one
// wire protocol and one parser.
class FdExchange
{
 public:
    void Reset() noexcept
    {
        offset_ = 0;
        received_.Reset();
        data_.fill(0);
    }
    [[nodiscard]]
    ErrorCode Send(int socket, int fd, FdTag tag, int* sys_errno = nullptr,
                   const IoDeadline* deadline = nullptr) noexcept;
    [[nodiscard]]
    ErrorCode Receive(int socket, FdTag expected, UniqueFd* out, int* sys_errno = nullptr,
                      const IoDeadline* deadline = nullptr) noexcept;

 private:
    // SCM_RIGHTS rides on the first byte; the remaining bytes are plain sends.
    // Ancillary data is accepted on every fragment, so a malicious second
    // SCM_RIGHTS is closed by TakeRightsFd instead of leaking.
    ErrorCode SendOnce(int socket, int fd, int* sys_errno) noexcept;
    ErrorCode ReceiveOnce(int socket, int* sys_errno) noexcept;

    std::array<char, 256> data_{};
    std::size_t offset_ = 0;
    UniqueFd received_;
};
}  // namespace shm::detail
#endif
