# readiness 控制面与批量数据面

> 一句话：Reactor 只负责回答“哪些 fd 就绪了”，握手、收发和批量收割都由调用方驱动。
>
> 读完你能得到什么：理解 Reactor、Channel、Acceptor、Connection 的职责边界；
> 看懂事件驱动循环、零拷贝发送和批量收割如何配合。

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
| `ReserveSend(len, slot*)` / `CommitSend()` | `ErrorCode` | 零拷贝发送：直接写进环内预留空间，省掉一次 memcpy |
| `CommitSendDeferred()` | `ErrorCode` | 只提交不发布；整批后 `NotifyPeer()` 一次发布并通知 |
| `TrySendMessages(payloads, count, committed*)` | `ErrorCode` + 已提交条数 | 一次编码多帧，只发布一次写位置 |

### 零拷贝发送

`TrySend` 的路径是"调用方缓冲区 → memcpy → 环"，数据被遍历两次（序列化一次、拷贝一次）。
如果序列化本身就能直接写进目标地址（protobuf 的 `SerializeToArray`、`std::memcpy` 到结构体），
可以改为预留环内空间后直接写入，只遍历一次：

```cpp
shm::MutableBuffer slot;
if (peer.ReserveSend(1024, &slot) == shm::ErrorCode::kOk)
{
    SerializeToArray(static_cast<char*>(slot.data), 1024);  // 直接写进共享内存
    peer.CommitSend();
}
```

- 帧头在 `ReserveSend` 时写入；发布之前（`CommitSend()`，或 `CommitSendDeferred()`
  之后的 `NotifyPeer()`）整帧对对端不可见。
- 预留期间写位置被占用：再次 `ReserveSend` 或调用 `TrySend` / `TrySendMessages` 都返回 `kWouldBlock`。
- `CancelSend()` 放弃预留且不发布任何数据；`Close()` 与移动都会丢弃未提交的预留。
- 非镜像映射下帧跨越环尾时无法连续预留，返回 `kWouldBlock`，此时应改用 `TrySend`。

多帧批量发布：逐帧 `CommitSendDeferred()` 只推进写位置，整批写完后调用一次
`NotifyPeer()`，用单次 `write_pos` release store 发布整批，再写一次通知 eventfd。
单帧场景直接用 `CommitSend()`，它等价于 `CommitSendDeferred()` + `NotifyPeer()`。

实测（单进程回环，含一次完整往返；编码函数为同一份 `noinline` 代码，仅输出目的地不同）：

| payload | 编码到本地 + `TrySend` | 直接编码到环内 | 提速 |
|---|---:|---:|---:|
| 1 KiB | 1,253 ns | 1,205 ns | +3.8% |
| 4 KiB | 2,463 ns | 2,335 ns | +5.2% |
| 8 KiB | 4,314 ns | 3,898 ns | **+9.6%** |
| 16 KiB | 7,906 ns | 6,960 ns | +12.0% |
| 32 KiB | 15,550 ns | 13,344 ns | +14.2% |
| 64 KiB | 30,099 ns | 25,447 ns | +15.5% |
| 128 KiB | 59,087 ns | 49,441 ns | **+16.3%** |

收益随消息增大而增大并在 16% 附近饱和。原因是两条路径**触碰数据的次数**不同：
编码到本地再 `TrySend` 会遍历 3 次（编码写本地、memcpy 读本地、memcpy 写环），
直接编码到环内只遍历 1 次，省掉 2 次。省下的成本正比于消息大小，与是否使用
memcpy 无关。

缓存层级是二级放大器而非开关：消息装得进 L1d（本机 32 KiB）时，本地缓冲区一直在
L1 里，多触碰一次只花 L1 带宽——按"2 次 cache 热 memcpy ÷ 往返总时间"预测 1 KiB
可省 3.7%，实测 3.8%，完全吻合；消息超过 L1 后，memcpy 回读本地缓冲区要走 L2/L3，
单价上升，实测因此超出该模型（8 KiB 为 2.1 倍，64 KiB 为 1.7 倍）。

两个前提：
- **数据已经在内存里时没有收益**：此时仍需 `memcpy` 进预留空间，与 `TrySend` 无差别
  （实测 −1% / 0%，都在噪声内）。
- **只有当序列化能直接写进目标地址时才有收益**（protobuf 的 `SerializeToArray`、
  边计算边输出、或直接把结构体写进环）。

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

- `committed` 每次先清零，返回时精确表示完整发布的消息前缀长度。`kOk` 表示本批全部提交；`kWouldBlock` 表示环空间不足，调用方保存 `[committed, count)`，稍后重试。读位置快照是保守的；写侧只在环看似过半时才重新读取对端读位置，环满时的重试会拿到新快照。
- 参数、消息长度或 codec 编码错误停止当前批次；丢弃失败帧，发布前面的完整帧，返回错误码，连接仍可使用。`kNoMemory` 同样保留前缀和可恢复连接。序号只为已提交消息递增。
- 通知失败优先返回通知错误并关闭连接，此时 `committed` 仍可能非零。它表示已发布到共享内存，不表示已收到对端确认。
- 空批次是 `kOk` 的无操作，允许空指针；不分配、不发布、不通知，也不要求连接已建立。第一条消息直到本批发布才对对端可见。

POD 使用 `PodMessageCodec<T>`，类型通过 `SHM_IPC_REGISTER_POD` 注册。`ProtobufMessageCodec<T>` 使用 `ByteSizeLong` 和 `SerializeToArray` 直接序列化到 ring 中的预留空间。codec 只负责编解码，不能重入连接管理或收发。

## 边界

控制面只提供 readiness 语义：没有回调、没有完成队列、没有操作对象，因此也不需要引用计数与"恰好一次完成"的收尾路径。本机 IPC 的连接数用不上 completion 模型那套机制。

复用 RingBuf、镜像映射与通知协议；共用 memfd 验证和消息头定义。API 每方向使用默认 8MiB 环，消息帧为 `[MsgHeader 8B][payload]`，与低层 `RingChannel` 加帧层（`Send` / `FrameReader`）互通，`test_connection` 的裸通道互通用例已验证。

## 验证与性能

```sh
./build/test_reactor      # Reactor/Channel 的 readiness 语义
./build/test_connection   # 握手、超时、背压、对端退出、路径归属、裸通道互通
```

`./build.sh --test` 可一次运行全部测试。基准用 `bench_reactor_server` / `bench_reactor_echo`（1KiB 随机 batch），调用方式见 [bench.md](../bench/bench.md)，归档结果见 `bench/results/`。
