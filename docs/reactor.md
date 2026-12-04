# readiness 控制面与批量数据面

仓库的上层公共接口是 readiness 模型：`shm::Reactor`、`shm::Channel`、`shm::Endpoint`、`shm::Acceptor` 和 `shm::Connection`。Reactor 只回答"哪些 fd 就绪了"，由调用方决定做什么——没有回调、没有事件循环、没有完成队列、没有操作对象。保持 C++17、Linux、header-only，不依赖 Boost，也不要求协程。

## 分层与职责

```mermaid
flowchart TB
    Application[业务循环] --> Reactor[Reactor：poll 并回填 revents]
    Application --> Acceptor[Acceptor：监听与 TryAccept]
    Application --> Connection[Connection：握手、收发、生命周期]
    Acceptor --> Connection
    Connection --> Channel[Channel：一个 fd 的关注事件与就绪状态]
    Reactor --> Channel
    Connection --> Exchange[detail/FdExchange：非阻塞 SCM_RIGHTS]
    Connection --> Ring[现有 RingChannel / RingBuf]
```

数据面使用批量收割与批量发布：`TryReceiveBatch` 一次 `Peek` 整段连续快照、内联解析 `MsgHeader`、循环填充调用方数组、最后一次 `CommitRead`；`TrySendMessages` 一次编码多帧、只发布一次写位置。codec 是值策略，传输不依赖 `std::any`、TCP 接口、业务心跳或上下文。

`Reactor::Wait` 不调用任何用户代码，因此 Wait 期间不会有 channel 被注销或销毁，不需要按身份快照查找对象。就绪状态写回各 `Channel`，调用方用 `ReadReady()` 查询。

## 可运行示例

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target reactor_echo_server reactor_echo_client
./build/reactor_echo_server /tmp/shm-reactor-echo.socket
# 在另一个终端运行：
./build/reactor_echo_client /tmp/shm-reactor-echo.socket 10000
```

[服务端](../src/reactor_echo_server.cpp)在没有连接时阻塞等待 accept，有连接后进入 busy 自旋：批量收割、逐条回显、只在环空时才让出。[客户端](../src/reactor_echo_client.cpp)展示握手推进、POD 消息收发与错误处理。两者均以 `-fno-exceptions` 编译。

服务端把连接放在 `std::deque` 里：`Channel` 是侵入式注册对象，移动会自动从 Reactor 注销，而 `std::vector` 扩容会移动元素。

## 执行契约

- 每条连接、每个 Acceptor 由一个线程驱动；`Reactor::Wait` 不可重入，也不跨线程调用。需要多线程时每线程各用一个 Reactor。
- 发起函数返回非 `kOk` 表示操作未被接受。握手是"发起 + 多次推进"：`Connect` / `TryAccept` 返回 `kOk` 只表示握手已开始，之后每次 socket 就绪调用一次 `Progress()`，`HandshakeDone()` 为 true 才能收发。
- 收发都是非阻塞的：环空或环满返回 `kWouldBlock`，由调用方决定重试还是等待 `Reactor::Wait`。
- `Close()` / 析构立即释放 socket 与映射，没有需要取消的挂起操作，也不会调用任何应用代码。
- 借用视图只在下一次 `TryReceive` 之前有效，需要跨调用保存请自行拷贝。

```cpp
shm::Reactor reactor;
// 调用方自己的循环：
while (running)
{
    reactor.Wait(-1);               // 阻塞到任一 fd 就绪
    if (acceptor.ReadReady()) { /* TryAccept */ }
    for (auto& peer : peers)
        if (peer.ReadReady())
            while (peer.TryReceive(&view) == shm::ErrorCode::kOk) { /* 处理 */ }
}
```

## 连接与握手

- `Acceptor::Open(Endpoint)` 创建监听入口；已有路径不被替换。关闭时核对路径 inode，避免删除被其他对象替换的路径。
- `Acceptor::TryAccept(Connection&)` 取一个连接并开始握手，没有连接时返回 `kWouldBlock`。每个被接受的连接有独立的非阻塞握手和总期限，慢客户端不阻塞其他 accept。
- `Connection::Connect(Endpoint)` 发起非阻塞连接。连接就绪后交换四个 256 字节的 tagged SCM_RIGHTS 记录，保留短读短写进度；默认握手期限 5 秒，可通过 `ConnectionOptions` 设置。
- 握手完成后 socket 只用于发现对端退出：读到 EOF 返回 `kPeerClosed`，读到数据属于协议违规（`kProtocol`）。
- `SetBusyPolling(true)` 让本端持续轮询，对端随即不再写通知 eventfd。开启后不能退回 poll 等待，需要恢复请重新建连。

## 批量数据面

```cpp
std::array<shm::MessageView, 256> views;
std::size_t count = 0;
const auto ec = peer.TryReceiveBatch(views.data(), views.size(), &count);
if (ec == shm::ErrorCode::kOk)
    for (std::size_t i = 0; i < count; ++i)
        use(views[i].bytes);
```

一次 `Peek` 获得连续视图，在其中逐帧解析并填充数组，最后批量推进读游标；非镜像环尾跨段时只线性化本次视图。每条消息没有 operation 分配、没有完成排队、没有回调续接。

| 接口 | 返回值 | 语义 |
|---|---|---|
| `TryReceive(view*)` | `ErrorCode` | 一条消息；`kWouldBlock` 表示环空 |
| `TryReceiveBatch(views, max, count*)` | `ErrorCode` + 条数 | 批量收割，一次 `CommitRead`；`max` 由数组容量决定 |
| `TrySend(ConstBuffer)` / `TrySend(const T&)` | `ErrorCode` | 非阻塞发送一条；`kWouldBlock` 表示环满 |
| `TrySendMessages(payloads, count, committed*)` | `ErrorCode` + 已提交条数 | 一次编码多帧，只发布一次写位置 |

### 批量发送与队列收割

IO 线程可以把收割到的视图直接交给 `TrySendMessages`，无需逐条发布。调用方必须保留重试位置：

```cpp
template <class Proto>
shm::ErrorCode flush_pending(shm::Connection& peer, const Proto* const* messages,
                             std::size_t count, std::size_t& next) noexcept
{
    if (next > count || (!messages && count))
        return shm::ErrorCode::kInvalidArgument;
    std::size_t committed = 0;
    const auto ec = peer.TrySendMessages(
        shm::ProtobufMessageCodec<Proto>{}, messages ? messages + next : messages, count - next, &committed);
    next += committed;  // 即使 ec 非 kOk，已提交前缀也不能重发。
    return ec;
}
```

- `committed` 每次先清零，返回时精确表示完整发布的消息前缀长度。`kOk` 表示本批全部提交；`kWouldBlock` 表示环空间不足，调用方保存 `[committed, count)`，稍后重试。读位置快照是保守的，重试会获取新快照。
- 参数、消息长度或 codec 编码错误停止当前批次；丢弃失败帧，发布前面的完整帧，返回错误码，连接仍可使用。`kNoMemory` 同样保留前缀和可恢复连接。序号只为已提交消息递增。
- 通知失败优先返回通知错误并关闭连接，此时 `committed` 仍可能非零。它表示已发布到共享内存，不表示已收到对端确认。
- 空批次是 `kOk` 的无操作，允许空指针；不分配、不发布、不通知，也不要求连接已建立。第一条消息直到本批发布才对对端可见。

POD 使用 `PodMessageCodec<T>`，类型通过 `SHM_IPC_REGISTER_POD` 注册。`ProtobufMessageCodec<T>` 使用 `ByteSizeLong` 和 `SerializeToArray` 直接序列化到 ring 中的预留空间。codec 只负责编解码，不能重入连接管理或收发。

## 边界

旧的 `IoContext` / `Executor` / `SteadyTimer` 与全部 `Async*` 回调接口已于 2026-12-04 删除：它们是 Asio 风格的 completion 模型，需要完成队列、操作对象与引用计数才能保证"恰好一次完成"，而本机 IPC 的连接数用不上这套机制。

复用 RingBuf、镜像映射与通知协议；共用 memfd 验证和消息头定义。API 每方向使用默认 8MiB 环，消息帧为 `[MsgHeader 8B][payload]`，与低层 `RingChannel` 加帧层（`Send` / `FrameReader`）互通，`test_connection` 的裸通道互通用例已验证。

## 验证与性能

```sh
./build/test_reactor      # Reactor/Channel 的 readiness 语义
./build/test_connection   # 握手、超时、背压、对端退出、路径归属、裸通道互通
```

`./build.sh --test` 可一次运行全部测试。基准用 `bench_reactor_server` / `bench_reactor_echo`（1KiB 随机 batch），调用方式见 [bench.md](../bench/bench.md)，归档结果见 `bench/results/`。
