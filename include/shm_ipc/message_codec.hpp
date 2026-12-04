#ifndef SHM_IPC_MESSAGE_CODEC_HPP_
#define SHM_IPC_MESSAGE_CODEC_HPP_
#include <cstring>
#include <limits>
#include "buffer.hpp"
#include "error.hpp"
#include "message_header.hpp"

namespace shm {
template <class T>
struct PodMessageCodec
{
    static_assert(std::is_trivially_copyable_v<T>, "POD codec requires a trivially copyable message");
    std::size_t EncodedSize(const T&) const noexcept
    {
        return sizeof(uint32_t) + sizeof(T);
    }

    ErrorCode Encode(const T& value, MutableBuffer output) const noexcept
    {
        if (!output.data || output.size != sizeof(uint32_t) + sizeof(T))
            return ErrorCode::kInvalidArgument;
        const uint32_t tag = TypeTag<T>::value;
        auto* data         = static_cast<char*>(output.data);
        std::memcpy(data, &tag, sizeof(tag));
        std::memcpy(data + sizeof(tag), &value, sizeof(value));
        return ErrorCode::kOk;
    }

    ErrorCode Decode(ConstBuffer input, T& value) const noexcept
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

template <class T>
struct ProtobufMessageCodec
{
    std::size_t EncodedSize(const T& message) const noexcept
    {
        return message.ByteSizeLong();
    }
    ErrorCode Encode(const T& message, MutableBuffer output) const noexcept
    {
        if (output.size > static_cast<std::size_t>(std::numeric_limits<int>::max()) || (!output.data && output.size))
            return ErrorCode::kInvalidArgument;
        return message.SerializeToArray(output.data, static_cast<int>(output.size)) ? ErrorCode::kOk
                                                                                    : ErrorCode::kProtocol;
    }
};

struct RawMessageCodec
{
    std::size_t EncodedSize(const ConstBuffer& bytes) const noexcept
    {
        return bytes.size;
    }

    ErrorCode Encode(const ConstBuffer& bytes, MutableBuffer output) const noexcept
    {
        if (bytes.size)
            std::memcpy(output.data, bytes.data, bytes.size);
        return ErrorCode::kOk;
    }
};
}  // namespace shm
#endif
