#ifndef SHM_IPC_BUFFER_HPP_
#define SHM_IPC_BUFFER_HPP_
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace shm {
struct ConstBuffer
{
    const void* data = nullptr;
    std::size_t size = 0;
};
struct MutableBuffer
{
    void* data       = nullptr;
    std::size_t size = 0;
    operator ConstBuffer() const noexcept
    {
        return {data, size};
    }
};
inline ConstBuffer Buffer(const void* data, std::size_t size) noexcept
{
    return {data, size};
}
inline MutableBuffer Buffer(void* data, std::size_t size) noexcept
{
    return {data, size};
}
template <class T, std::size_t N>
ConstBuffer Buffer(const T (&data)[N]) noexcept
{
    return {data, sizeof(data)};
}
template <class T, std::size_t N>
MutableBuffer Buffer(T (&data)[N]) noexcept
{
    return {data, sizeof(data)};
}
struct MessageView
{
    ConstBuffer bytes;
    uint32_t sequence = 0;
};
}  // namespace shm
#endif
