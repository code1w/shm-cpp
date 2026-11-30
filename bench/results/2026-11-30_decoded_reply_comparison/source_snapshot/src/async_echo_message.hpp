#ifndef SHM_ASYNC_ECHO_MESSAGE_HPP_
#define SHM_ASYNC_ECHO_MESSAGE_HPP_
#include <shm_ipc/message_header.hpp>
struct AsyncEchoMessage
{
    uint64_t sequence = 0;
    char payload[1016]{};
};
SHM_IPC_REGISTER_POD(AsyncEchoMessage, 0x4543484f);
#endif
