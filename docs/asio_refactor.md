# 异步控制面与批量数据面

仓库只保留一套上层公共接口：`shm::IoContext`、`Executor`、`ExecutorWorkGuard`、`SteadyTimer`、`Endpoint`、`Acceptor` 和 `Connection`，连接、接受、定时器使用异步完成语义；数据面使用持续消息订阅和批量收割。公共入口为 `<shm_ipc/async.hpp>`；保持 C++17、Linux、header-only，不依赖 Boost，也不要求协程。

## 分层与职责

```mermaid
flowchart TB
    Application[业务 session / POD / Protobuf] --> Connection[Connection：异步连接与消息收发]
    Acceptor[Acceptor：监听及并行接受] --> Connection
    Timer[SteadyTimer：截止时间与取消] --> Context[IoContext：完成队列与 Executor]
    Connection --> Context
    Context --> Reactor[detail/Reactor：就绪监听与稳定注册身份]
    Reactor --> Channel[detail/Channel：单个 fd 的事件集与就绪回调]
    Connection --> State[detail/ConnectionState：握手、背压、生命周期]
    State --> Ops[detail/operations.hpp：具名回调操作]
    State --> Exchange[detail/FdExchange：非阻塞 SCM_RIGHTS]
    State --> Ring[现有 RingChannel / RingBuf]
```

控制面使用一次操作的完成结果；数据面通过 `StartReceive` 一次注册持续回调，在收割循环内连续处理消息，不为每条消息创建完成操作。codec 是值策略，传输不再依赖 `std::any`、TCP 接口、业务心跳或上下文。

回调类型擦除全仓库只出现在两处：就绪回调由 `detail::Channel` 的 `Bind` / `BindProbe` 完成（对标 muduo 的 `Channel`），完成回调由 `detail/operations.hpp` 的 `ConnectHandler` / `ReadHandler` / `WriteHandler` / `StreamHandler` 与 `io_context.hpp` 的 `WaitHandler` / `PostedHandler` 承担（对标 muduo 的 `Callbacks.h`）。两者保存的都是普通函数指针而不是虚函数，`IoContext` / `Acceptor` / `Connection` / `SteadyTimer` 的公共接口只做校验、创建和注册，不再在函数内声明 operation 类型。

`Reactor` 只负责就绪分发，按注册身份快照查找对象；回调删除监听、销毁对象或复用 fd，不会分发到旧对象地址。`IoContext` 独立管理完成队列和操作存储。单线程 I/O 的完成队列与操作池无需锁；跨线程 `Post()` 使用独立队列和非阻塞 eventfd 唤醒。

## 可运行示例

```sh
cmake -S . -B build-async -DCMAKE_BUILD_TYPE=Release
cmake --build build-async --target async_echo_server async_echo_client
./build-async/async_echo_server /tmp/shm-async-echo.socket
# 在另一个终端运行：
./build-async/async_echo_client /tmp/shm-async-echo.socket 10000
```

[服务端](../src/async_echo_server.cpp)使用四个独立 session，并行接受及握手；收到借用视图后通过同步非阻塞 `TrySend` 回显；背压时暂停未消费的帧，由定时器恢复后重试。[客户端](../src/async_echo_client.cpp)展示 POD 消息、错误处理与持续请求/回复。两者均以 `-fno-exceptions` 编译。

## 执行与完成契约

- 同一 context 同时只能有一个线程调用 `Run()`。发起连接、收发、定时器操作，以及取消、关闭，均在所属执行线程调用。`Post()`、`Stop()` 和 work guard 的 `Reset()` 可以跨线程调用。
- context 必须比 I/O 对象、Executor、work guard 和并发调用存活更久。连接可移动，操作持有其内部状态的引用；Acceptor 和 timer 固定在所属 context 中，不可复制或移动。
- 发起函数返回非 `kOk` 时，操作未被接受，不产生完成回调。参数、内存或初始化错误在此检查。
- 控制面异步操作返回 `kOk` 后，有且仅有一次完成。消息订阅则有零次或多次正常消息回调，以及一次结束通知。`StartReceive` 和 `ResumeReceive` 不内联交付消息；正常消息由 Reactor/probe 的收割循环直接调用回调。
- `Cancel()` 将尚未完成的操作以 `kCancelled` 排队完成。已经完成并排队的结果保持不变；取消与成功不能重复完成同一操作。
- `Close()` 取消未结束的操作，释放监听和 socket。已排队接收的视图由操作引用保持到完成回调返回，避免关闭或移动连接造成悬垂指针。
- handler 必须可不抛异常地构造、移动、销毁及调用；编译期检查。标准大小的 I/O 操作复用固定大小的存储块，大操作和跨线程 post 使用 `new (std::nothrow)`。失败返回 `kNoMemory`，不通过捕获异常转换。
- 控制完成队列每轮最多分发256个操作。数据面默认每轮最多处理256条消息，每个连续视图批量 `CommitRead` 一次；预算用尽后立即给控制 fd 和定时器处理机会，不经过逐消息完成队列。`ReceiveOptions.max_messages_per_turn=0` 可选择无消息数预算的受控收割。

`Run()` 在没有未完成操作和 work guard 时返回并进入 stopped 状态。再次运行前调用并检查 `Restart()`；`Stop()` 请求退出，不等同于取消。work guard 保持运行线程等待未来的投递：

```cpp
shm::IoContext context;
auto guard = shm::MakeWorkGuard(context.GetExecutor());
// 其他线程可 post；最后一个投递完成后 reset guard，并检查返回值。
```

## 连接与定时器

- `Acceptor::Open(Endpoint)` 创建监听入口；已有路径不被替换。关闭时核对路径 inode，避免删除被其他对象替换的路径。
- `AsyncAccept(Connection&, handler)` 允许多个目标连接同时等待。每个已接受连接有独立的非阻塞握手和总期限；慢客户端不阻塞其他接受操作或定时器。
- `Connection::AsyncConnect(Endpoint, handler)` 不等待 poll 或 fd 交换完成。连接就绪后继续交换四个256字节的 tagged SCM_RIGHTS 记录，保留短读短写进度；默认握手期限5秒，可通过 `ConnectionOptions` 设置。
- `SteadyTimer::ExpiresAfter` / `ExpiresAt` 取消旧等待并设置单调时钟截止时间；`AsyncWait(handler)` 发起一次等待。业务回调只收到 `ErrorCode`，不接触 timerfd。一个 timer 同时支持一个未完成等待。
- busy/eventfd 由 `context.SetBusyPolling()` 配置，须在启动操作前调用；busy 模式仍处理控制 fd 和 deadline。

## 批量数据面

```cpp
const auto ec = peer.StartReceive(
    [&](shm::ErrorCode result, shm::MessageView message) noexcept -> shm::ErrorCode {
        if (result != shm::ErrorCode::kOk) {
            // 处理唯一一次结束通知；已处理的错误返回 kOk。
            return shm::ErrorCode::kOk;
        }
        return peer.TrySend(message.bytes); // 回显；源数据在返回前已复制。
    });
if (ec != shm::ErrorCode::kOk) {
    return ec;
}
```

正常消息直接在循环中调用 handler，每条消息没有 operation 分配、完成排队、work计数更新或回调续接。一次 Peek 获得连续视图，在其中逐帧解析并处理，最后批量推进读游标；非镜像环尾跨段时只线性化本次视图。

| 接口 | 回调或返回值 | 语义 |
|---|---|---|
| `StartReceive(handler, options)` | `ErrorCode handler(ErrorCode, MessageView)` | 一次注册，持续收割；视图只在当前回调期间有效 |
| `StartReceive(value, handler, options)` | `ErrorCode handler(ErrorCode, const T&)` | POD对象跨消息复用，回调内查看当前消息 |
| `StartReceive(codec, value, handler, options)` | 同上 | decoder作为值策略，只在正常消息上执行 |
| `PauseReceive()` | `ErrorCode` | 暂停后续交付；当前回调返回kOk时当前帧仍被消费 |
| `ResumeReceive()` | `ErrorCode` | 恢复持续交付，不内联调用消息回调 |
| `StopReceive()` | 无失败返回 | 结束订阅，排队一次kCancelled通知，连接可以继续使用 |
| `TrySend` / `TrySendMessage` | `ErrorCode` | 同步非阻塞；返回kOk后源数据可复用 |
| `TrySendMessages(messages, count, committed)` | `ErrorCode`＋已提交消息数 | POD 数组或消息指针数组，一批只发布一次写位置 |
| `TrySendMessages(codec, messages, count, committed)` | 同上 | 自定义 codec / Protobuf，支持队列中分别持有的消息对象 |

### 批量发送与队列收割

IO 线程可以把收割的 PB 对象指针直接交给 `TrySendMessages`，无需复制 PB 对象或逐条创建异步发送操作。下面的辅助函数保留重试位置；调用方必须检查它返回的错误码：

```cpp
template <class Proto>
shm::ErrorCode flush_pending(shm::Connection& peer, const Proto* const* messages,
                             std::size_t count, std::size_t& next) noexcept
{
    if (next > count || (!messages && count))
        return shm::ErrorCode::kInvalidArgument;
    std::size_t committed = 0;
    const auto ec = peer.TrySendMessages(
        shm::ProtobufMessageCodec<Proto>{}, messages ? messages + next : messages,
        count - next, committed);
    next += committed; // 即使 ec 非 kOk，已提交前缀也不能重发。
    return ec;
}
```

- `messages` 可为连续 `T` 数组或 `T*` / `const T*` 指针数组。数组及对象在本次同步调用期间保持有效；接口不保留对象、不转移所有权。codec 不得重入连接或 context 管理，也不得修改消息数组或连接状态。
- 只创建一个栈上操作，快照一次环的可写空间，连续编码多帧，最后发布一次写位置、检查一次是否需要通知。镜像映射直接编码入环；普通映射跨尾时按已有单帧路径暂存后写入，分配失败返回 `kNoMemory`。
- `committed` 每次先清零，返回时精确表示完整发布的消息前缀长度。`kOk` 表示本批全部提交；`kWouldBlock` 表示环空间不足或已有未完成发送，调用方保存 `[committed, count)`，稍后重试。读位置快照是保守的，重试会获取新快照。
- 参数、消息长度或 codec 编码错误停止当前批次；丢弃失败帧，发布前面的完整帧，返回错误码，连接仍可使用。`kNoMemory` 同样保留前缀和可恢复连接。序号只为已提交消息递增。
- 通知失败优先返回通知错误并关闭连接，此时 `committed` 仍可能非零。它表示已发布到共享内存，不表示已收到对端确认；这些消息不能直接作为未发送消息重试。
- 空批次是 `kOk` 的无操作，允许空指针；不分配操作、不发布、不通知，也不要求连接已建立。第一条消息直到本批发布才对对端可见，因此调用方应限制一次收割的数量或处理时间预算。

handler正常返回 `kOk` 表示消费当前消息。返回 `kWouldBlock` 表示消息尚未处理，不消费当前帧并暂停；显式resume后重新交付同一帧，因此不能先完成业务副作用再返回WouldBlock。返回其他错误会关闭连接并交付一次终止通知。

持久订阅与单次异步接收互斥。消息回调不能重入接收或替换正在执行的订阅；可以发送、暂停、结束订阅或关闭连接。关闭或移动/销毁连接时，订阅状态引用保证当前回调内的视图有效，批量提交和终止通知仍安全收尾。handler捕获的应用对象必须保持到结束通知完成。

`ReadableBytes()` / `WritableBytes()` 可查询当前环中的可读量与可写量。示例使用定时器处理背压恢复；一般应用也可以从自己的控制事件中调用resume。

`AsyncSend`、`AsyncReceive` 和 `AsyncReceiveMessage` 保留为单次操作的兼容接口，但数据热路径和默认示例不再使用逐消息完成。它们原有的源/目标缓冲区保持到完成回调、一个未完成发送及一个未完成接收的约定保持不变。持久回调里的借用视图不能在返回后继续用于异步发送，应使用 `TrySend` 或自己的拥有型缓冲区。

POD 使用 `PodMessageCodec<T>`，类型通过既有 `SHM_IPC_REGISTER_POD` 注册。`ProtobufMessageCodec<T>` 使用 `ByteSizeLong` 和 `SerializeToArray` 直接序列化到 ring 中的预留空间；Protobuf 解析由应用处理借用视图并检查返回值。第三方消息内部的分配策略不由传输层接管，也不能通过异常捕获伪装成可恢复的分配。

codec 只负责编解码，不能重入连接管理、收发或替换正在使用的配置。

## 边界

旧 `EventLoop`、`ShmServer`、`ShmAsyncClient`、`ShmClient` 及 `comm` 接口已连同其示例、测试和基准一并删除；`bench/results/` 下涉及旧接口的目录只是历史记录。

复用 RingBuf、镜像映射与通知协议；共用 memfd 验证和消息头定义。API 每方向使用默认 8MiB 环，消息帧为 `[MsgHeader 8B][payload]`，与低层 `RingChannel` 加帧层（`Send` / `FrameReader`）互通，`test_async_connection` 的裸通道互通用例已验证。

## 验证与性能

```sh
./build-async/test_async_context
./build-async/test_async_connection
./build-async/test_batched_receive
./build-async/test_async_protobuf  # 安装 Protobuf 时生成
```

覆盖：延迟且恰好一次完成、停止/恢复、跨线程投递、定时器公平性、取消与销毁、内存失败恢复、并行慢握手、满环背压、强制非镜像回绕、借用视图关闭后的有效期、裸通道互通、错误 memfd 尺寸，以及 fd/mmap 恢复。`./build.sh --test` 可一次运行全部测试。

所有新测试与示例禁止异常；ASan/UBSan 验证及配对结果见 2026-11-30 混合模式验证记录（结果目录已归档至 git 历史 `66d24b78`）。原始逐消息完成原型保存在前一提交及其归档中。

`bench_async_server` / `bench_async_echo` 提供 1KiB 随机 batch 基准。基准服务端与客户端均使用持久订阅和批量提交；发送使用同步非阻塞快路径，控制事件用于背压恢复。调用方式见 [bench.md](../bench/bench.md)，归档结果见 `bench/results/`。
