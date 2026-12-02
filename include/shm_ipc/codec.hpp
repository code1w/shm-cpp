/**
 * @file codec.hpp
 * @brief 通用消息编解码器（C++17，纯头文件）
 *
 * 纯字节流 codec：只负责 [MsgHeader 8B][payload NB] 帧的编解码和传输。
 * 类型标识（POD tag、protobuf type_name 等）由上层 codec 自行写入 payload 内部。
 *
 * 功能层次：
 * 1. 底层通用函数 Encode / Decode —— 与传输无关，支持任意 payload
 * 2. RingChannel 接口
 *    - Send：编码并写入 channel
 *    - FrameReader：从字节流中读取完整帧（有状态，支持继承扩展）
 *
 * 帧格式：
 * @code
 * ┌──────────────┬──────────────────────────────────┐
 * │ MsgHeader 8B │ payload (N bytes)                │
 * └──────────────┴──────────────────────────────────┘
 * @endcode
 *
 * MsgHeader 包含：
 *   - len u32：MsgHeader 之后的总长度（= payload 字节数）
 *   - seq u32：消息序列号
 */

#ifndef SHM_IPC_CODEC_HPP_
#define SHM_IPC_CODEC_HPP_

#include <cstdint>
#include <cstring>
#include <type_traits>

#include "ring_channel.hpp"

#include "message_header.hpp"

namespace shm {

// ===========================================================================
// 帧层工具函数
// ===========================================================================

/**
 * @brief 在缓冲区写入 MsgHeader，返回 payload 起始指针
 *
 * 调用者在返回指针处填充 payload 数据。
 *
 * @param buf          输出缓冲区
 * @param buf_size     缓冲区大小（字节）
 * @param payload_len  payload 字节数
 * @param seq          消息序列号
 * @return payload 起始指针（buf + kMsgHeaderSize），空间不足返回 nullptr
 */
inline char* EncodeFrame(void* buf, uint32_t buf_size, uint32_t payload_len, uint32_t seq)
{
    // 减法形式校验，避免 kMsgHeaderSize + payload_len 在 uint32 溢出：
    // payload_len 接近 UINT32_MAX 时 frame_size 会回绕成小数，绕过
    // buf_size 检查后由调用方按原始 payload_len 写入 → 堆溢出。
    if (buf_size < kMsgHeaderSize || payload_len > buf_size - kMsgHeaderSize)
    {
        return nullptr;
    }

    auto* p = static_cast<char*>(buf);
    MsgHeader hdr{};
    hdr.len = payload_len;
    hdr.seq = seq;
    std::memcpy(p, &hdr, kMsgHeaderSize);
    return p + kMsgHeaderSize;
}

// ===========================================================================
// 通用编解码（自由函数）
// ===========================================================================

/**
 * @brief 将 payload 编码为 [MsgHeader][payload] 字节帧
 *
 * @param payload      序列化后的数据指针
 * @param payload_len  数据字节数
 * @param buf          输出缓冲区
 * @param buf_size     缓冲区大小（字节）
 * @param seq          消息序列号
 * @return 写入的总字节数，空间不足返回 0
 */
inline uint32_t Encode(const void* payload, uint32_t payload_len, void* buf, uint32_t buf_size, uint32_t seq)
{
    char* p = EncodeFrame(buf, buf_size, payload_len, seq);
    if (!p)
    {
        return 0;
    }
    if (payload_len > 0)
    {
        std::memcpy(p, payload, payload_len);
    }
    return kMsgHeaderSize + payload_len;
}

/**
 * @brief 从完整字节帧中解码消息，提取 payload 指针和 seq
 *
 * payload 指针直接指向 buf 内部（零拷贝），调用者不应在 buf 释放后使用。
 *
 * @param buf              输入字节帧
 * @param buf_len          帧长度（字节）
 * @param[out] payload     payload 指针（指向 buf 内部）
 * @param[out] payload_len payload 字节数
 * @param[out] seq         序列号（可为 nullptr）
 * @return true 解码成功，false 帧不完整或格式错误
 */
inline bool Decode(const void* buf, uint32_t buf_len, const void** payload, uint32_t* payload_len,
                   uint32_t* seq = nullptr)
{
    if (buf_len < kMsgHeaderSize)
    {
        return false;
    }

    auto* p = static_cast<const char*>(buf);

    MsgHeader hdr{};
    std::memcpy(&hdr, p, kMsgHeaderSize);

    // 减法形式避免 hdr.len 接近 UINT32_MAX 时 kMsgHeaderSize + hdr.len 溢出回绕
    if (hdr.len > buf_len - kMsgHeaderSize)
    {
        return false;
    }

    *payload     = p + kMsgHeaderSize;
    *payload_len = hdr.len;
    if (seq)
    {
        *seq = hdr.seq;
    }
    return true;
}

/**
 * @brief 写入 [MsgHeader][payload] 帧到 RingChannel，成功后通知对端
 *
 * 帧头与 payload 各经一次 TryWrite 写入（镜像映射下跨环尾也只 1 次 memcpy）。
 * payload_len 不得超过 RingBuf::kMaxWriteSize（Capacity/2），否则返回 -1 且不写入任何数据。
 *
 * @return 0 成功；-1 空间不足、消息过大或 payload 为空指针。失败时未发布的数据
 *         被 Cancel 丢弃，字节流保持完好。
 */
template <std::size_t Cap>
int Send(RingChannel<Cap>& ch, const void* payload, uint32_t payload_len, uint32_t seq)
{
    if (payload_len > RingChannel<Cap>::kMaxWriteSize)
    {
        return -1;
    }
    typename RingChannel<Cap>::ChannelBatchWriter batch;
    if (ch.StartBatch(&batch) != ErrorCode::kOk)
    {
        return -1;
    }
    const MsgHeader header{payload_len, seq};
    if (batch.TryWrite(&header, kMsgHeaderSize) != 0 ||
        (payload_len > 0 && batch.TryWrite(payload, payload_len) != 0))
    {
        batch.Cancel();
        return -1;
    }
    batch.Flush();
    return 0;
}

}  // namespace shm

#endif  // SHM_IPC_CODEC_HPP_
