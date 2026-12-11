# 消息序列化分层架构

> 一句话：codec 层把类型消息变成带 8 字节帧头的字节流，环层只负责搬运字节。
>
> 读完你能得到什么：说清应用结构体、payload 字节流和环内帧之间的关系；
> 理解 Pod/protobuf 两种编码器的职责，以及零拷贝读取如何还原消息。

## 总览

消息从用户侧的结构体到写入共享内存 ring buffer，经过三层处理。每层只关心自己的职责，通过明确的接口与上下层交互。

```
┌─────────────────────────────────────────────────────┐
│  应用层                                              │
│  应用 POD 结构体 / protobuf Message                  │
└──────────────────────┬──────────────────────────────┘
                       │ Connection / Send 使用 PodMessageCodec<T> / ProtobufMessageCodec<T>
                       ▼
┌─────────────────────────────────────────────────────┐
│  类型编解码层（message_codec.h）                    │
│  职责：序列化具体类型，写入类型标识 + 数据体           │
│  产出：payload 字节流                                │
└──────────────────────┬──────────────────────────────┘
                       │ 调用 EncodeFrame / Send / Connection::TrySendMessage
                       ▼
┌─────────────────────────────────────────────────────┐
│  帧层（codec.h / frame_reader.h）                │
│  职责：管理 MsgHeader（len + seq），帧的边界划分       │
│  产出：[MsgHeader 8B][payload NB] 完整帧             │
└──────────────────────┬──────────────────────────────┘
                       │ 调用 BatchWriter.TryWrite / Peek+CommitRead
                       ▼
┌─────────────────────────────────────────────────────┐
│  传输层（ringbuf.h / ring_channel.h）             │
│  职责：原始字节流的写入/读取，环回绕处理，通知对端      │
│  产出：字节流进入共享内存                              │
└─────────────────────────────────────────────────────┘
```

## 各层详解

### 传输层：ringbuf.h / ring_channel.h

**职责**：提供无锁 SPSC 字节流通道。不理解消息格式，只搬运字节。

**核心 API**：

| 写入 | 读取 |
|------|------|
| `BatchWriter::TryWrite(data, len)` — 写入字节 | `Peek(seg1, seg2)` — 零拷贝窥探可读数据 |
| `BatchWriter::Reserve(len)` — 获取直写指针 | `CommitRead(n)` — 推进读位置 |
| `BatchWriter::Flush()` — 原子发布 | `ReadExact(buf, len)` — 阻塞读取 |

**关键设计**：
- 环容量必须是 2 的幂，用位掩码计算物理偏移
- BatchWriter 累积多次写入，一次 `Flush` 做单次 `release store`
- `Reserve` 在不跨环尾时返回直写指针，支持上层零拷贝写入
- RingChannel 封装双向通道 + eventfd 通知 + memfd/fd 交换握手

**这层不知道什么**：消息边界在哪里、payload 是什么类型。

---

### 帧层：codec.h + frame_reader.h

**职责**：在字节流上划分消息边界。负责 `MsgHeader` 的写入和解析。

帧格式：

```
┌──────────────────┬────────────────────────────────┐
│ MsgHeader (8B)   │ payload (N bytes)              │
│  len: u32        │  （由上层类型编解码层定义内容）   │
│  seq: u32        │                                │
└──────────────────┴────────────────────────────────┘
```

**写入侧 API**（codec.h）：

```cpp
// 缓冲区编码：写 MsgHeader + 单块 payload，返回帧长（0 = 失败）
uint32_t Encode(payload, payload_len, buf, buf_size, seq);

// Ring 发送：写 [MsgHeader][payload]，自动 Flush + NotifyPeer；返回 0 成功，-1 写不下
int Send(ch, payload, payload_len, seq);
```

上层只需告诉帧层 payload 指针、长度和 seq。MsgHeader 的构造完全由帧层负责。

**读取侧**（frame_reader.h）：

```cpp
// 从 ring 字节流中提取一个完整帧，返回 payload 指针
int FrameReader::TryRecv(ch, &payload, &payload_len);
```

FrameReader 通过 `Peek` 窥探 ring 中的数据，解析 MsgHeader 确定帧长，当数据不跨环尾时直接返回 ring 内部指针（零拷贝快速路径），跨环尾时拷贝到内部缓冲区。

**这层不知道什么**：payload 里面装的是 POD 还是 protobuf、有没有 tag 前缀。

#### 发送与读取的失败语义

`Send(ch, payload, len, seq)` 返回 `0` 表示成功，`-1` 表示失败。失败原因包括环上
空间不足、`len > kMaxWriteSize` 或 `payload` 为空指针。任一 `TryWrite` 失败时
立即 `Cancel()` 丢弃未发布的数据，字节流保持完好，不会发布残缺帧。

`FrameReader<BufSize, MaxBufSize>::TryRecv` 的返回值：

| 返回值 | 含义 |
|---|---|
| `0` | 成功取得一帧 |
| `-1` | 数据不足（帧头或 payload 尚未完整到达） |
| `-2` | 帧跨环尾且超过显式配置的 `MaxBufSize`（默认不设上限，因此默认不会出现）；该帧被标记为待丢弃，下次自动跳过 |
| `-3` | 帧头 `len` 非法（超过 `Capacity - 8`，永远不可能完整到达）；协议错误，`read_pos` 不动，调用方应断开连接 |

快路径返回的 payload 指针指向 ring 内部，只在**下一次 `TryRecv`** 之前有效：
下次调用才会推进 `read_pos`，释放上一帧占用的空间。需要跨调用保存时必须自行拷贝。
慢路径（非镜像映射下帧跨环尾）会拷贝到内部回退缓冲区。模板参数 `BufSize` 是
回退缓冲区的初始 `reserve`，`MaxBufSize` 是显式上限（默认不设）；缓冲区按需
增长，发送端允许的大帧不会因固定缓冲区被误判为毒帧。

---

### 类型编解码层：message_codec.h

**职责**：将具体类型序列化为 payload 字节、从 payload 反序列化回对象。定义 payload 的内部格式。codec 是一个编译期概念（`EncodedSize` / `Encode` / `Decode` 三个 noexcept 成员），`Connection` 的 `TrySend(const T&)` 以模板参数接收任意满足该概念的 codec，没有虚调用。

`Connection` 的两个 convenience 接口把 codec 与帧层连接起来：`TrySend(value)` 直接
把编码结果写入 ring 预留空间；`TryReceive(T*)` 解码到调用方持有的 `T` 对象。

#### PodMessageCodec\<T\>

适用于 `trivially_copyable` 的 POD 结构体。

payload 格式：

```
┌──────────┬──────────────────┐
│ tag (4B) │ T 原始字节 (NB)   │
│ u32      │ memcpy 直写       │
└──────────┴──────────────────┘
```

- `tag` 由 `SHM_IPC_REGISTER_POD(Type, value)`（`message_header.h`）在编译期绑定到 `TypeTag<T>`，接收时校验，不匹配返回 `kProtocol`
- 宏展开后用 `static_assert` 强制要求 `std::is_trivially_copyable_v<T>`，未注册或不可平凡拷贝的类型在编译期即报错
- 编码 = memcpy，解码 = memcpy；`Decode` 写入调用方传入的 `T&`，跨回调复用同一个对象，无逐消息堆分配

#### ProtobufMessageCodec\<T\>

适用于 protobuf Message 类型，需要 `3rd/protobuf`。

payload 格式：

```
┌──────────────────────────┐
│ pb_data (NB)             │
│ SerializeToArray 直写     │
└──────────────────────────┘
```

- 类型由 `Connection` 的编译期 codec 参数绑定，不再写 `type_name` 前缀
- `Encode` 直接序列化到 ring 预留空间（`Reserve`），解析由应用处理借用视图并检查返回值；protobuf 内部的分配策略不由传输层接管

**这层不知道什么**：MsgHeader 的格式、ring buffer 的容量和回绕机制；也不得调用连接管理或收发方法。

---

## 数据流示例

### 写入路径（Connection::TrySendMessage 以 PodMessageCodec 为例）

```
Connection::TrySendMessage(codec, msg)
  │
  ├─ length = codec.EncodedSize(msg) = 4 + sizeof(T)
  ├─ ConnectionState::SendFrames(count = 1)
  │
  └─ ChannelBatchWriter                       ← 传输层
       ├─ FreeBytes() 检查 ≥ 8 + length
       ├─ Reserve(8 + length)                 ← 优先拿到 ring 内直写指针
       │    ├─ 成功 → memcpy(MsgHeader) + codec.encode 直写 ring → CommitReserve
       │    └─ 失败（普通映射跨环尾）→ 编码到 write_buffer → TryWrite × 2
       └─ Flush() + NotifyPeer()              ← 传输层
```

### 读取路径（Connection::TryReceiveBatch）

```
Connection::TryReceiveBatch(views, max, count*)
  │
  ├─ Peek(seg1, seg2)                         ← 传输层：整段连续快照，镜像映射下永远单段
  ├─ 内联解析 MsgHeader，校验 len，切片为 MessageView
  ├─ 填入调用方的 views 数组（不经回调、不排完成队列）
  ├─ 处理完快照内全部完整帧（条数上限由调用方的数组容量决定）
  └─ CommitRead(已消费字节数)                  ← 一次发布读游标
```

裸通道使用者走 `codec.h::Send` + `frame_reader.h::FrameReader::TryRecv`：FrameReader 通过 `Peek` 窥探 ring，解析 MsgHeader 确定帧长，不跨环尾时直接返回 ring 内部指针（零拷贝），跨环尾时拷贝到内部缓冲区。

## 文件与层次对应

| 层次 | 文件 | 核心概念 |
|------|------|----------|
| 传输层 | `ringbuf.h`, `ring_channel.h` | RingBuf, BatchWriter, RingChannel, Peek/CommitRead |
| 帧层 | `codec.h`, `frame_reader.h`, `message_header.h` | MsgHeader, Encode/Decode, Send, FrameReader, TypeTag |
| 类型编解码层 | `message_codec.h` | PodMessageCodec, ProtobufMessageCodec |
