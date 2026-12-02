# 消息序列化分层架构

## 总览

消息从用户侧的结构体到写入共享内存 ring buffer，经过三层处理。每层只关心自己的职责，通过明确的接口与上下层交互。

```
┌─────────────────────────────────────────────────────┐
│  应用层                                              │
│  应用 POD 结构体 / protobuf Message                  │
└──────────────────────┬──────────────────────────────┘
                       │ connection / Send 使用 pod_message_codec<T> / protobuf_message_codec<T>
                       ▼
┌─────────────────────────────────────────────────────┐
│  类型编解码层（message_codec.hpp）                    │
│  职责：序列化具体类型，写入类型标识 + 数据体           │
│  产出：payload 字节流                                │
└──────────────────────┬──────────────────────────────┘
                       │ 调用 EncodeFrame / Send / connection::try_send_message
                       ▼
┌─────────────────────────────────────────────────────┐
│  帧层（codec.hpp / frame_reader.hpp）                │
│  职责：管理 MsgHeader（len + seq），帧的边界划分       │
│  产出：[MsgHeader 8B][payload NB] 完整帧             │
└──────────────────────┬──────────────────────────────┘
                       │ 调用 BatchWriter.TryWrite / Peek+CommitRead
                       ▼
┌─────────────────────────────────────────────────────┐
│  传输层（ringbuf.hpp / ring_channel.hpp）             │
│  职责：原始字节流的写入/读取，环回绕处理，通知对端      │
│  产出：字节流进入共享内存                              │
└─────────────────────────────────────────────────────┘
```

## 各层详解

### 传输层：ringbuf.hpp / ring_channel.hpp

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

### 帧层：codec.hpp + frame_reader.hpp

**职责**：在字节流上划分消息边界。负责 `MsgHeader` 的写入和解析。

帧格式：

```
┌──────────────────┬────────────────────────────────┐
│ MsgHeader (8B)   │ payload (N bytes)              │
│  len: u32        │  （由上层类型编解码层定义内容）   │
│  seq: u32        │                                │
└──────────────────┴────────────────────────────────┘
```

**写入侧 API**（codec.hpp）：

```cpp
// 缓冲区编码：写 MsgHeader + 单块 payload，返回帧长（0 = 失败）
uint32_t Encode(payload, payload_len, buf, buf_size, seq);

// Ring 发送：写 [MsgHeader][payload]，自动 Flush + NotifyPeer；返回 0 成功，-1 写不下
int Send(ch, payload, payload_len, seq);
```

上层只需告诉帧层 payload 指针、长度和 seq。MsgHeader 的构造完全由帧层负责。

**读取侧**（frame_reader.hpp）：

```cpp
// 从 ring 字节流中提取一个完整帧，返回 payload 指针
int FrameReader::TryRecv(ch, &payload, &payload_len);
```

FrameReader 通过 `Peek` 窥探 ring 中的数据，解析 MsgHeader 确定帧长，当数据不跨环尾时直接返回 ring 内部指针（零拷贝快速路径），跨环尾时拷贝到内部缓冲区。

**这层不知道什么**：payload 里面装的是 POD 还是 protobuf、有没有 tag 前缀。

---

### 类型编解码层：message_codec.hpp

**职责**：将具体类型序列化为 payload 字节、从 payload 反序列化回对象。定义 payload 的内部格式。codec 是一个编译期概念（`encoded_size` / `encode` / `decode` 三个 noexcept 成员），`connection` 的 `start_receive` / `try_send_message(s)` / `async_send_message` 以模板参数接收任意满足该概念的 codec，没有虚调用。

#### pod_message_codec\<T\>

适用于 `trivially_copyable` 的 POD 结构体。

payload 格式：

```
┌──────────┬──────────────────┐
│ tag (4B) │ T 原始字节 (NB)   │
│ u32      │ memcpy 直写       │
└──────────┴──────────────────┘
```

- `tag` 由 `SHM_IPC_REGISTER_POD(Type, value)`（`message_header.hpp`）在编译期绑定到 `TypeTag<T>`，接收时校验，不匹配返回 `kProtocol`
- 编码 = memcpy，解码 = memcpy；`decode` 写入调用方传入的 `T&`，跨回调复用同一个对象，无逐消息堆分配

#### protobuf_message_codec\<T\>

适用于 protobuf Message 类型，需要 `3rd/protobuf`。

payload 格式：

```
┌──────────────────────────┐
│ pb_data (NB)             │
│ SerializeToArray 直写     │
└──────────────────────────┘
```

- 类型由 `connection` 的编译期 codec 参数绑定，不再写 `type_name` 前缀
- `encode` 直接序列化到 ring 预留空间（`Reserve`），解析由应用处理借用视图并检查返回值；protobuf 内部的分配策略不由传输层接管

**这层不知道什么**：MsgHeader 的格式、ring buffer 的容量和回绕机制；也不得调用连接管理或收发方法。

---

## 数据流示例

### 写入路径（connection::try_send_message 以 pod_message_codec 为例）

```
connection::try_send_message(codec, msg)
  │
  ├─ length = codec.encoded_size(msg) = 4 + sizeof(T)
  ├─ connection_state::send_frames(count = 1)
  │
  └─ ChannelBatchWriter                       ← 传输层
       ├─ FreeBytes() 检查 ≥ 8 + length
       ├─ Reserve(8 + length)                 ← 优先拿到 ring 内直写指针
       │    ├─ 成功 → memcpy(MsgHeader) + codec.encode 直写 ring → CommitReserve
       │    └─ 失败（普通映射跨环尾）→ 编码到 write_buffer → TryWrite × 2
       └─ Flush() + NotifyPeer()              ← 传输层
```

### 读取路径（connection::start_receive）

```
io_context::run → reactor_.probe() → connection_state::drain_stream()
  │
  ├─ Peek(seg1, seg2)                         ← 传输层：整段连续快照，镜像映射下永远单段
  ├─ 内联解析 MsgHeader，校验 len，切片为 message_view
  ├─ subscription->deliver(view)              ← 直接投递给用户 handler（不排 completion）
  │    └─ typed 版本：codec.decode(view.bytes, output) → handler(ec, output)
  ├─ 处理完快照内全部完整帧（默认每轮 ≤ 256 条）
  └─ CommitRead(已消费字节数)                  ← 一次发布读游标
```

裸通道使用者走 `codec.hpp::Send` + `frame_reader.hpp::FrameReader::TryRecv`：FrameReader 通过 `Peek` 窥探 ring，解析 MsgHeader 确定帧长，不跨环尾时直接返回 ring 内部指针（零拷贝），跨环尾时拷贝到内部缓冲区。

## 文件与层次对应

| 层次 | 文件 | 核心概念 |
|------|------|----------|
| 传输层 | `ringbuf.hpp`, `ring_channel.hpp` | RingBuf, BatchWriter, RingChannel, Peek/CommitRead |
| 帧层 | `codec.hpp`, `frame_reader.hpp`, `message_header.hpp` | MsgHeader, Encode/Decode, Send, FrameReader, TypeTag |
| 类型编解码层 | `message_codec.hpp` | pod_message_codec, protobuf_message_codec |
