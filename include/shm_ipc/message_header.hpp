#ifndef SHM_IPC_MESSAGE_HEADER_HPP_
#define SHM_IPC_MESSAGE_HEADER_HPP_
#include <cstdint>
#include <type_traits>

namespace shm {

/** @brief 消息帧头，位于 codec 帧最前端 */
struct MsgHeader
{
    uint32_t len;  ///< MsgHeader 之后的总长度（字节）
    uint32_t seq;  ///< 消息序列号
};

inline constexpr uint32_t kMsgHeaderSize = sizeof(MsgHeader);


/**
 * @brief 类型标签特化模板，用户通过 SHM_IPC_REGISTER_POD 注册
 */
template <typename T, typename = void>
struct TypeTag
{
    static_assert(sizeof(T) == 0, "Type not registered. Use SHM_IPC_REGISTER_POD(Type, tag_value).");
};

}  // namespace shm

/**
 * @brief 注册 POD 类型及其 4 字节标签
 */
#define SHM_IPC_REGISTER_POD(Type, tag_value)                                               \
    static_assert(std::is_trivially_copyable_v<Type>, #Type " must be trivially copyable"); \
    namespace shm {                                                                         \
    template <>                                                                             \
    struct TypeTag<Type>                                                                    \
    {                                                                                       \
        static constexpr uint32_t value = (tag_value);                                      \
    };                                                                                      \
    }

#endif
