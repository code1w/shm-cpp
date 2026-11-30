# Asio 风格异步接口

本分支已实现 `shm::io_context`、`executor`、`executor_work_guard`、`steady_timer`、`endpoint`、`acceptor` 和 `connection`。新增公共入口为 `<shm_ipc/async.hpp>`；保持 C++17、Linux、header-only，不依赖 Boost，也不要求协程。

## 分层与职责

```mermaid
flowchart TB
    Application[业务 session / POD / Protobuf] --> Connection[connection：异步连接与消息收发]
    Acceptor[acceptor：监听及并行接受] --> Connection
    Timer[steady_timer：截止时间与取消] --> Context[io_context：完成队列与 executor]
    Connection --> Context
    Context --> Reactor[detail/reactor：就绪监听与稳定注册身份]
    Connection --> State[detail/connection_state：握手、背压、生命周期]
    State --> Exchange[detail/fd_exchange：非阻塞 SCM_RIGHTS]
    State --> Channel[现有 RingChannel / RingBuf]
```

业务使用一次操作的完成结果，而不是设置一组全局连接、消息与错误回调。codec 是值策略，传输不再依赖 `std::any`、TCP 接口、业务心跳或上下文。

`reactor` 只负责就绪分发，按注册身份快照查找对象；回调删除监听、销毁对象或复用 fd，不会分发到旧对象地址。`io_context` 独立管理完成队列和操作存储。单线程 I/O 的完成队列与操作池无需锁；跨线程 `post` 使用独立队列和非阻塞 eventfd 唤醒。

## 可运行示例

```sh
cmake -S . -B build-async -DCMAKE_BUILD_TYPE=Release
cmake --build build-async --target async_echo_server async_echo_client
./build-async/async_echo_server /tmp/shm-async-echo.socket
# 在另一个终端运行：
./build-async/async_echo_client /tmp/shm-async-echo.socket 10000
```

[服务端](../src/async_echo_server.cpp)使用四个独立 session，并行接受及握手；收到借用视图后异步回显，发送完成后才开始下一次接收。[客户端](../src/async_echo_client.cpp)展示 POD 消息、错误处理与持续请求/回复。两者均以 `-fno-exceptions` 编译。

## 执行与完成契约

- 同一 context 同时只能有一个线程调用 `run()`。发起连接、收发、定时器操作，以及取消、关闭，均在所属执行线程调用。`post`、`stop` 和 work guard 的 `reset` 可以跨线程调用。
- context 必须比 I/O 对象、executor、work guard 和并发调用存活更久。连接可移动，操作持有其内部状态的引用；acceptor 和 timer 固定在所属 context 中，不可复制或移动。
- 发起函数返回非 `kOk` 时，操作未被接受，不产生完成回调。参数、内存或初始化错误在此检查。
- 返回 `kOk` 后，操作有且仅有一次完成；成功、超时、对端关闭、协议错误、取消都经完成回调交付。即使数据已经可读，回调也不在发起函数里内联执行。
- `cancel()` 将尚未完成的操作以 `kCancelled` 排队完成。已经完成并排队的结果保持不变；取消与成功不能重复完成同一操作。
- `close()` 取消未结束的操作，释放监听和 socket。已排队接收的视图由操作引用保持到完成回调返回，避免关闭或移动连接造成悬垂指针。
- handler 必须可不抛异常地构造、移动、销毁及调用；编译期检查。标准大小的 I/O 操作复用固定大小的存储块，大操作和跨线程 post 使用 `new (std::nothrow)`。失败返回 `kNoMemory`，不通过捕获异常转换。
- 每轮最多连续分发256个完成操作，包括回调发起的续接操作，然后给 reactor 一个处理机会，避免逐消息 poll，也避免续接操作永久饿死定时器。

`run()` 在没有未完成操作和 work guard 时返回并进入 stopped 状态。再次运行前调用并检查 `restart()`；`stop()` 请求退出，不等同于取消。work guard 保持运行线程等待未来的投递：

```cpp
shm::io_context context;
auto guard = shm::make_work_guard(context.get_executor());
// 其他线程可 post；最后一个投递完成后 reset guard，并检查返回值。
```

## 连接与定时器

- `acceptor::open(endpoint)` 创建监听入口；已有路径不被替换。关闭时核对路径 inode，避免删除被其他对象替换的路径。
- `async_accept(connection&, handler)` 允许多个目标连接同时等待。每个已接受连接有独立的非阻塞握手和总期限；慢客户端不阻塞其他接受操作或定时器。
- `connection::async_connect(endpoint, handler)` 不等待 poll 或 fd 交换完成。连接就绪后继续交换四个256字节的 tagged SCM_RIGHTS 记录，保留短读短写进度；默认握手期限5秒，可通过 `connection_options` 设置。
- `steady_timer::expires_after` / `expires_at` 取消旧等待并设置单调时钟截止时间；`async_wait(handler)` 发起一次等待。业务回调只收到 `ErrorCode`，不接触 timerfd。一个 timer 同时支持一个未完成等待。
- busy/eventfd 由 `context.set_busy_polling()` 配置，须在启动操作前调用；busy 模式仍处理控制 fd 和 deadline。

## 缓冲区、消息与 codec

| 接口 | 完成签名或返回值 | 数据生命周期 |
|---|---|---|
| `async_send(const_buffer, handler)` | `handler(ErrorCode, size_t)` | 源字节保持到完成回调 |
| `async_send_message(value, handler)` | `handler(ErrorCode, size_t)` | POD 对象保持到完成回调 |
| `async_send_message(codec, value, handler)` | `handler(ErrorCode, size_t)` | codec 按值存储，对象由调用方持有 |
| `async_receive(mutable_buffer, handler)` | `handler(ErrorCode, size_t)` | 输出缓冲保持到完成回调 |
| `async_receive_message(handler)` | `handler(ErrorCode, message_view)` | 视图有效到下一次成功发起接收或关闭；不能长期缓存 |
| `async_receive_message(value, handler)` | `handler(ErrorCode)` | 将 POD 解码到调用方对象 |
| `try_send` / `try_send_message` | `ErrorCode` | 同步非阻塞，返回后源数据可复用 |

每条连接同时支持一个未完成的异步发送和一个未完成的接收，可双向并行。重复发起同方向异步操作返回 `kInvalidArgument`，不会覆盖已有操作。

异步发送完成表示消息已发布、源数据可复用，不表示对端已经处理或回复。同步 `try_send` 的 `kWouldBlock` 表示未发布消息，可在稍后重试或转入异步等待；它没有完成回调。批量请求可以使用这个路径，避免为每条立即成功的发送分配完成操作。

输出缓冲不足时，`async_receive` 返回 `kSizeMismatch`，不静默截断；该帧在下一次接收或关闭时释放。空消息也有完整的消息边界。

POD 使用 `pod_message_codec<T>`，类型通过既有 `SHM_IPC_REGISTER_POD` 注册。`protobuf_message_codec<T>` 使用 `ByteSizeLong` 和 `SerializeToArray` 直接序列化到 ring 中的预留空间；Protobuf 解析由应用处理借用视图并检查返回值。第三方消息内部的分配策略不由传输层接管，也不能通过异常捕获伪装成可恢复的分配。

codec 只负责编解码，不能重入连接管理、收发或替换正在使用的配置。

## 兼容与边界

旧 `EventLoop`、`ShmServer`、`ShmAsyncClient`、`ShmClient` 及 `comm` 接口保留原行为，旧示例和基准继续可用。新版为新的首选公共接口，旧应用可分阶段迁移。

复用既有 RingBuf、镜像映射与通知协议；只抽取共用的 memfd 验证和消息头定义。新 API 每方向使用默认8MiB环，消息帧为 `[MsgHeader 8B][payload]`。它与既有低层 `RingChannel` 加帧层互通，测试已验证；旧上层 `SimplePodCodec` 的无外层帧格式不同，不能直接混接这两套应用协议。

## 验证与性能

```sh
./build-async/test_async_context
./build-async/test_async_connection
./build-async/test_async_protobuf  # 安装 Protobuf 时生成
```

覆盖：延迟且恰好一次完成、停止/恢复、跨线程投递、定时器公平性、取消与销毁、内存失败恢复、并行慢握手、满环背压、强制非镜像回绕、借用视图关闭后的有效期、旧通道互通、错误 memfd 尺寸，以及 fd/mmap 恢复。

所有新测试与示例禁止异常；ASan/UBSan 验证及原有回归结果见[重构验证记录](../bench/results/2026-11-30_asio_refactor/README.md)。

`bench_async_server` / `bench_async_echo` 提供1KiB随机batch基准。基准服务端使用同步非阻塞发送快路径，遇到背压才异步等待；普通 echo 示例展示完整的异步发送链。新旧 API 帧格式和操作组织不同，比较结果必须结合这些差异解释。
