# shm-cpp

基于共享内存的高性能进程间通信 (IPC) 库，使用无锁 SPSC 字节环形缓冲区实现零拷贝消息传递，支持 4MB 以内任意长度的变长消息。

## 特性

- **无锁 SPSC 字节环形缓冲区** — 单生产者-单消费者，cache-line 对齐，原子操作保证内存序
- **变长消息** — 支持 1 字节到 ~4MB 的任意长度消息，消息在环形缓冲区中紧凑排列，8 字节对齐
- **无需命名共享内存文件** — 通过 `memfd_create` 创建匿名共享内存，无需应用创建 `/dev/shm` 文件或自行挂载 tmpfs；内核使用 shmem/tmpfs 后备机制
- **fd 传递** — 利用 Unix domain socket 的 `SCM_RIGHTS` 在进程间交换 memfd 文件描述符
- **双向通信** — 每个连接包含两个独立环形缓冲区，分别用于收发
- **多客户端** — `Acceptor` 监听 Unix socket，每个被接受的 `Connection` 拥有独立的缓冲区对（backlog 默认 16）
- **编译期可配置** — 环形缓冲区容量为模板参数（默认 8MB），支持编译期特化
- **readiness 接口** — `Reactor` / `Acceptor` / `Connection`：Reactor 报告哪些 fd 就绪，调用方决定做什么；没有回调、没有事件循环、没有完成队列
- **Header-only** — 库部分为纯头文件，通过 CMake INTERFACE target 引入即可使用

## 原理文档

[memfd_create 与 mmap：从内核对象到跨进程共享内存](docs/memfd_create_mmap.md) 深入解释内存文件、虚拟地址/物理页、跨进程引用、缺页、镜像映射和资源回收，并提供可运行的错误码示例。

通道层与帧层的完整技术说明见 [RingChannel 技术文档](docs/ring_channel.md)；busy 轮询的代价与契约见 [shm_busy_poll.md](docs/shm_busy_poll.md)。

## 异步控制面与批量数据面

公共接口是 readiness 模型：`Reactor::Wait` 只把就绪状态写回各 `Channel`，由调用方查询后决定做什么，没有回调、没有事件循环、没有完成队列。数据面通过 `TryReceiveBatch` 批量收割（一次 `Peek`、循环解析、一次 `CommitRead`），`TrySendMessages` 支持 POD / Protobuf 数组或消息指针数组，直接编码多帧后统一发布，并返回已提交前缀长度。连接握手真正非阻塞；POD/Protobuf codec 与传输分离，全部接口使用错误码和不抛异常的存储。

```sh
cmake -S . -B build-async -DCMAKE_BUILD_TYPE=Release
cmake --build build-async --target async_echo_server async_echo_client
./build-async/async_echo_server /tmp/shm-async-echo.socket
# 另一个终端：
./build-async/async_echo_client /tmp/shm-async-echo.socket 10000
```

[接口与生命周期约定](docs/reactor.md)说明缓冲区所有权、握手推进、就绪状态与批量收发语义。仓库只保留这一套上层接口；`ring_channel.hpp` / `codec.hpp` 等裸通道层仍可直接使用（见下文"API 用法"）。

## 系统要求

- Linux (kernel >= 3.17，需要 `memfd_create` 和 `timerfd`)
- C++17 编译器 (GCC 7+ / Clang 5+)
- CMake >= 3.14

## 构建

```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)
```

生成示例 `async_echo_server` / `async_echo_client`，基准 `bench_async_server` / `bench_async_echo` / `bench_shm` / `bench_socket` / `bench_batch` / `bench_codec`，以及 `test_*` 测试程序（找到 `3rd/protobuf` 时额外生成 proto 相关目标）。`./build.sh` 一键构建，`./build.sh --test` 构建并运行全部测试。

## 通道版本与边界保证

通道通知使用非阻塞 eventfd（`EFD_NONBLOCK | EFD_CLOEXEC`），握手标签为 `kEventfd`。已放弃 Unix datagram socketpair 通知方案；使用该方案的旧客户端和服务端需要同步升级。`NotifyReadFd()` 用于 poll，`RingChannel::DrainNotify()` 一次读取合并计数，返回值不能视为消息数。

共享 eventfd 通过 SCM_RIGHTS 传递，两端共享其 file status flags。通信双方必须保持 `O_NONBLOCK`，不得通过 `F_SETFL` 清除该属性；握手只校验当时的属性，不提供握手后对端改属性的隔离。此版本采用遵守协议的可信对端模型。`shm::Connection` 的接收路径对每段连续可读快照解析全部完整帧，一次 `TryReceiveBatch` 最多填充调用方给的数组；`reader_wait` 按需通知继续保留，busy 轮询模式下读方不睡眠。

握手由 `Acceptor::TryAccept` / `Connection::Connect` 发起，每条连接独立执行并受 `ConnectionOptions::handshake_timeout`（默认 5 秒）约束；握手由就绪驱动，每次 socket 就绪调用一次 `Progress()`，`HandshakeDone()` 为 true 后即可收发。

边界回归由 `./build/test_async_connection`、`./build/test_batched_receive`、`./build/test_batched_send` 覆盖握手超时、错误 memfd 尺寸、满环背压、借用视图有效期与裸通道互通。可通过 `-DSHM_IPC_SANITIZE=address,undefined` 构建 sanitizer 检查。

## 连接调用约定

`shm::Connection` 是可移动的连接对象：析构即关闭。收发都是非阻塞的，环空或环满返回 `kWouldBlock`，由调用方决定重试还是等待 `Reactor::Wait`。借用视图只在下一次 `TryReceive` 之前有效。连接内部的 `Channel` 是侵入式注册对象，移动会自动从 Reactor 注销，放进会扩容移动元素的容器后必须重新 `Attach`。

`TrySendMessage` / `TrySendMessages` 是同步非阻塞快路径：`kWouldBlock` 表示环空间不足或已有未完成发送，批量接口通过 `committed` 返回已提交前缀，已提交的消息不能重发。codec 只负责编解码，不能调用连接管理或收发方法。

## 快速开始

终端 1 — 启动服务端（第二个参数 `1` 开启 busy 轮询）：

```bash
./build/async_echo_server /tmp/shm-async-echo.socket 1
```

终端 2 — 启动客户端，收发 10000 条 `AsyncEchoMessage` 后自动退出：

```bash
./build/async_echo_client /tmp/shm-async-echo.socket 10000
```

客户端发送带序号的 POD 消息，服务端原样回显，客户端校验后打印 `completed N echo RPCs`。

## 项目结构

```
shm-cpp/
├── CMakeLists.txt / build.sh
├── include/shm_ipc/
│   ├── reactor.hpp           # readiness 多路复用（Channel + Reactor）
│   ├── io_context.hpp        # 完成队列、Executor、busy 轮询
│   ├── acceptor.hpp / connection.hpp / steady_timer.hpp / endpoint.hpp
│   ├── message_codec.hpp     # PodMessageCodec<T> / ProtobufMessageCodec<T>
│   ├── ring_channel.hpp      # 双向环形缓冲区通道 + fd 握手 + eventfd 通知
│   ├── ringbuf.hpp           # 字节环形缓冲区（变长消息，模板化容量）
│   ├── codec.hpp / frame_reader.hpp / message_header.hpp   # 帧层
│   └── common.hpp            # RAII 封装 (UniqueFd, MmapRegion) 和 fd 传递工具
├── src/                      # async_echo_server / async_echo_client
├── bench/                    # 基准程序与归档结果
└── test/                     # assert 风格测试，无测试框架
```

## 架构

### 通信流程

```
  客户端 (client)                          服务端 (server)
  ──────────────                          ──────────────
  1. 创建 memfd (client→server ring)
  2. connect() ──────────────────────────→ accept()
  3. FdExchange.send(memfd) ────────→ FdExchange.receive() → mmap
  4. receive() ←─────────────────────── send(memfd)  ← 创建 memfd (server→client ring)
     ↓ mmap
  ═══════════════ 双向通道建立完成 ═══════════════════

  5. Send() → 环形缓冲区 ──(shm)──→ FrameReader::TryRecv()   # client→server 数据流
     write(eventfd) 通知 ──────────────────→                 # 唤醒读端
  6. TryRecv()  ←──(shm)── 环形缓冲区 ← Send()          # server→client 数据流
                 ←──────────────────── write(eventfd) 通知   # 唤醒读端
  7. shutdown(socket) ──────────────────────→ 断开 + 清理     # 关闭连接
```

### 共享内存布局

每个环形缓冲区在共享内存中的布局（默认 Capacity = 8MB）：

```
偏移量    内容
──────────────────────────────────────────────
0x000     RingHeader (128 字节，cache-line 对齐)
            ├─ write_pos (atomic u64)       写入字节偏移（单调递增）
            ├─ _pad1[56]                    cache-line 隔离
            ├─ read_pos  (atomic u64)       读取字节偏移（单调递增）
            └─ _pad2[56]

0x080     数据区 (Capacity 字节的连续字节环形缓冲区)
            消息在数据区中紧凑排列，按 8 字节对齐：

            ┌──────────┬──────────┬─────────────────────┬───────┐
            │ len (u32)│ seq (u32)│ payload (len 字节)  │ pad   │
            │ 数据长度  │ 序列号   │ 变长载荷 (0~4MB)     │ 对齐  │
            └──────────┴──────────┴─────────────────────┴───────┘

            当数据区尾部空间不足以容纳完整消息帧时，写入哨兵
            (len = UINT32_MAX) 标记"跳转到数据区起始位置"。
```

默认配置下 (`Capacity = 8MB`)：
- 每个环形缓冲区共享内存大小：`sizeof(RingHeader) + Capacity` = 8,388,736 字节
- 单条消息最大载荷：`Capacity / 2 - 8` = 4,194,296 字节 (~4MB)
- 每个双向通道使用 2 个环形缓冲区 = ~16MB 共享内存

### 核心组件

| 组件 | 头文件 | 说明 |
|------|--------|------|
| `RingBuf<Capacity>` | `ringbuf.hpp` | 无锁字节环形缓冲区，Capacity 为数据区大小（2 的幂，默认 8MB） |
| `RingChannel<Capacity>` | `ring_channel.hpp` | 封装一对 RingBuf + memfd 创建 + fd 交换握手 |
| `Reactor` / `Acceptor` / `Connection` | `reactor.hpp` 等 | readiness 控制面：poll 驱动的就绪分发、非阻塞握手、批量收割与批量发布 |
| `UniqueFd` | `common.hpp` | RAII 文件描述符 |
| `MmapRegion` | `common.hpp` | RAII mmap 映射区 |
| `FdExchange` | `detail/fd_exchange.hpp` | 握手用的 256 字节 tagged `SCM_RIGHTS` 记录收发（同步/增量握手共用） |

## API 用法

### 自定义环形缓冲区容量

```cpp
#include <shm_ipc/ring_channel.hpp>
#include <shm_ipc/codec.hpp>
#include <shm_ipc/frame_reader.hpp>

// 16MB 容量（单条消息最大 = kMaxWriteSize ≈ 8MB）
using LargeChannel = shm::RingChannel<16 * 1024 * 1024>;

// socket_fd 为已连接的 Unix socket；两端必须使用相同 Capacity 并选择不同角色
LargeChannel ch;
const auto ec = LargeChannel::CreateRingChannel(socket_fd, shm::ChannelRole::kClient, &ch);

// 发送变长消息：帧层加 [MsgHeader 8B]，写不下返回 -1
shm::Send(ch, data, len, seq);

// 零拷贝读取：TryRecv 直接给出环内指针，下一次 TryRecv 或析构时提交读游标
shm::FrameReader reader;
const void* payload = nullptr;
uint32_t len = 0;
if (reader.TryRecv(ch, &payload, &len) == 0)
{
    // 使用 payload[0..len)，不要保存该指针
}

// 查询状态
ch.Readable();                       // 读端已使用字节数
ch.WritableBytes();                  // 写端剩余字节数
LargeChannel::kMaxWriteSize;         // 编译期常量：单条消息最大载荷
```

### 使用 readiness 接口

```cpp
#include <shm_ipc/acceptor.hpp>
#include <shm_ipc/reactor.hpp>

shm::Reactor reactor;
shm::Acceptor acceptor;
const auto listened = acceptor.Open(shm::Endpoint("/tmp/shm-echo.socket"));
acceptor.Attach(reactor);

std::deque<shm::Connection> peers;   // deque 不会移动已有元素，Channel 的注册地址保持稳定
while (running)
{
    reactor.Wait(-1);                // 阻塞到任一 fd 就绪
    if (acceptor.ReadReady())
    {
        shm::Connection peer;
        if (acceptor.TryAccept(&peer) == shm::ErrorCode::kOk)
        {
            peer.Attach(reactor);
            peers.push_back(std::move(peer));
        }
    }
    for (auto& peer : peers)
    {
        if (!peer.HandshakeDone())
        {
            peer.Progress();         // 握手由就绪驱动，每次就绪推进一次
            continue;
        }
        if (!peer.ReadReady())
            continue;
        std::array<shm::MessageView, 256> views;
        std::size_t count = 0;
        if (peer.TryReceiveBatch(views.data(), views.size(), &count) == shm::ErrorCode::kOk)
            for (std::size_t i = 0; i < count; ++i)
                peer.TrySend(views[i].bytes);   // echo
    }
}
```

客户端：

```cpp
shm::Reactor reactor;
shm::Connection peer;
const auto connected = peer.Connect(shm::Endpoint("/tmp/shm-echo.socket"));
peer.Attach(reactor);
while (!peer.HandshakeDone())
{
    peer.Progress();
    reactor.Wait(1);
}

peer.TrySend(shm::Buffer(payload, size));
shm::MessageView view;
if (peer.TryReceive(&view) == shm::ErrorCode::kOk)
    use(view.bytes);
```

### 直接使用环形缓冲区

```cpp
#include <shm_ipc/ringbuf.hpp>

// 默认 8MB 容量
using Ring = shm::RingBuf<>;

void *shm = /* mmap 得到的共享内存指针，大小 >= Ring::kShmSize */;
Ring::init(shm);

// 写入变长消息
Ring::try_write(shm, "hello", 6, /*seq=*/1);

// 写入大消息（最大 Ring::max_msg_size ≈ 4MB）
std::vector<char> big_data(4 * 1024 * 1024, 'X');
Ring::try_write(shm, big_data.data(), big_data.size(), /*seq=*/2);

// 读取
auto buf = std::make_unique<char[]>(Ring::max_msg_size);
uint32_t len, seq;
Ring::try_read(shm, buf.get(), &len, &seq);
```

## 设计决策

| 决策 | 理由 |
|------|------|
| 字节环形缓冲区而非固定槽位 | 支持 1B~4MB 变长消息，小消息不浪费空间，大消息不需要分片 |
| 8 字节对齐 + 哨兵换行 | 保证 `MsgHeader` 始终可原子读写，哨兵标记让读端跳过尾部碎片，避免消息跨缓冲区边界 |
| 单消息上限 = Capacity/2 | 保证写入时无论物理偏移在何处，要么能直接写入，要么写哨兵后从头写入一定有足够空间 |
| SPSC 而非 MPMC | 每个连接方向只有一个生产者和一个消费者，SPSC 不需要 CAS 循环，延迟更低 |
| `memfd_create` 而非 `shm_open` | 匿名内存，无需管理 `/dev/shm` 下的文件生命周期 |
| `timerfd` 而非 `SIGALRM` | timerfd 是普通 fd，可以和 socket fd 一起放入 poll；SIGALRM 是进程全局的，无法为每个客户端独立计时 |
| eventfd 按需通知 | 仅在读方准备睡眠时唤醒，计数自动合并；避免频繁 socket 消息排队 |
| Header-only 库 | 代码量小，全部为模板/inline，避免链接复杂度 |
| `poll` 而非 `epoll` | 连接数不超过 16，poll 更简单且性能差异可忽略 |

## 许可证

MIT
