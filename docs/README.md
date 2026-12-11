# shm-cpp 文档地图

本目录的文档分为四类：**概念入门、实现详解、性能与调优、历史记录**。建议按下面的顺序阅读；不要从审计报告或实现细节开始，否则容易在术语之间来回跳。

## 一句话架构

```text
应用消息
   │  codec：加 8 字节帧头，变成字节流
   ▼
RingBuf（SPSC 字节环，共享内存）
   │  mmap 映射；写方发布 write_pos，读方发布 read_pos
   ▼
对端 RingBuf ── codec 解帧 ── 应用消息

eventfd 只负责“唤醒对端去检查环”，不承载数据。
```

先记住三件事：

1. **数据路径不经过内核**：建立连接后，读写都是对 `mmap` 内存的普通访问。
2. **环层只认字节**：消息边界、类型、序列化都在 codec 层；环层没有帧头、没有哨兵。
3. **通知只解决“何时去看”**：eventfd 告诉读方“有新数据了”，但哪些数据可读由 `write_pos` 决定。

## 五个常见误区

1. **共享内存本身不保证可靠通信。** 它只解决“数据在哪里、如何访问”；可靠通信
   还需要 `write_pos`/`read_pos` 的发布协议和内存序。
2. **eventfd 不承载数据。** 它只负责唤醒对端去检查环；消息字节在共享内存里。
3. **环不是越大越好。** 环太大会超出 TLB 覆盖，反而抖动；本机单 IO 线程下
   2 MiB 最优，4 MiB 次之，8 MiB 开始明显下降。
4. **fd 编号不能直接跨进程使用。** 跨进程要用 `SCM_RIGHTS` 传递内核对象引用。
5. **业务线程和 IO 线程职责不同。** 业务线程生产消息；IO 线程负责环操作、
   序列化与通知。两者可以用队列解耦。

## 推荐阅读顺序

### 第一步：建立整体图景（约 30 分钟）

| 文档 | 读完你能得到什么 |
|---|---|
| [memfd_create 与 mmap](memfd_create_mmap.md) | 两个进程如何引用同一份内存；`memfd_create`、`ftruncate`、`mmap(MAP_SHARED)`、`SCM_RIGHTS` 各自解决什么问题 |
| [RingChannel 技术文档](ring_channel.md) | 一条连接由哪些部分组成；握手如何交换 memfd 和 eventfd；双向通道如何工作。先读 §1、§4、§7，其余按需 |
| [readiness 控制面与批量数据面](reactor.md) | 就绪事件如何驱动握手与接收；批量收割如何减少系统调用 |

### 第二步：理解核心实现（按需阅读）

| 文档 | 读完你能得到什么 |
|---|---|
| [RingBuf 字节流实现详解](ringbuf_byte_stream.md) | 逻辑偏移与物理偏移、回绕、内存序、批量写入、零拷贝读取；附正确性证明（选读）。先读 §1–3、§6、§8，§6.5 可跳过 |
| [RingChannel 内存序与原子性](ring_channel_memory_ordering.md) | 为什么位置必须是原子变量；release/acquire 如何建立 happens-before；`reader_wait` 为什么需要 `seq_cst` |
| [CPU 缓存与伪共享](cpu_cache.md) | 缓存行、MESI、伪共享；`RingHeader` 为什么按 64 字节对齐 |
| [消息序列化分层](codec_layers.md) | POD/protobuf 如何变成 payload；帧头、类型标识与零拷贝读取的关系 |
| [SCM_RIGHTS](scm_rights.md) | fd 编号为什么不能跨进程直接使用；`sendmsg`/`recvmsg` 如何传递内核对象引用 |
| [memfd_create 与 mmap](memfd_create_mmap.md) | 共享内存的建立、镜像映射与资源释放（可与第一步重复看） |

### 第三步：性能与调优

| 文档 | 读完你能得到什么 |
|---|---|
| [环容量调优报告](ring_capacity_tuning.md) | 环容量为什么不是越大越好；TLB/STLB、帧数、包长、batch 如何影响吞吐；多 IO 线程如何按核扩展 |
| [eventfd 与 Socket 通知对比](eventfd_vs_socket.md) | 两种唤醒方式的内核路径、延迟与吞吐差异；eventfd 为什么轻量 |
| [SHM busy 轮询](shm_busy_poll.md) | busy 模式的运行机制、代价与适用边界 |

### 第四步：历史记录与审计（按需，不是入门读物）

| 文档 | 性质 |
|---|---|
| [RingBuf 验证记录（2026-11-21）](ringbuf_validation_2026-11-21.md) | 历史验证证据 |
| [RingBuf 协议闭包审计](ringbuf_protocol_closure_2026-11-21.md) | 历史审计 |
| [RingBuf 正确性证明审计](ringbuf_proof_audit_2026-11-21.md) | 历史审计 |
| [RingBuf RC11 验证](ringbuf_rc11_validation_2026-11-21.md) | 历史验证 |
| [shmipc-go 实现分析](shmipc_go_analysis.md) | 外部项目调研 |
| [shmipc-go 历史数据对比](shmipc_go_historical_comparison.md) | 历史数据对照 |
| [SHM vs Socket 基准](shm_vs_socket_bench.md) | 历史基准 |
| [DPDK 19.11 构建笔记](dpdk_19.11_build_notes.md) | 环境构建记录 |

历史文档中的接口、默认值和结论可能已经变化；当前行为以源码和最新报告为准。
`docs/evidence/` 保存历史审计的原始日志与模型证据，按需查阅，不是阅读材料。

## 可视化

- `ringbuf_visualizer.html`：环形缓冲区的位置与回绕示意。
- `data_flow_visualizer.html`：消息从应用到对端的数据流动画。

## 术语速查

| 术语 | 含义 |
|---|---|
| RingBuf / 环 | 纯字节流的 SPSC 环形缓冲区；只负责字节，不负责消息边界 |
| RingChannel | 两个方向各一条 RingBuf，加上握手、fd 交换和通知机制 |
| 镜像映射 | 同一数据区在虚拟地址上连续映射两圈，让跨环尾的消息可以用一段连续地址访问 |
| 热页集 | 一段时间内真正被反复访问的页；不等于映射页数 |
| STLB | 第二级 TLB；本机 1536 项，4 KiB 页下覆盖 6 MiB |
| eventfd | 内核提供的事件计数 fd；这里只用于唤醒，不承载数据 |
| 业务线程 / IO 线程 | 生产消息的线程 / 负责环操作、序列化与通知的线程 |
| `write_pos` / `read_pos` | 单调递增的逻辑字节偏移；物理位置用 `pos & (Capacity-1)` 计算 |

更完整的术语解释见[环容量调优报告的附录 A](ring_capacity_tuning.md#附录-a术语表)。

## 阅读约定

- 每篇文档开头都有“读完你能得到什么”；先看它，再决定是否深入。
- 性能数字都依赖 CPU、内核、页大小和负载；引用时连同环境一起看。
- 看到不熟悉的名词，先查本页术语表或对应文档的基础知识章节，不要跳读实现细节。
- 历史文档用于追溯“当时为什么这样设计”，不要当作当前接口说明。

## 写作约定（给后续文档）

- 标题用陈述句，不用问句；需要设问时放在正文里作为过渡，不要作为章节标题。
- 每篇开头给出“一句话”和“读完你能得到什么”，让读者先知道这篇解决什么问题。
- 先给整体图景，再拆部件；每个部件先说职责，再说实现细节。
- 术语首次出现时解释，或链接到术语表；不要假设读者已经知道上一个文档的符号。
- 性能数据必须带环境、负载和单位；历史数据要注明日期和不可直接比较的原因。
