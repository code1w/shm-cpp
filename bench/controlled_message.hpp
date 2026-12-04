#ifndef SHM_BENCH_CONTROLLED_MESSAGE_HPP
#define SHM_BENCH_CONTROLLED_MESSAGE_HPP
#include <shm_ipc/message_codec.hpp>
#ifdef SHM_BENCH_PROTOBUF
#include "chain_bench.pb.h"
using BenchmarkMessage                         = chain_bench_pb::Rpc;
inline constexpr size_t kBenchmarkEncodedBytes = 1024;
inline constexpr size_t kBenchmarkPayloadBytes = 1012;
struct BenchmarkCodec : shm::ProtobufMessageCodec<BenchmarkMessage>
{
    shm::ErrorCode decode(shm::ConstBuffer input, BenchmarkMessage& output) const noexcept
    {
        if (!input.data || input.size != kBenchmarkEncodedBytes ||
            !output.ParseFromArray(input.data, static_cast<int>(input.size)) || !output.has_sequence() ||
            output.payload().size() != kBenchmarkPayloadBytes)
            return shm::ErrorCode::kProtocol;
        return shm::ErrorCode::kOk;
    }
};
inline shm::ErrorCode initialize_message(BenchmarkMessage& message)
{
    message.set_sequence(0);
    message.mutable_payload()->assign(kBenchmarkPayloadBytes, 42);
    return message.ByteSizeLong() == kBenchmarkEncodedBytes ? shm::ErrorCode::kOk : shm::ErrorCode::kProtocol;
}
inline void set_sequence(BenchmarkMessage& message, uint64_t sequence) noexcept
{
    message.set_sequence(sequence);
}
inline uint64_t get_sequence(const BenchmarkMessage& message) noexcept
{
    return message.sequence();
}
inline bool matching_payload(const BenchmarkMessage& a, const BenchmarkMessage& b) noexcept
{
    return a.payload().size() == b.payload().size() &&
           std::memcmp(a.payload().data(), b.payload().data(), a.payload().size()) == 0;
}
#else
#include "../src/async_echo_message.hpp"
using BenchmarkMessage                         = AsyncEchoMessage;
using BenchmarkCodec                           = shm::PodMessageCodec<BenchmarkMessage>;
inline constexpr size_t kBenchmarkEncodedBytes = 1028;
inline constexpr size_t kBenchmarkPayloadBytes = 1016;
inline shm::ErrorCode initialize_message(BenchmarkMessage& message) noexcept
{
    std::memset(message.payload, 42, sizeof(message.payload));
    return shm::ErrorCode::kOk;
}
inline void set_sequence(BenchmarkMessage& message, uint64_t sequence) noexcept
{
    message.sequence = sequence;
}
inline uint64_t get_sequence(const BenchmarkMessage& message) noexcept
{
    return message.sequence;
}
inline bool matching_payload(const BenchmarkMessage& a, const BenchmarkMessage& b) noexcept
{
    return std::memcmp(a.payload, b.payload, sizeof(a.payload)) == 0;
}
#endif
#endif
