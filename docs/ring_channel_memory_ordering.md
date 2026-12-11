# RingChannel 内存序与原子性

> 一句话：`write_pos` 和 `read_pos` 必须是 `std::atomic<uint64_t>`，写方用
> `release` 发布位置、读方用 `acquire` 观察位置，才能保证“数据先写、位置后发布”
> 在两个进程之间成立。
>
> 读完你能得到什么：
> - 说清原子变量解决的两个问题：撕裂读写与可见性顺序；
> - 能画出写方 `release` 与读方 `acquire` 之间的 happens-before 关系；
> - 知道 x86 上 `release/acquire` 为什么几乎免费，以及 `reader_wait` 为什么还需要
>   `seq_cst` 栅栏。
>
> 阅读路线：第 1 节是必须掌握的原理；第 2 节解释按需通知的额外约束；第 3 节是
> 写代码时的检查清单。只关心使用的读者记住一句话即可：**先写数据，再用
> `release` 发布位置；先 `acquire` 读位置，再读数据。**
>
> 相关文档：环的完整读写流程见 [RingBuf 字节流实现详解](ringbuf_byte_stream.md)；
> 通道的整体结构、握手和通知见 [RingChannel 技术文档](ring_channel.md)；
> 缓存行与伪共享的硬件背景见 [CPU 缓存与伪共享](cpu_cache.md)。

## 1. 原子变量解决的两个问题

`RingHeader` 中的 `write_pos` 和 `read_pos` 声明为 `std::atomic<uint64_t>`，而不是
普通 `uint64_t`。原因不是“原子操作更快”，而是普通变量在跨进程场景下无法同时保证
下面两件事。

### 1.1 防止撕裂读写

`write_pos` 和 `read_pos` 是 8 字节的 `uint64_t`。在 32 位系统上，一次普通的 64 位
写入会被拆成两条 32 位指令：

```text
普通 uint64_t 写入（32 位系统）:
  store [addr],   low_32     ← 先写低 4 字节
  store [addr+4], high_32    ← 再写高 4 字节

如果读方在两条指令之间读取：
  高位是旧值、低位是新值 → 得到一个从未存在过的中间值
```

`std::atomic<uint64_t>` 保证 load/store 不可分割，不会读到半新半旧的值。

在 64 位 x86 上，对齐的 64 位读写本身就是原子的，`atomic` 的 tearing 防护开销为零。
但代码不应依赖平台假设。库里用
`static_assert(std::atomic<uint64_t>::is_always_lock_free)` 强制要求 lock-free：
共享内存上的原子变量若退化为进程内的互斥锁，另一个进程无法执行解锁，会直接死锁。

### 1.2 控制内存可见性顺序

这是使用原子变量的核心原因。两个进程各自有独立的 CPU 缓存和 store buffer。
没有内存序约束时，一个进程的写入对另一个进程**不保证可见，也不保证顺序**。

```text
写方 CPU                                  读方 CPU
─────────                                 ─────────
memcpy(payload)          ①
write_pos = new_val      ②               load write_pos → 看到 new_val
                                          memcpy(payload) → 可能读到旧数据！
```

风险在于 CPU 和编译器都可能重排指令。如果 ② 被提前到 ① 之前执行（或 ① 的结果
还留在 store buffer 中没有刷出），读方看到了新的 `write_pos`，但 payload 数据还没
就绪，于是读到脏数据。

`atomic` + `release/acquire` 建立了先行发生（happens-before）关系：

```text
写方                                      读方
─────                                    ─────
memcpy(payload)
write_pos.store(release)  ①             write_pos.load(acquire)  ②
       │                                        │
       │  release 保证：                         │  acquire 保证：
       │  ① 之前的所有写入                       │  ② 之后的所有读取
       │  不会被重排到 ① 之后                    │  不会被重排到 ② 之前
       │                                        │
       └──── 当 ② 看到 ① 的值时 ────────────────┘
              payload 一定已经对读方可见
```

环上的配对关系是固定的：

| 操作 | 内存序 | 原因 |
|---|---|---|
| 写方读 `write_pos` | `relaxed` | 只有写方修改它，没有竞争 |
| 写方读 `read_pos` | `acquire` | 必须看到读方最新的 `release`，确认空间已释放 |
| 写方写 `write_pos` | `release` | payload 的 `memcpy` 必须先于位置更新对读方可见 |
| 读方读 `read_pos` | `relaxed` | 只有读方修改它，没有竞争 |
| 读方读 `write_pos` | `acquire` | 必须看到写方 `release` 之前的所有写入（payload） |
| 读方写 `read_pos` | `release` | 通知写方这段空间已经可以复用 |

### 1.3 不使用 atomic 的后果

假设把两个位置改成普通 `uint64_t`，会出现两层问题：

1. **编译器重排**：编译器认为 `write_pos = ...` 与前面的 `memcpy` 没有数据依赖，
   可能把赋值提前到 `memcpy` 之前。读方看到新 `write_pos` 时，payload 还没写入。
2. **CPU 重排与缓存不可见**：即使编译器没有重排，CPU 的 store buffer 和缓存一致性
   协议也不保证写入顺序对其他核心可见。写方的 `memcpy` 结果可能还躺在 store buffer
   里，读方就已经看到了更新的 `write_pos`。

`atomic` 同时解决这两层问题：既阻止编译器重排，又插入必要的硬件屏障（或利用硬件
内存模型提供的保证）。

### 1.4 在 x86 上的实际开销

x86 是 TSO（Total Store Order）架构，硬件保证：

- 所有 store 按程序顺序对其他核心可见；
- 所有 load 按程序顺序执行。

因此 `acquire` load 和 `release` store 不需要额外的硬件屏障指令，编译器只需禁止
自身的指令重排。在 x86 上，`atomic` + `acquire/release` 的性能与普通变量访问几乎
相同——这是零成本的正确性保障。

唯一的例外是 `reader_wait` 握手用到的 `seq_cst` 栅栏：它要求“先 store、后 load
另一个变量”也保持顺序，而 TSO 允许 store→load 重排，所以 x86 上会生成真正的栅栏
指令（`mfence` 或带 `lock` 前缀的指令）。这部分开销只出现在发布数据后的
`ShouldNotify` 和读方睡眠前的 `ArmReaderWait`，不会在每次读写的热路径上逐字节累加。

在 ARM/RISC-V 等弱内存序架构上，`acquire` 和 `release` 会生成对应的屏障指令
（如 ARM 的 `dmb` / `ldar` / `stlr`），存在少量性能开销，但这是弱内存序架构上
正确性的必要代价。

## 2. 按需通知为什么还需要 seq_cst

`reader_wait` 让写方只在读方即将睡眠时才写一次 eventfd。它引入了一个新的同步问题：
写方要判断“读方是否真的睡了”，读方要判断“写方是否真的没有新数据”。两端都是
“先写自己的标志，再读对方的标志”：

```text
读方 (ArmReaderWait)                 写方 (ShouldNotify)
────────────────────                 ────────────────────
                                     store write_pos [release]   ← 发布数据
store reader_wait = Waiting          fence(seq_cst)
fence(seq_cst)                       load  reader_wait
load  write_pos → 与基线比较          Waiting → exchange(Awake)，抢到者通知
                                     Awake   → 不通知
  变了 → 撤销标志，继续读，不睡
  没变 → 可以睡眠 (poll)
```

两端各自“先写、栅栏、再读对方变量”，构成 Dekker 式配对：两边至少有一方能看到
对方的写入，因此不会丢唤醒。如果去掉 `seq_cst` 栅栏，x86 允许写方的
`store write_pos` 与 `load reader_wait` 重排，也允许读方的
`store reader_wait` 与 `load write_pos` 重排，双方就可能同时得出“对方没有更新”的
结论，读方带着未处理的数据睡去。

使用 `reader_wait` 时必须遵守两条规则：

1. 读方的基线 `seen_write` 必须在**读环之前**取（`RingChannel::WritePos()`）。
   如果读完之后才取，期间到达的数据会被算进基线，复查时看不出变化，读方会带着
   未处理的数据睡去。
2. `PrepareWait` 返回 `false` 表示有新数据，不得睡眠，应继续读取。

从未调用过 `PrepareWait` 的读方（直接使用裸通道的程序），标志保持初值
`kReaderNotifyAlways`，写方每次都通知，行为与引入 `reader_wait` 之前一致。

## 3. 正确性检查清单

修改环、codec 或通知逻辑时，逐项确认：

- 写方是否在所有 payload 字节写入完成之后，才以 `release` 发布 `write_pos`。
- 读方是否先以 `acquire` 观察 `write_pos`，再读取 payload。
- 读方是否在消费完成后才以 `release` 发布 `read_pos`，且写入长度不超过可读字节数。
- 共享内存上的原子变量是否满足 `is_always_lock_free`。
- `reader_wait` 的基线是否在读环之前获取；`PrepareWait` 返回 `false` 时是否继续读。
- 新增的跨进程标志是否需要 `seq_cst`；如果需要，两端是否都按“先写、栅栏、再读”
  的顺序执行。

## 4. 小结

- 原子变量解决撕裂读写和可见性顺序两个问题，后者才是使用 `release/acquire` 的原因。
- 写方“先数据、后位置”，读方“先位置、后数据”，构成一条 happens-before 链。
- x86 的 TSO 让 `release/acquire` 几乎免费；`reader_wait` 的 `seq_cst` 是唯一需要
  真正栅栏的地方。
- 任何新的跨进程标志都要重新检查内存序，不能只依赖“看起来会按顺序执行”。

环上的具体读写流程见 [RingBuf 字节流实现详解](ringbuf_byte_stream.md) 第 8 节；
通道握手与 eventfd 通知见 [RingChannel 技术文档](ring_channel.md) 第 4 节。
