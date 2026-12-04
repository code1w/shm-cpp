#ifndef SHM_IPC_DETAIL_OPERATIONS_HPP_
#define SHM_IPC_DETAIL_OPERATIONS_HPP_
#include "connection_state.hpp"

namespace shm::detail {
// 具名回调操作，对标 muduo/net/Callbacks.h：每种完成形状只在这里定义一次，
// 公共 API 只负责校验、创建和注册。回调的构造、移动、销毁和调用都必须
// noexcept，由各发起函数的 static_assert 检查。完成时只排队，不内联调用。

/// @brief 连接或接受完成，向回调交付 ErrorCode。
template <class Callback>
struct ConnectHandler : ConnectOperation
{
    Callback handler;
    template <class F>
    ConnectHandler(ConnectionState& state, F&& callback) noexcept
        : ConnectOperation(state), handler(std::forward<F>(callback))
    {
        invoke = [](AsyncOperation* p) noexcept { static_cast<ConnectHandler*>(p)->Complete(); };
    }
    void Complete() noexcept
    {
        handler(result);
    }
};

/// @brief 单次接收完成，交付本条消息的借用视图并释放读操作槽。
template <class Callback>
struct ReadHandler : ReadOperation
{
    Callback handler;
    template <class F>
    ReadHandler(ConnectionState& state, F&& callback) noexcept
        : ReadOperation(state), handler(std::forward<F>(callback))
    {
        invoke = [](AsyncOperation* p) noexcept { static_cast<ReadHandler*>(p)->Complete(); };
    }
    void Complete() noexcept
    {
        state->ReleaseRead(this);
        handler(result, result == ErrorCode::kOk ? view : MessageView{});
    }
};

/// @brief 单次发送：按 codec 编码一帧，完成时交付已发布字节数并释放写操作槽。
/// ConstBuffer 按值保存描述符；类型化消息仍由调用方持有，这里只借用指针。
template <class Message, class Codec, class Callback>
struct WriteHandler : WriteOperation
{
    using Input = std::conditional_t<std::is_same_v<Message, ConstBuffer>, ConstBuffer, const Message*>;
    Codec codec;
    Input input;
    Callback handler;
    template <class F>
    WriteHandler(ConnectionState& state, std::size_t length, Codec c, const Message& value, F&& callback) noexcept
        : WriteOperation(state, length), codec(std::move(c)), input(Borrow(value)),
          handler(std::forward<F>(callback))
    {
        encode = [](WriteOperation* p, MutableBuffer out) noexcept {
            auto* op = static_cast<WriteHandler*>(p);
            if constexpr (std::is_same_v<Message, ConstBuffer>)
                return op->codec.Encode(op->input, out);
            else
                return op->codec.Encode(*op->input, out);
        };
        invoke = [](AsyncOperation* p) noexcept { static_cast<WriteHandler*>(p)->Complete(); };
    }
    void Complete() noexcept
    {
        state->ReleaseWrite(this);
        handler(result, result == ErrorCode::kOk ? size : 0);
    }
    static Input Borrow(const Message& value) noexcept
    {
        if constexpr (std::is_same_v<Message, ConstBuffer>)
            return value;
        else
            return &value;
    }
};

/// @brief 持续消息订阅：正常消息由收割循环直接调用 deliver，不经过完成队列，
/// 也不为每条消息分配操作；只有结束通知经 invoke 交付一次。
template <class Callback>
struct StreamHandler : StreamOperation
{
    Callback handler;
    template <class F>
    StreamHandler(ConnectionState& state, uint32_t limit, F&& callback) noexcept
        : StreamOperation(state, limit), handler(std::forward<F>(callback))
    {
        deliver = [](StreamOperation* p, MessageView message) noexcept {
            return static_cast<StreamHandler*>(p)->handler(ErrorCode::kOk, message);
        };
        invoke = [](AsyncOperation* p) noexcept { static_cast<StreamHandler*>(p)->Complete(); };
    }
    void Complete() noexcept
    {
        // 结束通知只交付一次；回调若报错，连接以该错误终止。
        const auto ec = handler(result, {});
        if (ec != ErrorCode::kOk)
            state->Close(ec);
    }
};
}  // namespace shm::detail
#endif
