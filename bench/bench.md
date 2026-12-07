# 基准程序

> 备忘（2026-12-01）：后续 bench 不再测量 SHM eventfd，SHM 一律指 busy 轮询，对照组为 Unix socket；表格与图例中写作 `SHM`。SHM-vs-socket 自动化脚本、旧接口受控对照与 chain 基准已随旧接口一并删除；`results/` 下的目录是历史记录，不能从当前源码树复现。新结果只保留最近一次。

## 当前程序

| 目标 | 内容 |
| --- | --- |
| `bench_shm` / `bench_socket` | 裸传输层 ping-pong：`fork()` + `socketpair()`。SHM 侧零拷贝读（`peek_read`/`commit_read`）+ busy-poll，无 eventfd；socket 侧为 Unix socket echo。输出 RTT 与吞吐。`bench_socket [CLIENT_CPU] [SERVER_CPU]` 可把两端分别绑核（缺省不绑）；`bench_socket CLIENT_CPU SERVER_CPU MSG_SIZE [ROUNDS]` 只跑一档包长，用于与 SHM 逐档对比 |
| `bench_batch` | 单向写入：逐条写入 vs 批量写入，见 [bench_batch.md](bench_batch.md) |
| `bench_codec` | `Encode` / `Decode` 内存往返，`Send` + `FrameReader` 跨进程 vs 裸 `TryWrite` 的逐帧开销 |
| `bench_reactor_server` / `bench_reactor_echo` | readiness 接口 1KiB 随机 batch echo：双方批量收割 + 批量发布，客户端输出 JSON（`rpc_s`、`p50_ns`、`p99_ns`、`batch_mean`、`payload_bytes`）。`BATCH_MAX` 上限 2^20，超过环容量（约 8180 条）的 batch 由背压分多次 flush。末位可选参数 `PAYLOAD_BYTES` 指定后改为发送该长度的原始负载（前 8 字节放序号），用于按包长扫描 |
| `bench_decoded_server` | 与 `bench_reactor_server` 同源，服务端先解码为 POD 再回复（`SHM_ECHO_DECODE_REPLY`），用于评估 codec 开销 |

### 运行 readiness 风格基准

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
# 终端 1：PATH BUSY（1 = busy 轮询）
taskset -c 9  build/bench_reactor_server /tmp/shm-bench.socket 1
# 终端 2：PATH BUSY BATCH_MAX SECONDS SEED [BATCH_MIN]
taskset -c 13 build/bench_reactor_echo /tmp/shm-bench.socket 1 64 10 1      # 随机 batch 1–64
taskset -c 13 build/bench_reactor_echo /tmp/shm-bench.socket 1 1 10 1       # batch=1 串行 ping-pong
```

客户端测完自动退出，服务端需 SIGTERM/SIGINT 停止。两端务必绑定到不同的物理核：busy 侧每个进程会持续占用一个逻辑 CPU。冒烟参考（2026-12-07，本机，同会话交替取中位数，CMake 默认 `-DSHM_IPC_TUNE=native`）：随机 batch 1–64 约 3.78 M RPC/s，P50 5.9 µs；batch 1 约 1.13 M RPC/s，P50 0.70 µs。构建时请保留 `-mtune`：GCC 的 generic 调优会把 1 KiB 级常量尺寸 `memcpy` 展开成 `rep movsq`，同一负载下吞吐低约 20%（见归档）。

## 归档结果

见 [results/README.md](results/README.md)。当前保留两个目录：`2026-12-07_shm_vs_socket_sizes/`（SHM vs Unix socket 的 15 档包长扫描，64 B – 1 MiB）与 `2026-12-07_perf/`（热路径提效：同会话交替对比 `d9934b13`，batch 1–64 +25.4%、batch=1 +7.5%，含分项计量与未采用项）。之前的 socket 对照与拆分代价记录见 git 历史（`0b92b5c3`）。

## 历史数据：裸 ring vs Unix socket

以下为 2026-11 之前的传输层 busy-poll 测量，与当前 readiness 接口的结果应分别解读。

## 测试环境

- Linux 3.10.0, GCC 11.2.0, `-O2`
- `fork()` + `socketpair()` 两个进程分别运行 server/client
- Ping-pong echo：client 发一条 → server 原样回送 → client 收到后再发下一条
- 每组预热 1000 轮，不计入统计

## 测试结果

### Unix Socket

```
  msg_size     rounds     total_us     avg_rtt_ns  throughput_MB/s
        64     100000      1100469          11005            11.09
       256     100000       964557           9646            50.62
      1024      50000       457744           9155           213.34
      4096      50000       498028           9961           784.34
     65536      10000       316986          31699          3943.40
    524288       5000       638133         127627          7835.36
```

### Shared Memory (RingChannel, 零拷贝 + busy-poll)

```
  msg_size     rounds     total_us     avg_rtt_ns  throughput_MB/s
        64     100000        60406            604           202.08
       256     100000        56999            570           856.65
      1024      50000        43492            870          2245.38
      4096      50000        85818           1716          4551.79
     65536      10000       172507          17251          7246.10
    524288       5000      1614429         322886          3097.07
```

### 对比

| msg_size | Socket RTT (ns) | SHM RTT (ns) | SHM 加速比 |
|----------|-----------------|---------------|-----------|
| 64B      | 11,005          | 604           | **18.2x** |
| 256B     | 9,646           | 570           | **16.9x** |
| 1KB      | 9,155           | 870           | **10.5x** |
| 4KB      | 9,961           | 1,716         | **5.8x**  |
| 64KB     | 31,699          | 17,251        | **1.8x**  |
| 512KB    | 127,627         | 322,886       | 0.4x      |

## 优化说明

SHM benchmark 采用两项优化：

1. **零拷贝读（`peek_read`/`commit_read`）**：server echo 时直接从 read ring 取得数据指针，写入 write ring，省去一次 512KB 的 `memcpy`。
2. **去掉 `notify_peer()`**：busy-poll 模式下双方已在自旋等待，无需 eventfd 系统调用唤醒。

## 结论

- **小消息（64B ~ 1KB）**：共享内存 RTT 比 Unix socket 低 **10 ~ 18 倍**。socket 每次 `write`/`read` 需要用户态-内核态切换和内核 buffer 拷贝；共享内存直接在用户态 `memcpy` 到 mmap 区域，无系统调用开销。
- **中等消息（4KB ~ 64KB）**：共享内存仍有 **1.8 ~ 5.8 倍** 优势。
- **大消息（512KB）**：socket 更快（约 2.5x）。内核 socket 对大块数据传输有页面级优化，而 ring buffer 的 `memcpy` 在大消息下 cache 压力大。该场景下 memcpy 本身成为绝对瓶颈，非算法层面可优化。
- **适用场景**：共享内存方案在低延迟、小消息高频场景（金融交易、实时控制、游戏服务器内部通信）优势显著；大消息批量传输场景下 socket 仍具竞争力。

## 应用层忙轮询模式

readiness 接口通过 `Connection::SetBusyPolling(true)` 启用直接轮询接收，`bench_reactor_server` / `bench_reactor_echo` 以参数开启。调用方式、CPU 代价及控制 fd 检查契约见 [shm_busy_poll.md](../docs/shm_busy_poll.md)。应用层结果与上面的裸 ring 历史数据分别解读。
