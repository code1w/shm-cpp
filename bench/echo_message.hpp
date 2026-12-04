#ifndef SHM_BENCH_ECHO_MESSAGE_HPP_
#define SHM_BENCH_ECHO_MESSAGE_HPP_
#include <shm_ipc/message_header.hpp>

// 基准与示例共用的定长消息：编码后 1028 字节（4B 类型标签 + 8B 序号 + 1016B 载荷）。
struct EchoMessage
{
    uint64_t sequence = 0;
    char payload[1016]{};
};
SHM_IPC_REGISTER_POD(EchoMessage, 0x4543484f);
#endif
