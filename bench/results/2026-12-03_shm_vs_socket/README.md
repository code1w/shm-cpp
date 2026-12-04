# SHM vs Unix socket（2026-12-03）

按基准备忘（2026-12-02）执行：SHM 一律使用轮询模式（`bench_async_server PATH 1` + `bench_async_echo PATH 1 ...`），对照组为裸 `bench_socket`；SHM 在表格中统一写作 `SHM`。负载为 1024 B 消息的串行 ping-pong（客户端发一条、等服务端回声后再发下一条），双方分别绑核（服务端 core 9，客户端 core 13），每种配置 3 轮，取中位数。

## 1024 B 串行 ping-pong（对等对照）

| 指标 | Unix socket | SHM | 变化 |
|---|---:|---:|---:|
| RPC/s（往返/s） | 113,804 | 972,387 | ×8.54 |
| 平均 RTT | 8.79 µs | 1.03 µs | −88.3% |
| P50 / P99 RTT | 不输出分位数 | 0.90 / 1.52 µs | — |
| 双向吞吐 | 222 MiB/s | 1,899 MiB/s | ×8.54 |
| CPU 核 | 1.69（整轮平均，见下） | 2.00（两端各 1 核） | — |

3 轮波动：socket RTT 8754–8815 ns；SHM RPC/s 960,453–996,629。

## SHM 随机 batch 1–64（无 socket 对照）

socket 基线严格一次一条回声，没有批量模式，因此这组只作为 SHM 的吞吐上限参考，不与 socket 直接相比。

| 配置 | RPC/s | 每条消息 RTT P50 / P99 | 平均 batch | 每条消息吞吐成本 1/(RPC/s) |
|---|---:|---:|---:|---:|
| SHM，batch 1–64 | 3,046,635 | 6.98 / 13.18 µs | 32.5 条 | 328 ns |

同一 SHM 通道相对串行 batch=1 提升 ×3.1；相对 socket 串行基线为 ×26.8。

## batch ≤ 64 的 1 KiB 对比

`bench_socket` 没有逐帧批量模式，但其语义就是"一次 write 多少字节、回多少字节"，因此把 b × 1 KiB 合并成一次 b KiB 的 write/read 即为 socket 侧批处理的上限：不含逐帧解析、校验与 64 次独立回声，是对 socket 有利的口径。SHM 侧为固定 batch=b（`2026-12-03_shm_batch_sweep/`，3 轮中位数）；socket 为补齐 8/16/32 KiB 档后的 3 轮中位数，双方绑核方式相同。

| batch（条 × 1 KiB） | socket 合并写入 RPC/s | SHM RPC/s | SHM ÷ socket | socket 每批 RTT | SHM 每条消息 P50 / P99 | SHM 每批往返 |
|---|---:|---:|---:|---:|---:|---:|
| 1 | 112,905 | 980,946 | ×8.7 | 8.9 µs | 0.89 / 1.50 µs | 1.0 µs |
| 2 | 219,370 | 1,339,011 | ×6.1 | 9.1 µs | 1.10 / 1.73 µs | 1.5 µs |
| 4 | 406,463 | 1,988,054 | ×4.9 | 9.8 µs | 1.25 / 1.98 µs | 2.0 µs |
| 8 | 429,507 | 2,518,531 | ×5.9 | 18.6 µs | 1.76 / 2.72 µs | 3.2 µs |
| 16 | 810,127 | 2,720,208 | ×3.4 | 19.8 µs | 3.01 / 4.74 µs | 5.9 µs |
| 32 | 1,468,294 | 3,036,347 | ×2.1 | 21.8 µs | 5.06 / 8.45 µs | 10.5 µs |
| 64 | 1,916,110 | 3,231,242 | ×1.7 | 33.4 µs | 9.47 / 15.74 µs | 19.8 µs |

- 同样 1 KiB 消息，SHM 在 batch=1 时是 socket 的 ×8.7；到 batch=64 时 socket 靠合并写入把每条消息的成本压到 522 ns，SHM 为 309 ns，倍数收窄到 ×1.7。
- socket 合并写入的每批 RTT 随 payload 线性增长（1 KiB 8.9 µs → 64 KiB 33.4 µs），8 KiB 以上已是拷贝带宽主导；SHM 每条消息 P50 在 batch ≤ 64 时仍 < 10 µs。
- 真实 socket 批量服务端还要把 b KiB 拆回 b 帧并逐帧回声，开销高于此上限，因此该表对 socket 偏乐观。

## Unix socket 全尺寸基线（3 轮中位数）

| 消息体 | 平均 RTT µs | RPC/s | 双向 MiB/s |
|---|---:|---:|---:|
| 64 B | 8.69 | 115,088 | 14.1 |
| 128 B | 8.69 | 115,101 | 28.1 |
| 256 B | 8.68 | 115,260 | 56.3 |
| 512 B | 8.69 | 115,141 | 112.5 |
| **1024 B** | **8.79** | **113,804** | **222.3** |
| 2048 B | 9.04 | 110,583 | 432.0 |
| 4096 B | 9.72 | 102,838 | 803.4 |
| 16384 B | 19.56 | 51,120 | 1,597.5 |
| 65536 B | 31.78 | 31,468 | 3,933.5 |
| 262144 B | 67.05 | 14,914 | 7,457.1 |
| 524288 B | 128.99 | 7,752 | 7,752.2 |

小消息（≤4 KiB）的 socket RTT 几乎与尺寸无关，由系统调用和唤醒路径主导；16 KiB 以上开始被拷贝带宽主导。

## CPU 成本

| 配置 | CPU 核 | µs CPU / RPC |
|---|---:|---:|
| SHM，batch=1 | 2.00（服务端实测 1.00，客户端轮询按设计 1.00） | 2.06 |
| SHM，batch 1–64 | 2.00 | 0.66 |
| Unix socket（11 尺寸整轮平均） | 1.69（user 0.67 s + sys 10.83 s / 6.79 s） | 20.3（混合尺寸） |

轮询的代价是固定占用两个核；socket 在 ping-pong 中两端交替被唤醒，内核态时间占绝大部分，但平均只占约 1.7 个核。socket 的 CPU 是整个尺寸矩阵的平均值，无法单独拆出 1024 B 档。

## 环境

Xeon Gold 6226R @ 2.90 GHz，64 逻辑核，Linux 3.10.0，GCC 11.2.0，`-O2 -DNDEBUG`，Release；服务端 `taskset -c 9`、客户端 `taskset -c 13`（不同物理核、同 NUMA 节点）。详见 `environment.txt`。

## 限制

- 本机 closed-loop 合成 echo，包含 Asio 风格接口、codec 与事件循环成本，不代表真实业务或跨机场景，未做 coordinated-omission 修正。
- socket 基线只输出平均 RTT，没有分位数；SHM 的 P50/P99 不能与 socket 的平均值直接对比，表中 RTT 对比使用双方的平均值。
- SHM 环上一帧为 1036 B（MsgHeader 8 B + codec 编码 1028 B，其中含 4 B 类型标签和 1024 B 消息体），吞吐按 1024 B 消息体计算，与 socket 对齐。
- CPU 调频策略为 `powersave`，空闲时频率约 1.2 GHz；SHM 侧持续满载处于高频，socket 侧交替唤醒可能偶尔处于较低频，对 socket 基线略有不利。
- socket 基线的 CPU 成本是 11 个尺寸的总平均，不是 1024 B 单独值。

## 文件

- `summary.json` — 上述中位数与加速比。
- `shm_batch1.jsonl` / `shm_batch64.jsonl` — `bench_async_echo` 每轮原始 JSON（各 3 行）。
- `socket_unix_3runs.txt` — `bench_socket` 3 轮完整输出（11 尺寸）。
- `socket_batch_coalesced_3runs.txt` — 补齐 8/16/32 KiB 档后的 `bench_socket` 3 轮输出（13 尺寸），用于 batch ≤ 64 对比。
- `cpu_cost.txt` — rusage 与 `/proc/<pid>/stat` 读数。

## 复现

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
# socket（1024 B 档；新加的两个可选参数把客户端/服务端分别绑核）
./build/bench_socket 13 9
# SHM，batch=1 串行
taskset -c 9  build/bench_async_server /tmp/shm-bench.socket 1 &
taskset -c 13 build/bench_async_echo   /tmp/shm-bench.socket 1 1  10 1
# SHM，随机 batch 1–64
taskset -c 13 build/bench_async_echo   /tmp/shm-bench.socket 1 64 10 1
# 结束服务端
kill -TERM %1
```
