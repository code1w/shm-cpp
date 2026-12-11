# SCM_RIGHTS：无亲缘关系进程间共享 fd 的原理

> 一句话：fd 编号只在进程内有意义，`SCM_RIGHTS` 传递的是 fd 背后的内核
> `struct file` 对象引用。
>
> 读完你能得到什么：理解为什么不能把 fd 数字直接发给对端；说清 `sendmsg`/`recvmsg`
> 如何在目标进程的 fd 表中安装新引用；看懂本项目的握手流程。

## 常见误解

"eventfd 能跨进程共享"——这个说法不准确。`eventfd()` 返回的 fd 编号只是当前进程文件描述符表里的一个索引（比如 fd=5），这个数字对另一个进程毫无意义。

能共享的关键不是 fd 编号，而是 fd 背后 **内核里的 `struct file` 对象**。

## 内核对象 vs 进程 fd 编号

```
进程 A 的 fd 表                 内核                    进程 B 的 fd 表
┌─────┐                                               ┌─────┐
│ fd=3│──────┐                                    ┌────│ fd=7│
│ fd=4│      │    ┌─────────────────────┐         │    │ fd=8│
│ fd=5│──┐   └───►│ struct file (eventfd)│◄────────┘    └─────┘
└─────┘  │        │  - 引用计数 = 2     │
         │        │  - 内部计数器       │
         │        └─────────────────────┘
         │        ┌─────────────────────┐
         └───────►│ struct file (memfd) │
                  └─────────────────────┘
```

`eventfd()` 在内核创建了一个匿名 file 对象（内含一个 uint64 计数器）。只要两个进程各持有一个指向同一个内核 file 的 fd，它们就共享同一个 eventfd。

## 两种共享方式

### fork：继承 fd 表

`fork()` 后子进程拷贝父进程的 fd 表，所有 fd 都指向相同的内核 file 对象。这是"有亲缘关系"的进程能共享的原因。

### SCM_RIGHTS：跨任意进程传递内核对象引用

没有 fork 关系的两个进程，需要一种方式让内核"把进程 A 的某个 fd 背后的 file 对象，在进程 B 的 fd 表里也安装一个入口"。这就是 `SCM_RIGHTS` 做的事。

## SendFd 到底做了什么

以本项目 `common.h` 中的 `SendFd` 为例：

```cpp
cmsg->cmsg_level = SOL_SOCKET;
cmsg->cmsg_type  = SCM_RIGHTS;                        // 告诉内核：这是 fd 传递
cmsg->cmsg_len   = CMSG_LEN(sizeof(int));
std::memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));       // 要传的 fd 编号

sendmsg(socket, &msg, 0);
```

调用 `sendmsg` 时，内核做的事 **不是** 简单地把 fd 数字发过去：

### sendmsg 内核路径

```
发送方 fd=5
  → 内核查发送方 fd 表
  → 得到 struct file *F
  → F->f_count++              // 增加引用计数，防止发送方关闭后对象被销毁
  → 把 F 挂到 socket 内核缓冲区
```

### recvmsg 内核路径

```
从 socket 缓冲区取出 struct file *F
  → 在接收方 fd 表找一个空位 → fd=7
  → fd_table[7] = F           // 安装到接收方 fd 表
  → 把 7 写入 CMSG_DATA 返回给用户态
```

**传递的不是数字，是内核对象的引用。** 接收方拿到的 fd 编号几乎肯定和发送方不同，但它们指向同一个内核对象。

## 本项目的握手流程

```
Client                                  Server
  │                                       │
  │  eventfd() → 内核创建 file_E          │
  │  memfd()   → 内核创建 file_M          │
  │                                       │
  │──SendFd(memfd)───SCM_RIGHTS─────────►│ recvmsg → 拿到 file_M 的新 fd
  │──SendFd(eventfd)─SCM_RIGHTS─────────►│ recvmsg → 拿到 file_E 的新 fd
  │                                       │
  │  此后：                               │
  │  client write(eventfd, 1)             │ server poll(eventfd) → POLLIN
  │  ↑ 操作的是同一个内核计数器            │ ↑ 同一个内核计数器
```

Client 创建 eventfd，通过 `SCM_RIGHTS` 发给 Server。之后双方各持有一个 fd 编号（数字不同），但指向内核里同一个 eventfd 计数器。Client 写 1，Server 的 poll 就会触发——因为它们操作的是同一个内核对象。

## 本项目的 FdExchange 与 FdTag

`detail/fd_exchange.h` 是握手记录的唯一实现。同步握手
（`RingChannel::CreateRingChannel`）和增量握手（`Connection::ProgressHandshake`）
共用同一条线上协议和同一份解析代码。

一条记录固定 256 字节：

```text
[tag u32][252 字节 0]
```

`SCM_RIGHTS` 只随第 1 个字节送达。发送方 `send()` 只在首片附加控制消息，
`SOCK_STREAM` 短写时用普通 `sendmsg` 补齐剩余字节，保证对端流对齐；`MSG_NOSIGNAL`
使对端已关闭时返回 `EPIPE` 而不是 `SIGPIPE`。接收方 `receive()` 在每一片上都携带
控制缓冲，首片解析 fd 并立即交给 `UniqueFd` 接管；短读时循环读满 256 字节，未收满
前返回 `kWouldBlock`，不会把半条记录交给调用方。

失败时已接收的 fd 由 `UniqueFd` 自动关闭，不会泄漏：

| 情形 | 处理 |
|---|---|
| `SOCK_STREAM` 短读 / 短写 | 循环补齐；`SCM_RIGHTS` 随首字节到达，只解析一次 |
| 控制消息被截断（`MSG_CTRUNC`） | `kProtocol`，关闭已收到的全部 fd |
| 缺少 `SCM_RIGHTS` / 控制消息过短 | `kProtocol` |
| 一条消息携带多个 fd | 关闭全部 fd，返回 `kMultipleFds` |
| 对端关闭 | `kPeerClosed` |
| 等待超限 | `kTimeout`，errno 出参 `ETIMEDOUT` |

### FdTag 类型校验

每次 fd 传递都附带一个 `FdTag`，接收方读满记录后校验：

```cpp
enum class FdTag : uint32_t
{
    kMemfd   = 0x4D454D46,  // "MEMF" 的 ASCII
    kEventfd = 0x45564644,  // "EVFD" 的 ASCII
};
```

如果客户端和服务端的发送/接收顺序不一致，`Receive()` 会立即返回 `kProtocol`
并关闭收到的 fd，而不是静默地把 eventfd 当作 memfd 使用（这会导致难以排查的
内存损坏）。

标签本身来自对端，不能证明 fd 的真实类型。通道握手还会检查通知 fd 的
`O_NONBLOCK` 标志，并通过 `/proc/self/fd/<fd>` 校验内核类型为
`anon_inode:[eventfd]`。伪造类型或阻塞 eventfd 返回 `kProtocol`；
`/proc/self/fd` 无法访问时返回系统错误并拒绝建立通道。

这些检查不能阻止持有可写共享映射或共享 fd 的对端在运行期间篡改数据、游标或
fd 状态；通道仍要求对端遵守 SPSC 协议。

## 总结

| 概念                | 本质                                                                                        |
| ------------------- | ------------------------------------------------------------------------------------------- |
| fd 编号             | 进程私有的索引号，跨进程无意义                                                              |
| `struct file`     | 内核对象，fd 编号只是指向它的指针                                                           |
| `fork` 共享       | 子进程继承 fd 表 → 自动指向相同内核对象                                                    |
| `SCM_RIGHTS` 共享 | 内核把发送方 fd 背后的 `struct file *` 安装到接收方 fd 表                                 |
| `SendFd` 做的事   | 请求内核执行上述 `SCM_RIGHTS` 操作                                                        |
| eventfd 能跨进程    | 不是 eventfd 特殊，是任何 fd（eventfd / memfd / socket / pipe）都能通过 `SCM_RIGHTS` 共享 |
