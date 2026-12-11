# RingChannel 技术文档

> 一句话：`RingChannel` 把两条共享内存环（每个方向一条）、memfd 创建与映射、
> SCM_RIGHTS fd 交换和 eventfd 通知组合成一条双向通道。
>
> 读完你能得到什么：
> - 说清一条连接由哪些对象组成，握手交换了什么；
> - 理解 RingBuf 的 SPSC 位置协议、镜像映射和批量写入；
> - 知道 eventfd 只负责唤醒，以及 `write_pos`/`read_pos` 为什么必须是原子变量。
>
> 阅读路线：第 1 节看整体；第 2–3 节是共享内存与 RingBuf 的概览，细节放在专题
> 文档；第 4 节把它们组合成通道；第 5–6 节是 fd 传递与编解码概览；第 7–8 节是
> 数据流与性能；第 9 节小结内存序。第一次阅读可先看 1、3、4、7，其余按需。
>
> 文档边界：本文是架构总览。memfd/mmap 的原理与实现见
> [memfd_create 与 mmap](memfd_create_mmap.md)；RingBuf 的逐行流程、回绕证明和
> 内存序分析见 [RingBuf 字节流实现详解](ringbuf_byte_stream.md) 与
> [内存序与原子性](ring_channel_memory_ordering.md)；fd 传递见
> [SCM_RIGHTS](scm_rights.md)；帧与类型编码见 [消息序列化分层](codec_layers.md)。
> 第一次阅读不必记住每个字段。

## 1. 架构总览

`RingChannel` 是 `shm_ipc` 库的核心组件，实现了基于共享内存的高性能双向进程间通信（IPC）通道。整体架构分为四个层次：

```
┌─────────────────────────────────────────────────────────┐
│     应用层 (shm::Connection / Acceptor / Reactor)      │
├─────────────────────────────────────────────────────────┤
│   编解码层 (codec.h / frame_reader.h)                 │
│   Send / FrameReader                                        │
├─────────────────────────────────────────────────────────┤
│         通道层 (ring_channel.h)  RingChannel<Cap>       │
├──────────────┬──────────────────────┬───────────────────┤
│  无锁字节环   │   匿名共享内存        │  fd 传递与通知    │
│  ringbuf.h │  CreateMemfd/MmapRgn │  SCM_RIGHTS/efd   │
│              │  common.h          │  common.h       │
└──────────────┴──────────────────────┴───────────────────┘
```

### 设计理念

- **零系统调用数据路径**：建立通道后，读写操作仅访问 `mmap` 映射的用户态内存；仅当读方已睡眠时，写方才发一次 `write(eventfd)` 唤醒（见第 3 节）
- **无锁 SPSC**：单生产者-单消费者模型，仅依赖 C++11 原子操作和内存序保证正确性
- **纯字节流环**：环层没有帧头、哨兵、对齐填充；消息边界由 codec 层的 `[MsgHeader 8B][payload]` 管理
- **纯 POD 共享内存布局**：无虚表、无堆指针；`RingHeader` 在 mmap 内存上原地构造（`Init`），使其中的 `std::atomic` 拥有合法的对象生命周期
- **RAII 全生命周期管理**：`UniqueFd` 管理 fd，`MmapRegion` 管理 mmap 区域
- **公共 API 不抛显式异常**：失败返回 `shm::ErrorCode`（`error.h`），系统调用的 errno 通过可选的 `int *sys_errno` 出参返回

### 一条消息的路径

以 client → server 方向为例，一条消息从应用到对端应用经过以下步骤：

1. 应用调用 `Connection::TrySend` 或 `ReserveSend`；codec 层写入 8 字节
   `MsgHeader`（长度 + 序号）。
2. `RingBuf` 的 `BatchWriter` 把帧写进共享内存环的数据区；环满时返回
   `kWouldBlock`，由上层重试。
3. 写方先写数据，再以 `release` 发布新的 `write_pos`；必要时写一次 eventfd
   唤醒对端。
4. 对端 `Reactor::Wait` 因 eventfd 就绪返回，`TryReceiveBatch` 从环中取出一段
   连续字节。
5. codec 层按 `MsgHeader` 解帧，校验长度与序号，把 payload 交给应用。

反向（server → client）使用另一条独立的 memfd 和环，步骤相同。握手负责创建这些
对象并把 fd 交给对端；数据路径本身不再经过 socket。

### 与专题文档的分工

| 主题 | 本文覆盖 | 深入文档 |
|---|---|---|
| memfd 创建、mmap、镜像映射 | §2 概览 | [memfd_create 与 mmap](memfd_create_mmap.md) |
| RingBuf 布局、回绕、批量写入、零拷贝读取 | §3 概览 | [RingBuf 字节流实现详解](ringbuf_byte_stream.md) |
| 原子变量、release/acquire、`seq_cst` | §9 小结 | [内存序与原子性](ring_channel_memory_ordering.md) |
| fd 传递 | §5 概览 | [SCM_RIGHTS](scm_rights.md) |
| 帧格式与类型编码 | §6 概览 | [消息序列化分层](codec_layers.md) |
| 缓存行与伪共享 | §3 概览 | [CPU 缓存与伪共享](cpu_cache.md) |

本文的目标是把这些构件串成一条完整链路；需要逐行实现或证明时，再进入对应专题。

---

## 2. 共享内存：memfd 与 mmap

一条连接需要两块共享内存：client → server 和 server → client 各一个环。每个环由
一个 memfd 承载。创建者把文件大小设为 `kRingDataOffset + Capacity`（默认
4096 + 4 MiB），初始化头部后，通过 Unix socket 把 fd 交给对端；对端 `mmap` 同一个
文件。两端因此各自拿到一个虚拟地址，访问的却是同一批物理页。

```text
进程 A                                进程 B
write_region_ ──┐                ┌── read_region_
                └──► 同一个 memfd 的物理页 ◄──┘
```

三个实现要点：

- **创建即封印**：`CreateMemfd` 用 `syscall(__NR_memfd_create)` 创建匿名文件，
  `ftruncate` 设定长度后立即加 `F_SEAL_SHRINK | F_SEAL_GROW`，防止对端在握手后
  改变文件大小导致映射越界（`SIGBUS`）。
- **镜像映射优先**：`MmapRegion::MapMirrored` 把数据区在虚拟地址上连续映射两圈，
  让跨环尾的读写保持单段连续地址；失败时退化为普通 `Map`，由两段式路径兜底。
- **双方都可写**：读方也要写 `read_pos` 和 `reader_wait`，因此两端都以
  `PROT_READ | PROT_WRITE` 映射。

`MmapRegion` 是移动-only 的 RAII 类，析构时 `munmap`。`close(fd)` 不会让已有映射
失效：fd 和映射是对同一个内核对象的两种引用，所有引用释放后物理页才会被回收。

逐层的原理、代码与生命周期见 [memfd_create 与 mmap](memfd_create_mmap.md)。

---

## 3. RingBuf：无锁 SPSC 字节环

`RingBuf<Capacity>` 是纯静态方法的工具类，操作共享内存中的 POD 结构。容量必须是
2 的幂，布局固定为“页对齐头部 + 数据区”：

```text
kShmSize = 4096 + Capacity
┌──────────────────────────────────────────────┐
│ RingHeader（192 B，三个字段各占一个缓存行）    │
│   write_pos / read_pos / reader_wait          │
├──────────────────────────────────────────────┤
│ 数据区（Capacity 字节，纯字节流）              │
└──────────────────────────────────────────────┘
```

- **位置是单调递增的逻辑字节偏移**，物理位置用 `pos & (Capacity - 1)` 计算；
  `write_pos - read_pos` 就是已用字节数，不需要处理回绕比较。
- **环层只搬字节**：没有帧头、哨兵或对齐填充；消息边界由 codec 层的
  `[MsgHeader 8B][payload]` 定义。
- **写方发布、读方确认**：写方先写 payload，再以 `release` 发布 `write_pos`；
  读方以 `acquire` 观察 `write_pos`，读完 payload 后以 `release` 发布 `read_pos`。
  这是正确性的核心，详见第 9 节和 [内存序与原子性](ring_channel_memory_ordering.md)。
- **批量写入**：`BatchWriter` 在构造时快照 `read_pos`，多次 `TryWrite` 只在
  `Flush` 时做一次 `release store`；`Reserve` 返回环内直写指针，省掉中间拷贝。
- **零拷贝读取**：`Peek` 返回环内指针（镜像映射下恒为单段），`CommitRead` 再推进
  `read_pos`；`FrameReader` 在此之上解帧。
- **按需通知**：`reader_wait` 让写方只在读方即将睡眠时写一次 eventfd；
  `seq_cst` 栅栏保证不丢唤醒。

逐行流程、回绕证明和内存序细节见
[RingBuf 字节流实现详解](ringbuf_byte_stream.md)；缓存行填充的硬件原因见
[CPU 缓存与伪共享](cpu_cache.md)。

---

## 4. RingChannel — 双向通道封装

### 4.1 设计

`RingChannel<Capacity>` 将两个单向 `RingBuf` 组合为双向通道，并封装了 memfd 创建、mmap 映射、eventfd 通知以及 fd 交换握手的完整逻辑。

```
RingChannel 内部结构
┌──────────────────────────────────────────────────────────┐
│                     RingChannel                           │
│  ┌─────────────────────────┐  ┌────────────────────────┐ │
│  │ write_memfd_            │  │ read_memfd_            │ │
│  │ write_region_ ──→ Ring  │  │ read_region_ ──→ Ring  │ │
│  │ (我方创建, 写入方向)     │  │ (对端创建, 读取方向)   │ │
│  └─────────────────────────┘  └────────────────────────┘ │
│  ┌─────────────────────────┐  ┌────────────────────────┐ │
│  │ notify_write_efd_       │  │ notify_read_efd_       │ │
│  │ (写入以唤醒对端)        │  │ (对端写入以唤醒自身)   │ │
│  └─────────────────────────┘  └────────────────────────┘ │
└──────────────────────────────────────────────────────────┘
```

`RingChannel` 可移动、不可复制，默认构造后处于"未初始化"状态：读写接口返回 `-1` / `0`，`StartBatch` 返回 `kNotInitialized`。

### 4.2 四步握手协议

握手由统一入口 `RingChannel::CreateRingChannel(socket_fd, role, &out, &sys_errno)` 完成：客户端传 `ChannelRole::kClient`，服务端传 `ChannelRole::kServer`，两端互为镜像，角色只决定收发顺序。通过 Unix domain socket 交换 4 个文件描述符：

```
      Client                         Server
        │                              │
        │  1. send(memfd_c2s)          │
        │ ─────────────────────────→  │  receive(kMemfd)   
        │                              │  fstat 校验尺寸 → mmap → read_region_
        │  2. send(efd_client)         │
        │ ─────────────────────────→  │  receive(kEventfd) 
        │                              │  → notify_write_efd_
        │                              │
        │                              │  创建 memfd_s2c, mmap
        │                              │  创建 efd_server
        │                              │
        │  3. receive(kMemfd)       │
        │ ←─────────────────────────  │  send(memfd_s2c)   
        │  fstat 校验 → mmap          │
        │                              │
        │  4. receive(kEventfd)   │
        │ ←─────────────────────────  │  send(efd_server)  
        │  → notify_write_efd_        │
        │                              │
     握手完成，双向通道建立              握手完成
```

握手期间的几处防护：

- **超时**：`HandshakeGuard` 在握手期间给 socket 设 5 秒收发超时，防止半连接挂死；返回时（含出错路径）恢复阻塞模式
- **尺寸校验**：收到对端 memfd 后**先 `fstat`，比对 `Ring::kShmSize` 再 `mmap`**。两端 `Capacity` 不一致，或对端发送 0 字节/被截断的 fd，直接返回 `kSizeMismatch`，而不是之后在环尾访问时 `SIGBUS`/`SIGSEGV`
- **先初始化后发送**：`Ring::Init` 必须在发送 memfd 之前完成——`SCM_RIGHTS` 的 `sendmsg`/`recvmsg` 提供 happens-before，使 `Init` 的清零对端可见
- **原子替换**：握手在局部对象上完成，成功才移动给出参 `out`，失败时 `out` 保持原状

握手通过后，通道仍对共享内存做运行期检查：环数据访问用当前游标快照检查
`write_pos - read_pos <= Capacity`（按无符号减法保留正常的 uint64 游标回绕）。
损坏环的 `Peek` 返回 `-2`，`FrameReader` 将其转换为协议错误 `-3`，连接层关闭
连接；裸 `TryRead` 返回 0、写入返回失败，调用方可通过 `Peek` 区分空环与损坏环。
这些检查不能阻止持有可写共享映射的对端在运行期间篡改数据或游标；通道仍要求
对端遵守 SPSC 协议。

### 4.3 eventfd 通知机制

数据路径（环形缓冲区读写）不经过 socket，但需要一种机制让对端知道"有新数据到达"。这通过 `eventfd` 实现：

```cpp
// 写方：数据已发布（write_pos 已 store）之后调用
void NotifyPeer() const
{
    if (!notify_write_efd_) return;                       // 未握手 / moved-from
    if (write_region_ && !Ring::ShouldNotify(write_region_.Get()))
        return;                                           // 读方在处理中，省掉一次 syscall
    uint64_t v = 1;
    do { r = ::write(notify_write_efd_.Get(), &v, sizeof(v)); }
    while (r < 0 && errno == EINTR);
}

// 读方：通过 poll 监听 eventfd
int NotifyReadFd() const noexcept { return notify_read_efd_.Get(); }

// 读方回调中排空 eventfd
static uint64_t DrainNotify(int efd);

// 读方：睡眠前声明（见第 3 节）。返回 false 表示有新数据，不得睡眠
bool PrepareWait(uint64_t seen_write);
uint64_t WritePos() const;    // 取基线：必须在读环之前调用
uint64_t ReadPos() const;
```

读方的标准循环（`shm::Connection` 的 `DrainStream` 即是如此；busy 轮询模式下跳过 `PrepareWait`，直接回到自旋）：

```cpp
do {
    uint64_t seen = ch.WritePos();     // 基线：先于读环
    DrainOnce();                       // 读空当前所有数据
} while (!ch.PrepareWait(seen));       // 期间有新数据 → 继续读
// 回到 poll，等待 eventfd
```

eventfd 的特性使其非常适合此场景：

- **轻量**：仅维护一个 64 位计数器，`write` 累加，`read` 归零并返回
- **可 poll/epoll/select**：可集成到事件循环（`Reactor` 基于 poll）
- **`EFD_NONBLOCK`**：非阻塞模式，无数据时 `read` 返回 `EAGAIN`
- **`EFD_CLOEXEC`**：exec 时自动关闭，防止 fd 泄露

### 4.4 eventfd 通知方案的选择

| 方案          | 延迟    | fd 数量       | 实现复杂度        |
| ------------- | ------- | ------------- | ----------------- |
| eventfd       | ~1μs   | 1             | 低                |
| pipe          | ~1μs   | 2 (读端+写端) | 中                |
| Unix socket   | ~2μs   | 1             | 高                |
| 信号 (SIGUSR) | 不确定  | 0             | 高，不可靠        |
| futex         | ~0.5μs | 0             | 高，需共享内存    |
| 忙轮询        | ~0      | 0             | 最低，但 CPU 100% |

项目选择 eventfd：单 fd、可 poll、低延迟、实现简单；再配合 `reader_wait`，写方只在读方睡眠时才付出这次 syscall。

---

## 5. SCM_RIGHTS：fd 传递

握手需要在两个无亲缘关系的进程之间传递 memfd 和 eventfd。fd 编号只在进程内有意义，
不能把数字直接发给对端；`SCM_RIGHTS` 传递的是 fd 背后的内核 `struct file` 对象引用。
内核在接收方的 fd 表中安装一个新条目，两端因此指向同一个对象。

本项目的握手记录由 `detail/fd_exchange.h` 统一实现：

- 每条记录固定 256 字节：`[tag u32][252 字节 0]`，`SCM_RIGHTS` 只随第 1 个字节送达；
- 发送方处理短写，接收方循环读满 256 字节，未收满前返回 `kWouldBlock`；
- 控制消息截断、多余 fd、缺少 `SCM_RIGHTS` 都返回 `kProtocol` 并关闭已收到的 fd；
- 每条记录带 `FdTag`（`kMemfd`/`kEventfd`），接收方校验标签，防止握手时序错乱
  把 eventfd 当成 memfd 使用。

原理与内核路径见 [SCM_RIGHTS](scm_rights.md)；记录格式、错误语义和类型校验见
该文档的“本项目的 FdExchange 与 FdTag”一节。

---

## 6. Codec：帧与类型编码

环层只搬字节，消息边界由 codec 层定义。帧格式固定为：

```text
┌──────────────────┬──────────────────┐
│ MsgHeader 8B     │ payload (N bytes)│
│ len u32 | seq u32│                  │
└──────────────────┴──────────────────┘
```

`len` 是 payload 字节数（不含帧头）；帧首尾相接，没有对齐填充。类型标识由上层
codec 写进 payload：

| codec | payload 布局 |
|---|---|
| `PodMessageCodec<T>` | `[tag u32][T bytes]`，接收时校验 tag |
| `ProtobufMessageCodec<T>` | `[pb bytes]`，类型由编译期绑定 |

裸通道的发送接口 `Send(ch, payload, len, seq)` 返回 `0` 成功、`-1` 失败（空间不足、
`len > kMaxWriteSize` 或空指针）；任一 `TryWrite` 失败会 `Cancel()`，不会发布残缺帧。
读取使用 `FrameReader::TryRecv`：完整帧在连续段内时直接返回 ring 指针（零拷贝），
跨环尾时拷贝到内部缓冲区。

发送失败语义、`FrameReader` 的返回值（`0/-1/-2/-3`）和自定义 codec 的接口约定见
[消息序列化分层](codec_layers.md)。

---

## 7. 完整数据流示例

以客户端发送一条消息到服务端为例，展示从发送到接收的完整路径（原始通道层 API）：

```
Client 进程                                        Server 进程
─────────────                                     ─────────────

1. Send(channel, payload, len, seq)
   │
   ├→ StartBatch：快照 write_pos [relaxed]、read_pos [acquire]
        │                  ←── 与 Server 的 release 同步
   ├→ batch.TryWrite(MsgHeader, 8)        本地推进，不触发原子 store
   ├→ batch.TryWrite(payload, len)        镜像映射下跨环尾也只 1 次 memcpy
   │
   └→ batch.Flush()
             ├ store write_pos [release] ──→ 发布新数据
             └ NotifyPeer()
                  ├ ShouldNotify: fence(seq_cst); 读 reader_wait
                  │    ├ Awake  → 不通知（读方在处理中，随后会看到数据）
                  │    └ Waiting→ exchange(Awake)，抢到者继续
                  └ write(notify_write_efd_, 1)
                       │
                       │  ────── eventfd 内核通知 ──────
                       │                                    │
                       │                              2. poll() 触发 POLLIN
                       │                                 │
                       │                              3. DrainNotify(efd)
                       │                                 read(efd) → 清除计数
                       │                                 │
                       │                              4. 读方循环：
                       │                                 do {
                       │                                   seen = WritePos()   ← 先取基线
                       │                                   FrameReader::TryRecv(channel, &p, &n)
                       │                                     ├→ Peek(read_region_)
                       │                                     │    ├ 读 read_pos  [relaxed]
                       │                                     │    ├ 读 write_pos [acquire] ←── 看到 Client 的 release
                       │                                     │    └ 返回 ring 内部指针（单段）
                       │                                     └→ 解析 MsgHeader，payload 零拷贝
                       │                                   处理 payload
                       │                                   (下次 TryRecv 内部 CommitRead：
                       │                                    store read_pos [release] ──→ 释放空间)
                       │                                 } while (!PrepareWait(seen))
                       │                                      ├ reader_wait = Waiting; fence(seq_cst)
                       │                                      ├ write_pos 变了 → 撤销，继续读
                       │                                      └ 没变 → 回到 poll 睡眠
```

---

## 8. 性能特征

### 8.1 延迟分析

| 阶段                 | 操作                              | 预期延迟                                        |
| -------------------- | --------------------------------- | ----------------------------------------------- |
| 编码                 | 帧头 + payload 各 1 次 memcpy     | < 100ns (L1 命中)                               |
| 写入                 | atomic store + memcpy             | < 200ns                                         |
| 通知                 | eventfd write（仅读方睡眠时发生） | ~1μs (系统调用)                                |
| 唤醒                 | poll 返回                         | ~1-5μs                                         |
| 读取                 | atomic load + 零拷贝 Peek         | < 200ns                                         |
| **端到端 RTT** |                                   | **~2-10μs（读方睡眠，需 eventfd 唤醒）** |
| **忙轮询 RTT** |                                   | **~200-500ns（无 eventfd）**              |

实测数据（2026-11-10 历史测量，结果目录已归档至 git 历史）：64B ping-pong RTT 约 450ns，Unix socket 约 10µs。

### 8.2 吞吐量

端到端吞吐（2026-11-10 历史测量，-O2，中位数）：64B 约 3000 万 msg/s（约 1.9 GB/s），16KB 约 24.8 GB/s，大消息（≥1MB）受内存带宽限制。相对 Unix socket，小包领先约 45–49 倍，1–2MB 约 1.6–1.7 倍。

读方持续忙碌（有积压）时，`reader_wait` 使写方只在读方睡眠时才写 eventfd，忙碌期间省掉每条消息一次的 `write` syscall；batch=1（ping-pong）读方每次都要睡眠，无变化。具体对比曾记录于旧应用层基准的 batch 扫描日志（已归档至 git 历史）。

### 8.3 相比传统 IPC 的优势

```
┌──────────────────────────────────────────────────────────────────┐
│ Unix socket:  用户态 → 系统调用 → 内核缓冲区 → 系统调用 → 用户态   │
│               send()     copy      copy       recv()             │
│               至少 2 次内核拷贝 + 2 次系统调用                      │
├──────────────────────────────────────────────────────────────────┤
│ RingChannel: 用户态 → mmap 共享页 → 用户态                        │
│              memcpy (1次)    atomic load                          │
│              0 次内核拷贝, 数据路径无系统调用（唤醒除外）            │
└──────────────────────────────────────────────────────────────────┘
```

---

## 9. 内存序小结

`write_pos` 和 `read_pos` 必须是 `std::atomic<uint64_t>`，原因有两个：

1. **防止撕裂**：8 字节变量在 32 位系统上可能被拆成两次 4 字节写入，读方可能读到
   半新半旧的中间值；原子 load/store 保证不可分割。
2. **保证可见性顺序**：写方必须“先写 payload、后 `release` 发布 `write_pos`”，读方
   必须“`acquire` 读 `write_pos`、后读 payload”。否则编译器或 CPU 的重排可能让读方
   看到新位置却读到旧数据。

在 x86-64（TSO）上，`release/acquire` 不需要额外屏障指令，开销接近普通访问；
`reader_wait` 使用的 `seq_cst` 栅栏是唯一需要真正栅栏的地方。完整的 happens-before
分析、不同架构的开销和常见错误见
[RingChannel 内存序与原子性](ring_channel_memory_ordering.md)。

---

## 10. 小结

- 一条连接 = 两条 RingBuf（每个方向一条）+ 两个 memfd + 两个 eventfd + 一条 Unix socket 握手。
- 数据路径只访问 `mmap` 内存；系统调用只出现在握手、fd 传递和必要的唤醒上。
- 环层是纯字节流 SPSC：`write_pos`/`read_pos` 用 release/acquire 发布，保证“数据先写、位置后发布”。
- 镜像映射让跨环尾的消息可以用连续地址访问，不增加环容量，也不复制数据。
- eventfd 只负责唤醒；`reader_wait` 让写方只在读方真正睡眠时才写通知。

---

## 11. 源文件索引

| 文件                                        | 职责                                                                                                                                              |
| ------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------- |
| `include/shm_ipc/reactor.h`               | `Reactor` / `Channel` — readiness 多路复用，`Wait` 只回填 revents                                                                          |
| `include/shm_ipc/acceptor.h`              | `Acceptor` — Unix socket 监听，`TryAccept` 非阻塞握手                                                                                        |
| `include/shm_ipc/connection.h`            | `Connection` — `Connect` / `TryReceive[Batch]` / `TrySend[Messages]` / `ReserveSend`+`CommitSend` / `Progress`                     |
| `include/shm_ipc/endpoint.h`              | `Endpoint` — Unix socket 路径校验                                                                                                              |
| `include/shm_ipc/message_codec.h`         | `PodMessageCodec<T>` / `ProtobufMessageCodec<T>`                                                                                              |
| `include/shm_ipc/buffer.h`                | `ConstBuffer` / `MutableBuffer` / `MessageView`                                                                                             |
| `include/shm_ipc/detail/fd_exchange.h`    | 非阻塞的 256 字节 tagged `SCM_RIGHTS` 记录收发                                                                                                  |
| `include/shm_ipc/detail/channel_access.h` | `Connection` 访问 `RingChannel` 内部字段的桥接                                                                                                |
| `include/shm_ipc/error.h`                 | `ErrorCode` 统一错误码、`ErrnoToErrorCode` errno 归类                                                                                         |
| `include/shm_ipc/common.h`                | `UniqueFd`, `MmapRegion`（含 `MapMirrored`）, `CreateMemfd`, `CreateEventfd`, `detail::TakeRightsFd`/`IoDeadline`, Unix socket 辅助 |
| `include/shm_ipc/ringbuf.h`               | `RingBuf<Cap>` — 无锁 SPSC 字节环、`BatchWriter`、`reader_wait` 按需通知                                                                   |
| `include/shm_ipc/ring_channel.h`          | `RingChannel<Cap>` — 双向通道封装，fd 握手协议，`ChannelBatchWriter`，`PrepareWait`                                                        |
| `include/shm_ipc/message_header.h`        | `MsgHeader`、`TypeTag<T>`、`SHM_IPC_REGISTER_POD`                                                                                           |
| `include/shm_ipc/codec.h`                 | `Encode`/`Decode`, `Send`                                                                                                                   |
| `include/shm_ipc/frame_reader.h`          | `FrameReader` — 零拷贝流式帧提取（Peek + CommitRead）                                                                                          |
| `src/reactor_echo_server.cpp`             | readiness 风格 echo 服务端（`bench_reactor_server` / `bench_decoded_server` 同源）                                                            |
| `src/reactor_echo_client.cpp`             | readiness 风格 echo 客户端                                                                                                                        |
| `bench/bench_shm.cpp`                     | fork + socketpair 裸 ring 回声延迟基准                                                                                                            |
| `bench/bench_reactor_echo.cpp`            | readiness 风格 1KiB 随机 batch 基准客户端                                                                                                         |

### 时间与错误边界

通道握手使用一个 `steady_clock` 截止时间，四次 fd 交换共享 5 秒预算。
短读、短写和 EINTR 都不重置预算；超时返回 `kTimeout`，errno 出参为
`ETIMEDOUT`。握手使用 `poll` 配合非阻塞的单次系统调用，不修改调用方的
socket 收发超时配置。`ConnectionOptions::handshake_timeout` 以毫秒表示，
由 `int64` 持有，避免超过 INT32_MAX 的时间截断。

接收快照跨环尾时，`DrainStream` 把两段拷贝到按需增长的回退缓冲后再解析；
发送侧 `TrySendMessage` 的编码预留若因普通映射跨尾失败，同样回退到编码
缓冲和跨尾写入路径。回退缓冲分配失败返回 `kNoMemory` 并关闭连接。

### 读取所有权与重入

`FrameReader` 不可复制，也不可移动赋值。移动构造会转移待提交帧并清空
源对象的待提交长度，避免重复推进读游标；含有 FrameReader 的 codec 同样
不可复制。调用方应在 reader 销毁前提交最后一帧。

`TryReceiveBatch` 返回的 `MessageView` 指向 ring 内部，只在下一次
`TryReceiveBatch` 之前有效；需要跨调用保存请自行拷贝。连接可移动，但内部
的 `Channel` 是侵入式注册对象，移动会自动从 `Reactor` 注销，放入会扩容移动
元素的容器后必须重新 `Attach`。

`Reactor::Wait` 不可重入，也不跨线程调用；需要多线程时每线程各用一个
`Reactor`。`Wait` 不调用任何用户代码，因此等待期间不会有 channel 被注销
或销毁。

### 路径输入

Unix socket 路径不允许嵌入 NUL。`Endpoint`、监听、连接及 unlink 共用
`CopyUnixPath` 校验；含 NUL 或超长的路径不会被截断或进入系统调用，
监听/连接返回 `kInvalidArgument`，errno 出参为 `EINVAL` / `ENAMETOOLONG`。
