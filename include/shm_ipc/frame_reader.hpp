/**
 * @file frame_reader.hpp
 * @brief 零拷贝帧读取器，从 RingChannel 字节流中提取完整 [MsgHeader][payload] 帧
 */

#ifndef SHM_IPC_FRAME_READER_HPP_
#define SHM_IPC_FRAME_READER_HPP_

#include <cstdint>
#include <cstring>
#include <vector>
#include <utility>

#include "codec.hpp"
#include "ring_channel.hpp"

namespace shm {

/**
 * @brief 零拷贝帧读取器
 *
 * 使用 Peek + CommitRead 直接返回 ring buffer 内部指针，避免内存拷贝。
 * 帧数据跨越环尾回绕时，退化为拷贝到内部缓冲区（少见路径）。
 *
 * 使用模式：TryRecv 成功后，payload 指针在下次 TryRecv 前有效
 * （下次 TryRecv 会推进 read_pos，释放上一帧占用的环空间）。
 *
 * @tparam BufSize    回绕回退缓冲区的初始容量，默认 64KB
 * @tparam MaxBufSize 回退缓冲区上限；帧跨环尾且超过该上限时返回 -2。
 *                    默认 UINT32_MAX（即不设实际上限，只受环容量约束），
 *                    避免合法的大帧（发送端允许到 Capacity/2）被静默丢弃。
 */
template <uint32_t BufSize = 64 * 1024, uint32_t MaxBufSize = UINT32_MAX>
class FrameReader
{
 public:
    FrameReader()
    {
        buf_.reserve(BufSize);
    }

    virtual ~FrameReader() = default;

    FrameReader(const FrameReader&)            = delete;
    FrameReader& operator=(const FrameReader&) = delete;
    // 仅移动构造转移待提交帧；移动赋值会丢失目标待提交帧，故禁用。
    FrameReader(FrameReader&& other) noexcept
        : hdr_(other.hdr_), pending_commit_(std::exchange(other.pending_commit_, 0)), buf_(std::move(other.buf_))
    {}
    FrameReader& operator=(FrameReader&&) = delete;

    /**
     * @brief 尝试从 RingChannel 中零拷贝读取一个完整帧
     *
     * payload 指针直接指向 ring buffer 内部（零拷贝快速路径），
     * 仅在帧跨环尾回绕时拷贝到内部缓冲区。
     *
     * @tparam Cap RingChannel 容量
     * @param ch               双向环形通道
     * @param[out] payload     payload 指针（指向 ring 内部或内部缓冲区）
     * @param[out] payload_len payload 字节数
     * @return 0 成功，-1 数据不足，-2 帧跨环尾且超过回退缓冲区上限
     *         MaxBufSize（默认不设上限），-3 帧头长度或环控制头非法（协议错误，
     *         连接应视为损坏并断开）
     *
     * @note -2 时帧被标记为待丢弃：下次 TryRecv/Commit 会自动跳过该帧，
     *       字节流可自行恢复（调用方也可立即调用 Commit 丢弃）。调用方
     *       应把 -2 视为错误而非静默跳过——默认配置下只有显式设置了
     *       MaxBufSize 才会出现。
     *       零拷贝快速路径不受 BufSize/MaxBufSize 限制。
     * @note -3 时帧无法被跳过（其声称的长度永远不可能完整到达），
     *       read_pos 保持不动，调用方应当断开连接而不是继续重试。
     */
    template <std::size_t Cap>
    int TryRecv(RingChannel<Cap>& ch, const void** payload, uint32_t* payload_len)
    {
        Commit(ch);

        // Peek 获取环中所有可读数据
        const void* seg1  = nullptr;
        uint32_t seg1_len = 0;
        const void* seg2  = nullptr;
        uint32_t seg2_len = 0;

        const int peek = ch.Peek(&seg1, &seg1_len, &seg2, &seg2_len);
        if (peek == -2)
            return -3;  // 控制头损坏，同协议错误处理
        if (peek != 0)
        {
            return -1;
        }

        const uint32_t total_avail = seg1_len + seg2_len;

        // 至少需要 MsgHeader
        if (total_avail < kMsgHeaderSize)
        {
            return -1;
        }

        // 解析 MsgHeader（可能跨段）
        MsgHeader hdr{};
        auto* s1 = static_cast<const char*>(seg1);
        if (seg1_len >= kMsgHeaderSize)
        {
            std::memcpy(&hdr, s1, kMsgHeaderSize);
        }
        else
        {
            // header 跨段——极少见
            std::memcpy(&hdr, s1, seg1_len);
            std::memcpy(reinterpret_cast<char*>(&hdr) + seg1_len, seg2, kMsgHeaderSize - seg1_len);
        }

        // 合理性上限检查（在完整性校验之前）：
        // 一帧最多占满整个环（header + payload ≤ Capacity），超过
        // Cap - kMsgHeaderSize 的 hdr.len 在本环上永远不可能完整到达。
        // 这种帧头只可能来自损坏/恶意对端——若仅当"数据不足"等待会
        // 永久卡死字节流，必须立即报错。
        // （注意不能按 kMaxWriteSize 限定：ChannelBatchWriter 允许分块写入
        // 接近环容量的 payload。）
        if (hdr.len > Cap - kMsgHeaderSize)
        {
            return -3;
        }

        // 完整性校验（减法形式，避免 hdr.len 接近 UINT32_MAX 时
        // kMsgHeaderSize + hdr.len 溢出回绕绕过检查）
        if (hdr.len > total_avail - kMsgHeaderSize)
        {
            return -1;
        }

        const uint32_t frame_size = kMsgHeaderSize + hdr.len;

        // payload 起始位置在帧头之后
        const uint32_t body_offset = kMsgHeaderSize;
        const uint32_t body_len    = hdr.len;

        if (body_len == 0)
        {
            *payload     = nullptr;
            *payload_len = 0;
        }
        else if (body_offset + body_len <= seg1_len)
        {
            // 快速路径：整帧在 seg1 中，零拷贝（不受 BufSize 限制）
            *payload     = s1 + body_offset;
            *payload_len = body_len;
        }
        else
        {
            // 慢速路径：body 跨段，需要拷贝到回退缓冲区
            if (body_len > MaxBufSize)
            {
                // 超过显式配置的回退上限：标记整帧为待丢弃，下次
                // TryRecv/Commit 自动跳过，避免毒帧永久卡死字节流
                pending_commit_ = frame_size;
                return -2;
            }
            // 按需增长（BufSize 仅是初始 reserve 大小的提示）。
            // 默认上限 UINT32_MAX 下，合法的跨环尾大帧不再被丢弃。
            if (buf_.size() < body_len)
            {
                buf_.resize(body_len);
            }
            CopyFromSegments(s1, seg1_len, static_cast<const char*>(seg2), seg2_len, body_offset, buf_.data(),
                             body_len);
            *payload     = buf_.data();
            *payload_len = body_len;
        }

        hdr_            = hdr;  // 仅成功路径更新，-2 丢弃帧不污染 LastSeq()
        pending_commit_ = frame_size;
        return 0;
    }

    /**
     * @brief 手动提交上一帧的读取，推进 read_pos
     *
     * TryRecv 会自动提交上一帧，通常无需手动调用。
     * 用于 FrameReader 销毁前或不再调用 TryRecv 时，确保 read_pos 推进。
     */
    template <std::size_t Cap>
    void Commit(RingChannel<Cap>& ch)
    {
        if (pending_commit_ > 0)
        {
            ch.CommitRead(pending_commit_);
            pending_commit_ = 0;
        }
    }

    /** @brief 最近成功读取的消息序列号 */
    [[nodiscard]]
    uint32_t LastSeq() const
    {
        return hdr_.seq;
    }

 protected:
    MsgHeader hdr_{};
    uint32_t pending_commit_ = 0;  ///< 上一帧的总长度，下次 TryRecv 时提交
    std::vector<char> buf_;        ///< 回绕时的回退缓冲区（按需增长）

 private:
    /**
     * @brief 从 Peek 返回的两段数据中拷贝指定偏移和长度的字节
     */
    static void CopyFromSegments(const char* s1, uint32_t s1_len, const char* s2, uint32_t /*s2_len*/, uint32_t offset,
                                 char* dst, uint32_t len)
    {
        uint32_t copied = 0;
        // seg1 中可用的部分
        if (offset < s1_len)
        {
            const uint32_t avail = s1_len - offset;
            const uint32_t n     = (avail < len) ? avail : len;
            std::memcpy(dst, s1 + offset, n);
            copied += n;
        }
        // 剩余从 seg2 拷贝
        if (copied < len)
        {
            const uint32_t s2_offset = (offset > s1_len) ? (offset - s1_len) : 0;
            std::memcpy(dst + copied, s2 + s2_offset, len - copied);
        }
    }
};

}  // namespace shm

#endif  // SHM_IPC_FRAME_READER_HPP_
