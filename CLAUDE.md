# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

shm-cpp is a high-performance Linux IPC library using lock-free SPSC byte ring buffers over shared memory. It provides zero-copy message passing for variable-length messages (1B to ~4MB) through an Asio-style async API (`IoContext` / `Acceptor` / `Connection` / `SteadyTimer`). Header-only, C++17, Linux-only.

## Build

```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)
```

Produces: `async_echo_server`, `async_echo_client`, `bench_async_server`, `bench_async_echo`, `bench_decoded_server`, `bench_shm`, `bench_socket`, `bench_batch`, `bench_codec`, and the `test_*` targets listed below (plus `test_async_protobuf`, `test_batched_send_protobuf` when protobuf is found under `3rd/protobuf`). `./build.sh --test` configures, builds and runs the whole suite.

## Run Tests

```bash
./build/test_codec               # 帧层 Send/FrameReader + 裸通道跨进程
./build/test_ringbuf_wrap
./build/test_ringbuf_boundary    # 满环/Reserve/空指针/moved-from/SPSC 压测
./build/test_ringbuf_model       # ringbuf_* 模型检查（~4s）
./build/test_ringbuf_process
./build/test_async_context       # IoContext：停止/恢复、post、定时器
./build/test_async_connection    # Connection/Acceptor：握手、背压、裸通道互通
./build/test_batched_receive
./build/test_batched_send
./build/test_random_batch
```

No test framework — tests use `assert()` and print `=== TEST PASSED ===` on success. Test targets are built with `-UNDEBUG` so asserts stay live in Release builds. `test_codec` forks a child process (sender) and uses socketpair for IPC.

## Run Benchmarks

```bash
./build/bench_shm      # 裸 ring ping-pong（fork + socketpair，busy-poll）
./build/bench_socket   # unix socket echo ping-pong (baseline)
./build/bench_batch    # batch write throughput
./build/bench_codec    # Encode / Decode / Send vs raw TryWrite per-frame cost

# Asio 风格 1KiB 随机 batch（两个终端，各自绑核）：
./build/bench_async_server /tmp/shm-bench.socket 1          # 第二参数 1 = busy 轮询
./build/bench_async_echo /tmp/shm-bench.socket 1 64 10 1     # PATH BUSY BATCH_MAX SECONDS SEED [BATCH_MIN]
```

Benchmark memo (2026-12-01): do not measure or report SHM eventfd any more. SHM always means busy polling; label it `SHM` in tables/plots. The SHM-vs-socket, controlled-API and chain harnesses were removed together with the legacy interface; the directories under `bench/results/` are historical records only. New measurements use `bench_async_server` / `bench_async_echo` (SHM busy) against the raw `bench_socket` baseline, and only the latest run is kept under `bench/results/`.

## Architecture

```
include/shm_ipc/
  async.hpp           — 公共入口：IoContext / Acceptor / Connection / SteadyTimer / message_codec
  io_context.hpp      — 完成队列 + Executor + poll Reactor；SetBusyPolling 控制 busy 轮询与控制 fd 检查间隔
  acceptor.hpp        — 监听 Unix socket，AsyncAccept 非阻塞握手（ConnectionOptions::handshake_timeout）
  connection.hpp      — 可移动连接：AsyncConnect / StartReceive / TrySend[Messages] / AsyncSend / AsyncReceive
  steady_timer.hpp    — timerfd 封装，AsyncWait 只向回调交付 ErrorCode
  endpoint.hpp        — Unix socket 路径（拒绝嵌入 NUL / 过长路径）
  message_codec.hpp   — PodMessageCodec<T> / ProtobufMessageCodec<T>（asio 风格 codec 概念）
  buffer.hpp          — ConstBuffer / MutableBuffer / MessageView
  detail/             — Reactor、Channel（fd 就绪分发）、operations.hpp（具名回调操作）、
                        ConnectionState（DrainStream 收割路径）、AcceptQueue、FdExchange、ChannelAccess
  error.hpp           — 统一错误码 ErrorCode + errno 归类（公共 API 不抛显式异常）
  ringbuf.hpp         — Lock-free SPSC byte ring buffer (template, all static methods on raw shm pointer)
  common.hpp          — RAII wrappers (UniqueFd, MmapRegion), fd passing (SCM_RIGHTS), memfd/eventfd creation
  ring_channel.hpp    — Bidirectional channel: two RingBufs + memfd creation + fd exchange handshake + eventfd notify
  codec.hpp           — Frame layer: [MsgHeader 8B][payload] Encode/Decode + Send (StartBatch → TryWrite×2 → Flush)
  frame_reader.hpp    — FrameReader: zero-copy stateful stream frame extractor (Peek + CommitRead)
src/
  async_echo_server.cpp / async_echo_client.cpp — Asio 风格 echo 示例（bench_async_server / bench_decoded_server 由同一服务端源码构建）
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
- **Header-only library**: INTERFACE CMake target, no .cpp for the library itself
- **File extensions**: `.hpp` for headers, `.cpp` for source files
- **Error handling**: return `shm::ErrorCode`, callers must check it; no new `try`/`catch`/`throw`, allocation failure returns `kNoMemory` via non-throwing allocation (see `AGENTS.md`)

## Dependencies

Linux system headers plus pthread (INTERFACE target links `Threads::Threads`). Optional: protobuf (under `3rd/protobuf`) enables `ProtobufMessageCodec<T>` targets.

## Key Design Decisions

- SPSC (not MPMC) — one producer, one consumer per direction; no CAS loops needed
- `memfd_create` (not `shm_open`) — anonymous memory, no filesystem cleanup
- `eventfd` for cross-process notification — shared via SCM_RIGHTS during handshake; busy polling skips the write when the reader is awake
- `poll` (not `epoll`) — few connections per context, poll is simpler and sufficient
- 回调类型擦除只写两处 — `detail::Channel::Bind/BindProbe` 负责就绪回调，`detail/operations.hpp`（`ConnectHandler` / `ReadHandler` / `WriteHandler` / `StreamHandler`）与 `io_context.hpp`（`WaitHandler` / `PostedHandler`）负责完成回调；两者都存普通函数指针而非虚函数，公共头文件里不再出现函数内声明的 operation struct，数据面 `StreamHandler::deliver` 仍是每条消息一次的直接调用
- `timerfd` (not SIGALRM) — per-timer independent deadlines, works with poll
- 数据面收割而非逐消息完成 — `StartReceive` 注册一次；`IoContext::Run` 每轮 `reactor_.Probe()` → `ConnectionState::Progress(true)` → `DrainStream()`：Peek 整段连续快照、内联解析 `MsgHeader`、函数指针直接投递，默认每轮最多 `max_messages_per_turn`(256) 条；busy 模式每 `control_interval`(256) 轮 spin 才 poll 一次控制 fd
- 控制面 Asio 语义 — 连接/接受/定时器延迟且恰好一次完成；正常消息不经过完成队列，只有终止通知入队；`Post()` 跨线程使用独立队列 + eventfd 唤醒
- 同步非阻塞快路径 — `TrySendMessage(s)` 直接 Reserve + Encode 写入 ring；`kWouldBlock` 时不消费帧，`committed` 给出已提交前缀，已提交消息不可重发
- `IoContext::Run` 互斥 — 已在运行时再次调用返回 `kInvalidArgument`；无剩余 work 时自动退出，`Restart()` 后可再次 `Run()`
- 连接生命周期 — 未完成操作钉住 `ConnectionState`；`Close()`/析构取消等待中的操作且不调用应用回调；消息回调内可 `TrySend`/`PauseReceive`/`StopReceive`/`Close()`，不得重入接收或替换当前订阅；回调返回 `kWouldBlock` 时帧不被消费并进入暂停，需 `ResumeReceive()`
- 公共 API 不抛显式异常 — 失败返回 `shm::ErrorCode`（`error.hpp`），系统调用 errno 通过可选的 `int* sys_errno` 出参返回；对象生产接口统一用出参（`CreateRingChannel`/`StartBatch`/`CreateMemfd`/`CreateEventfd`/`ListenUnixSocket`/`ConnectUnixSocket`/`FdExchange::Send`/`Receive`）
- `UriToPath` 返回 `std::string_view` — 握手路径不再分配 `std::string`；`Endpoint` 把路径存在栈上 `sockaddr_un::sun_path`，`Acceptor::CleanupPath` 直接 unlink 该缓冲
- 数据区页对齐 + 镜像映射 — `kRingDataOffset=4096`，`RingChannel` 通过 `MmapRegion::MapMirrored` 把数据区连续映射两圈；跨环尾读写单次 memcpy、`Peek` 永远单段。镜像失败时自动退化为普通映射，两段路径保持可用
- 按需通知（reader_wait）— RingHeader 增加独立缓存行的 `reader_wait`（192B）；读方读空后经 `RingChannel::PrepareWait(seen_write)`（置标志 → seq_cst 栅栏 → 复查 write_pos）声明睡眠，写方 `NotifyPeer` 内 `Ring::ShouldNotify` 仅在读方等待时写一次 eventfd。初值 `kReaderNotifyAlways`，未调用 PrepareWait 的读方（test_codec 等裸通道使用者）行为不变。`ConnectionState::DrainStream` 已接入；基线 `seen` 必须在读环**之前**取，否则丢唤醒（test_ringbuf_boundary Test 17/18 回归）
- Ring capacity must be power of 2 (bitmask for physical offset)
- Max single message = Capacity/2 (guarantees contiguous free space always available); `ChannelBatchWriter` 分块写入可接近 Capacity，FrameReader 的 -3 上限为 Cap - 8
- Pure byte-stream ring buffer — no framing at ringbuf layer; codec layer adds type-tagged frames on top
- 库代码不再使用异常 — `codec.hpp::Send` 直接 `StartBatch` + `TryWrite(header)` + `TryWrite(payload)` + `Flush`，任一 TryWrite 失败即 `Cancel()` 返回 -1，不发布半截帧；带回调的 `SendFrame`/`SendFrameBatch` 已删除
- memfd 创建即封印（F_SEAL_SHRINK|F_SEAL_GROW）— 防恶意对端握手后 ftruncate 缩小文件使接收方读映射越界（SIGBUS）；seal 不影响已建立的可写映射
- 握手校验对端 memfd 尺寸 — 收到 memfd 后先 fstat 比对 `Ring::kShmSize` 再 mmap；两端 Capacity 不一致或恶意 0 字节 fd 会直接拒绝（`kSizeMismatch`），而不是在环尾访问时 SIGBUS（test_codec Test 16 回归）
- FrameReader 回退缓冲按需增长 — `BufSize` 仅作初始 reserve，跨环尾的大帧不再因 64KB 固定缓冲被判毒帧丢弃；`-2` 仅表示显式配置的 `MaxBufSize` 上限被超过
- BatchWriter 契约收紧 — moved-from 对象拒绝写入；`CommitReserve` 在 release 下也校验"已 Reserve 且长度一致"；`CommitRead`/`RewindTo` 越界时 debug assert、release 钳制
- `detail::FdExchange` 是握手 SCM_RIGHTS 记录的唯一实现 — 同步握手传 deadline（kWouldBlock → poll 等待），Asio 增量握手不传（直接返回 kWouldBlock）；复用同一实例收发第二条记录前必须 `Reset()`
- RingBuf::Init 原地构造 RingHeader — 原子对象必须有生命周期起点（不能只对 mmap 原始内存 memset），并校验 64B 对齐
