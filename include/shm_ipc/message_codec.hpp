#ifndef SHM_IPC_MESSAGE_CODEC_HPP_
#define SHM_IPC_MESSAGE_CODEC_HPP_
#include <cstring>
#include <limits>
#include "buffer.hpp"
#include "error.hpp"
#include "message_header.hpp"

namespace shm {
// A codec is a value strategy; it does not own connections or schedule work.
template <class T>
struct pod_message_codec
{
    static_assert(std::is_trivially_copyable_v<T>, "POD codec requires a trivially copyable message");
    std::size_t encoded_size(const T&) const noexcept { return sizeof(uint32_t) + sizeof(T); }
    ErrorCode encode(const T& value, mutable_buffer output) const noexcept
    {
        if (!output.data || output.size != sizeof(uint32_t) + sizeof(T))
            return ErrorCode::kInvalidArgument;
        const uint32_t tag = TypeTag<T>::value;
        auto* data         = static_cast<char*>(output.data);
        std::memcpy(data, &tag, sizeof(tag));
        std::memcpy(data + sizeof(tag), &value, sizeof(value));
        return ErrorCode::kOk;
    }
    ErrorCode decode(const_buffer input, T& value) const noexcept
    {
        if (!input.data || input.size != sizeof(uint32_t) + sizeof(T))
            return ErrorCode::kProtocol;
        uint32_t tag;
        std::memcpy(&tag, input.data, sizeof(tag));
        if (tag != TypeTag<T>::value)
            return ErrorCode::kProtocol;
        std::memcpy(&value, static_cast<const char*>(input.data) + sizeof(tag), sizeof(value));
        return ErrorCode::kOk;
    }
};

// Serialization writes directly into caller-provided storage. Parsing remains
// an application concern: Protobuf's own message allocation policy is outside
// this transport and cannot be converted into kNoMemory by catching exceptions.
template <class T>
struct protobuf_message_codec
{
    std::size_t encoded_size(const T& message) const noexcept { return message.ByteSizeLong(); }
    ErrorCode encode(const T& message, mutable_buffer output) const noexcept
    {
        if (output.size > static_cast<std::size_t>(std::numeric_limits<int>::max()) || (!output.data && output.size))
            return ErrorCode::kInvalidArgument;
        return message.SerializeToArray(output.data, static_cast<int>(output.size)) ? ErrorCode::kOk
                                                                                    : ErrorCode::kProtocol;
    }
};

// Frames carry the caller's bytes unchanged (connection::async_send / try_send).
struct raw_message_codec
{
    std::size_t encoded_size(const const_buffer& bytes) const noexcept { return bytes.size; }
    ErrorCode encode(const const_buffer& bytes, mutable_buffer output) const noexcept
    {
        if (bytes.size)
            std::memcpy(output.data, bytes.data, bytes.size);
        return ErrorCode::kOk;
    }
};
}  // namespace shm
#endif
