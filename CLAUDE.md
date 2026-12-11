# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

shm-cpp is a high-performance Linux IPC library using lock-free SPSC byte ring buffers over shared memory. It provides zero-copy message passing for variable-length messages (1B to ~4MB) through a readiness-based API (`Reactor` / `Acceptor` / `Connection`): the reactor reports which fds are ready, the caller decides what to do — no callbacks, no completion queue. Non-template code is compiled into a static library; template code stays header-only. C++17, Linux-only.

## Build

```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)
```

产物包含静态库 `libshm_ipc.a`：`common` / `error` / `channel` / `reactor` / `acceptor` / `connection` / `detail/fd_exchange` 的非模板实现编译进库；模板部分（`ringbuf.h` / `ring_channel.h` / `frame_reader.h` / `codec.h` / `message_codec.h`）仍为纯头文件，新增 `.cc` 时必须同步加进 `CMakeLists.txt` 的源文件列表（不使用 glob）。

拆分的实测代价：batch=1 持平，batch 1–64 吞吐比 header-only 低约 4%（交替 4 轮区间不重叠）。已排除热路径被移出头文件、静态库存在热路径符号副本、LTO 三种解释；硬件计数器两版几乎一致，差异归因于代码布局。热路径函数（`TryReceiveBatch` / `Publish` / `ReserveSend` / `CheckPeer` / `ArmWait`）必须留在头文件，否则会再叠加一次真实的调用开销。

不要开启 LTO：实测 `CMAKE_INTERPROCEDURAL_OPTIMIZATION=ON` 会让 batch 吞吐从 3.03M 降到 2.90M RPC/s（−4.3%），而它与拆分无关（header-only+LTO 2.900M ≈ 静态库+LTO 2.895M）。

保留 `-mtune`：CMake 默认 `SHM_IPC_TUNE=native`（x86-64 上的 GCC/Clang，`-DSHM_IPC_TUNE=` 可关闭）。GCC 的 generic 调优会把 1 KiB 级常量尺寸 `memcpy` 内联成 `rep movsq`，写环时目标行逐个 RFO；同一负载下 generic 调优比按微架构调优低约 20%（3.13M vs 3.78M RPC/s，区间不重叠）。`-O3`、PGO 在调优之上都没有可测增益，不要为此加构建步骤。库是头文件模板，使用者需在自己的编译单元上为部署目标指定同样的 `-mtune`。

Produces: `reactor_echo_server`, `reactor_echo_client`, `bench_reactor_server`, `bench_reactor_echo`, `bench_decoded_server`, `bench_shm`, `bench_socket`, `bench_batch`, `bench_codec`, and the `test_*` targets listed below. `./build.sh --test` configures, builds and runs the whole suite.

## Run Tests

```bash
./build/test_codec               # 帧层 Send/FrameReader + 裸通道跨进程
./build/test_ringbuf_wrap
./build/test_ringbuf_boundary    # 满环/Reserve/空指针/moved-from/SPSC 压测
./build/test_ringbuf_model       # ringbuf_* 模型检查（~4s）
./build/test_ringbuf_process
./build/test_reactor             # Reactor/Channel：Attach/Detach、Wait 超时、revents
./build/test_connection          # Connection/Acceptor：握手、超时、背压、对端退出、裸通道互通
./build/test_random_batch
```

No test framework — tests use `assert()` and print `=== TEST PASSED ===` on success. Test targets are built with `-UNDEBUG` so asserts stay live in Release builds. `test_codec` forks a child process (sender) and uses socketpair for IPC.

## Run Benchmarks

```bash
./build/bench_shm      # 裸 ring ping-pong（fork + socketpair，busy-poll）
./build/bench_socket   # unix socket echo ping-pong (baseline)
./build/bench_batch    # batch write throughput
./build/bench_codec    # Encode / Decode / Send vs raw TryWrite per-frame cost

# readiness 风格 1KiB 随机 batch（两个终端，各自绑核）：
./build/bench_reactor_server /tmp/shm-bench.socket 1        # 第二参数 1 = busy 轮询
./build/bench_reactor_echo /tmp/shm-bench.socket 1 64 10 1   # PATH BUSY BATCH_MAX SECONDS SEED [BATCH_MIN]
```

Benchmark memo (2026-12-01): do not measure or report SHM eventfd any more. SHM always means busy polling; label it `SHM` in tables/plots. The SHM-vs-socket, controlled-API and chain harnesses were removed together with the legacy interface; the directories under `bench/results/` are historical records only. New measurements use `bench_reactor_server` / `bench_reactor_echo` (SHM busy) against the raw `bench_socket` baseline, and only the latest run is kept under `bench/results/`.

## Architecture

```
include/shm_ipc/
  channel.h / .cc  — 一个 fd 的就绪订阅（fd + events + revents），取值函数 inline
  reactor.h / .cc  — readiness 多路复用：Wait 只回填 revents，不调用用户代码
  acceptor.h / .cc  — 监听 Unix socket，TryAccept 非阻塞握手（ConnectionOptions::handshake_timeout）
  connection.h / .cc — 可移动连接：Connect / TryReceive[Batch] / TrySend[Messages] / ReserveSend+CommitSend / Progress / Attach
                        （数据面在 .h 里 inline，握手与生命周期在 .cc）
  endpoint.h        — Unix socket 路径（拒绝嵌入 NUL / 过长路径）
  message_codec.h   — PodMessageCodec<T> / ProtobufMessageCodec<T>（编译期 codec 概念：EncodedSize / Encode / Decode）
  buffer.h          — ConstBuffer / MutableBuffer / MessageView
  detail/             — FdExchange（非阻塞 SCM_RIGHTS，含 .cc）、ChannelAccess（环与 fd 访问）、NonCopyable
  error.h / .cc     — 统一错误码 ErrorCode + errno 归类（公共 API 不抛显式异常）
  ringbuf.h         — Lock-free SPSC byte ring buffer (template, all static methods on raw shm pointer)
  common.h / .cc    — RAII wrappers (UniqueFd, MmapRegion), fd passing (SCM_RIGHTS), memfd/eventfd creation
  ring_channel.h    — Bidirectional channel: two RingBufs + memfd creation + fd exchange handshake + eventfd notify
  codec.h           — Frame layer: [MsgHeader 8B][payload] Encode/Decode + Send (StartBatch → TryWrite×2 → Flush)
  frame_reader.h    — FrameReader: zero-copy stateful stream frame extractor (Peek + CommitRead)
src/
  reactor_echo_server.cpp / reactor_echo_client.cpp — readiness 风格 echo 示例（bench_reactor_server / bench_decoded_server 由同一服务端源码构建）
```

Namespace: `shm` (headers live in `include/shm_ipc/`). Default ring capacity: 8MB (template parameter).

## Code Conventions

- **Language**: C++17, Linux-only (memfd_create, timerfd, eventfd, SCM_RIGHTS)
- **Style**: Modified Google C++ Style (see `cpp-style.md` and `.clang-format`)
  - 4-space indentation, no tabs
  - Allman brace style (braces on new lines)
  - PascalCase for classes, structs, and functions (e.g. `TryWrite`, `CreateMemfd`)
  - snake_case for variables; class members have trailing `_` (e.g. `fd_`, `write_pos`)
  - Constants: `k` + PascalCase (e.g. `kMaxClients`)
  - Globals: `g` + PascalCase (e.g. `gLoop`, `gReaders`)
  - Namespaces: lowercase (e.g. `shm`)
- **Include guards**: `#ifndef SHM_IPC_<FILE>_HPP_` / `#define` / `#endif`
- **Comments**: Chinese Doxygen-style comments (`@brief`, `@param`, `@return`)
- **静态库 + 模板头文件**：非模板实现放进同目录的 `.cc`（`add_library(shm_ipc STATIC ...)`），模板实现留在 `.h`；数据面热路径（`TryReceiveBatch` / `Publish` / `ReserveSend` / `CheckPeer`）必须保持 inline，搬进 `.cc` 会失去跨编译单元内联
- **File extensions**: `.h` for headers, `.cc` for source files
- **Error handling**: return `shm::ErrorCode`, callers must check it; no new `try`/`catch`/`throw`, allocation failure returns `kNoMemory` via non-throwing allocation (see `AGENTS.md`)

## Dependencies

Linux system headers plus pthread (INTERFACE target links `Threads::Threads`). Optional: protobuf (under `3rd/protobuf`) enables `ProtobufMessageCodec<T>` targets.

## Key Design Decisions

- SPSC (not MPMC) — one producer, one consumer per direction; no CAS loops needed
- `memfd_create` (not `shm_open`) — anonymous memory, no filesystem cleanup
- `eventfd` for cross-process notification — shared via SCM_RIGHTS during handshake; busy polling skips the write when the reader is awake
- `poll` (not `epoll`) — few connections per reactor, poll is simpler and sufficient
- `timerfd` (not SIGALRM) — per-timer independent deadlines, works with poll
- 数据面批量收割 — `TryReceiveBatch` 一次 `Peek` 整段连续快照、内联解析 `MsgHeader`、循环填充调用方数组、**一次** `CommitRead`；批量上限由调用方的数组容量决定
- 控制面是 readiness 模型 — `Reactor::Wait` 只把 revents 写回各 `Channel`，不调用任何用户代码；没有回调、没有完成队列、没有操作对象，因此也不需要引用计数与"恰好一次完成"的收尾路径
- 非阻塞发送快路径 — `TrySend`/`TrySendMessages` 直接 Reserve + Encode 写入 ring；`kWouldBlock` 时发布已完成的完整前缀，`committed` 给出前缀长度，已发布消息不可重发
- 零拷贝写 — `ReserveSend` 在写环预留整帧并写入帧头，调用方直接填充 payload，`CommitSend` 提交并发布；多帧批量用 `CommitSendDeferred()` 逐帧提交、整批一次 `NotifyPeer()` 发布（单次 write_pos release store + 单次 eventfd）。省掉"调用方缓冲区 → 环"的一趟遍历；实测 1 KiB 无提升（数据整块在 L1 里），8 KiB 省 8%、64 KiB 省 16%（超出 L1 后多一趟要付带宽代价）。数据已在内存里、仍需 memcpy 进预留空间时与 `TrySend` 无差别。预留期间独占写位置，其他发送接口返回 `kWouldBlock`
- 公共 API 不抛显式异常 — 失败返回 `shm::ErrorCode`（`error.h`），系统调用 errno 通过可选的 `int* sys_errno` 出参返回；对象生产接口统一用出参（`CreateRingChannel`/`StartBatch`/`CreateMemfd`/`CreateEventfd`/`ListenUnixSocket`/`ConnectUnixSocket`/`FdExchange::Send`/`Receive`）
- `UriToPath` 返回 `std::string_view` — 握手路径不再分配 `std::string`；`Endpoint` 把路径存在栈上 `sockaddr_un::sun_path`，`Acceptor::CleanupPath` 直接 unlink 该缓冲
- Channel 是侵入式注册对象 — 移动 `Connection` 会自动从 Reactor 注销，放入会扩容移动元素的容器（`std::vector`）后必须重新 `Attach`；用 `std::deque` 可避免移动
- busy 轮询与 reader_wait 互斥 — `SetBusyPolling(true)` 后对端不再写通知 eventfd，不能退回 poll 等待；就绪状态只在 `Reactor::Wait` 时刷新，处理完要 `ClearReady()`，否则 busy 循环会反复按同一次事件做系统调用
- 数据区页对齐 + 镜像映射 — `kRingDataOffset=4096`，`RingChannel` 通过 `MmapRegion::MapMirrored` 把数据区连续映射两圈；跨环尾读写单次 memcpy、`Peek` 永远单段。镜像失败时自动退化为普通映射，两段路径保持可用
- 按需通知（reader_wait）— RingHeader 增加独立缓存行的 `reader_wait`（192B）；读方读空后经 `RingChannel::PrepareWait(seen_write)`（置标志 → seq_cst 栅栏 → 复查 write_pos）声明睡眠，写方 `NotifyPeer` 内 `Ring::ShouldNotify` 仅在读方等待时写一次 eventfd。初值 `kReaderNotifyAlways`，未调用 PrepareWait 的读方（test_codec 等裸通道使用者）行为不变。`Connection::TryReceiveBatch` 已接入；基线 `seen` 必须在读环**之前**取，否则丢唤醒（test_ringbuf_boundary Test 17/18 回归）
- 轮询读方免栅栏 — `SetBusyPolling` 把 `reader_wait` 置为 `kReaderPolling`，`ShouldNotify` 读到该状态直接返回，不执行 seq_cst 栅栏也不写 eventfd：轮询读方永不睡眠，与发布不构成 Dekker 竞争，读到旧值只会多写一次通知。非 busy 路径的写侧栅栏不能删——读方会从 awake 迁移到 waiting，栅栏是防丢唤醒的必要条件
- 写侧 `read_pos` 快照只在环过半时刷新 — `Connection` 的 `send_batch_` 在握手完成时绑定并随连接移动，`BatchWriter` 的 `Reserve`/`TryWrite`/`FreeBytes` 只在 `w_ - r_ > Capacity/2` 时重读对端 `read_pos`。对端只会推进 `read_pos`，旧快照算出的占用是安全上界；未过半时任何合法写入（≤ Capacity/2）必然放得下，所以判定结果与每次重读完全等价，而正常负载下写侧不再每条消息都吃一次对端刚写过的缓存行的跨核 miss。`FreeBytes` 因此不再是 `const`（它现在会刷新快照）
- Ring capacity must be power of 2 (bitmask for physical offset)
- Max single message = Capacity/2 (guarantees contiguous free space always available); `ChannelBatchWriter` 分块写入可接近 Capacity，FrameReader 的 -3 上限为 Cap - 8
- Pure byte-stream ring buffer — no framing at ringbuf layer; codec layer adds type-tagged frames on top
- 库代码不再使用异常 — `codec.h::Send` 直接 `StartBatch` + `TryWrite(header)` + `TryWrite(payload)` + `Flush`，任一 TryWrite 失败即 `Cancel()` 返回 -1，不发布半截帧；带回调的 `SendFrame`/`SendFrameBatch` 已删除
- memfd 创建即封印（F_SEAL_SHRINK|F_SEAL_GROW）— 防恶意对端握手后 ftruncate 缩小文件使接收方读映射越界（SIGBUS）；seal 不影响已建立的可写映射
- 握手校验对端 memfd 尺寸 — 收到 memfd 后先 fstat 比对 `Ring::kShmSize` 再 mmap；两端 Capacity 不一致或恶意 0 字节 fd 会直接拒绝（`kSizeMismatch`），而不是在环尾访问时 SIGBUS（test_codec Test 16 回归）
- FrameReader 回退缓冲按需增长 — `BufSize` 仅作初始 reserve，跨环尾的大帧不再因 64KB 固定缓冲被判毒帧丢弃；`-2` 仅表示显式配置的 `MaxBufSize` 上限被超过
- BatchWriter 契约收紧 — moved-from 对象拒绝写入；`CommitReserve` 在 release 下也校验"已 Reserve 且长度一致"；`CommitRead`/`RewindTo` 越界时 debug assert、release 钳制
- `detail::FdExchange` 是握手 SCM_RIGHTS 记录的唯一实现 — 同步握手传 deadline（kWouldBlock → poll 等待），`Connection` 的增量握手不传（直接返回 kWouldBlock）；复用同一实例收发第二条记录前必须 `Reset()`
- RingBuf::Init 原地构造 RingHeader — 原子对象必须有生命周期起点（不能只对 mmap 原始内存 memset），并校验 64B 对齐
