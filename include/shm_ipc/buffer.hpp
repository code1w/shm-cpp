#ifndef SHM_IPC_BUFFER_HPP_
#define SHM_IPC_BUFFER_HPP_
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace shm {
struct const_buffer
{
    const void* data = nullptr;
    std::size_t size = 0;
};
struct mutable_buffer
{
    void* data       = nullptr;
    std::size_t size = 0;
    operator const_buffer() const noexcept { return {data, size}; }
};
inline const_buffer Buffer(const void* data, std::size_t size) noexcept { return {data, size}; }
inline mutable_buffer Buffer(void* data, std::size_t size) noexcept { return {data, size}; }
template <class T, std::size_t N>
const_buffer Buffer(const T (&data)[N]) noexcept
{
    return {data, sizeof(data)};
}
template <class T, std::size_t N>
mutable_buffer Buffer(T (&data)[N]) noexcept
{
    return {data, sizeof(data)};
}
struct message_view
{
    const_buffer bytes;
    uint32_t sequence = 0;
};
}  // namespace shm
#endif
