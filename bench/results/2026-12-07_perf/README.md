# 热路径提效：发布栅栏、读位置快照与 memcpy 代码生成（2026-12-07）

目标是在库源码不膨胀的前提下提高 busy 轮询 SHM 的吞吐。负载与口径不变：1028 B `EchoMessage`，
`bench_reactor_server PATH 1` + `bench_reactor_echo PATH 1 BATCH 10 1`，服务端 `taskset -c 9`、
客户端 `taskset -c 13`，基线与候选在同会话交替、每轮 10 s、取中位数。比较对象是优化前的 SHM 自身。

## 结果

| 配置 | 基线 RPC/s | 最终 RPC/s | 变化 | P50 / P99（基线 → 最终） |
|---|---:|---:|---:|---|
| batch 1–64（4 轮） | 3,012,732 | 3,778,024 | **+25.4%** | 7,776 / 16,384 → 5,888 / 10,048 ns |
| batch=1（3 轮） | 1,055,808 | 1,134,642 | **+7.5%** | 720 / 1,008 → 696 / 984 ns |

两组区间均不重叠（batch 1–64：基线 2.920–3.075M，最终 3.769–3.789M）。相对 2026-12-04 归档的
2,843,901 RPC/s，最终数字为 +32.9%，但那是跨会话比较，本目录以同会话交替为准。

最终数字由两部分组成，分别计量：

| 改动 | batch 1–64 | batch=1 |
|---|---:|---:|
| 库源码（下文 1、2） | 2.991M → 3.129M（+4.6%） | 1.059M → 1.097M（+3.6%） |
| 在此之上 `-mtune=native`（CMake 默认 `SHM_IPC_TUNE`） | → 3.778M | → 1.134M |

## 做了什么

1. **轮询读方免栅栏**（`ringbuf.h`）。`ShouldNotify` 原先无条件执行 `seq_cst` 栅栏（GCC 生成
   `lock orq $0,(%rsp)`），等 `write_pos` 的 store 排空，而对端正在自旋读这行缓存，排空就是一次
   跨核失效。新增 `kReaderPolling` 状态：`SetBusyPolling` 写入该值，写方读到它直接跳过栅栏与
   eventfd。轮询读方永不睡眠，不存在需要栅栏解决的 Dekker 竞争；非 busy 路径的栅栏原样保留。
2. **写侧长期持有 Writer，`read_pos` 快照只在环过半时刷新**（`ringbuf.h` / `connection.h` /
   `connection.cc`）。原先每次 `TrySend` 都新建 `BatchWriter`，其构造函数 acquire 读 `read_pos`
   ——那是对端刚写过的缓存行，几乎每次都是跨核 miss。现在 `send_batch_` 在握手完成时绑定、随
   连接移动，`read_pos` 只在"环看似过半"时重读：对端只会推进 `read_pos`，旧快照算出的占用是
   安全上界，未过半时任何合法写入（≤ Capacity/2）必然放得下，结果与每次重读完全等价。
3. **`-mtune` 调优（构建级）**。perf 指令级注解显示客户端约 55% 的采样落在发送侧 1 KiB 拷贝：
   GCC 的 generic 调优把常量尺寸 `memcpy` 内联成 `rep movsq`，目标行逐个 RFO；`-mtune` 指定
   微架构后改走向量化循环或 glibc 的 AVX 路径。它不改变 ISA，二进制仍可在任何 x86-64 上运行，
   但拷贝代码变大，`bench_reactor_echo` 的 text 段 28,066 → 29,006 字节。库是头文件模板，使用者
   需在自己的编译单元上为部署目标指定同样的 `-mtune`。

库源码行数：`include/` 4,267 → 4,280（+13 行，其中约一半是解释内存序推理的注释）；没有新增 API。

## 试过但没有采用

- **示例服务端改用 `TrySendMessages` 整批发布**：batch 1–64 比逐条发布慢 3.9%。逐条发布让
  客户端能边收边处理，流水线收益大于省下的发布开销，已回退。
- **解析循环预取下一帧头**（帧头逐条解析是串行的跨核 miss）：吞吐 +0.8%，噪声内，已回退。
- **PGO**（在 `-mtune` 之上训练两档负载）：−0.8%，噪声内，未采用。
- **`-O3`**（在 `-mtune` 之上）：+0.6%，噪声内，未采用。
- **基准自身的清零开销**（每条消息 `BenchmarkMessage message;` 先清零 1 KiB 再被 Decode 覆盖）：
  提到循环外复用后吞吐无变化，基准保持原样。

## perf 前后对比（客户端，batch 1–64，7 s 窗口）

| 指标 | 基线 | 最终 |
|---|---:|---:|
| cycles / 消息 | 1,194 | 952 |
| instructions / 消息 | 259 | 546 |
| IPC | 0.22 | 0.57 |
| L1-dcache-load-misses / 消息 | 36.2 | 34.5 |

基线的客户端时间主要不是花在指令上，而是等待：发送侧 `rep movsq` 的逐行 RFO、发布后的栅栏、
`read_pos` 的跨核 miss。改动后指令数上升（glibc 向量拷贝代替微码 `rep`），但每条消息的周期数
下降 20%。剩余时间约 65% 在两次 1 KiB 拷贝本身（发送拷贝 + 基准的 Decode 拷贝）与环缓存行的
跨核传输，属于负载固有开销。

## 文件

- `alternating_runs.txt` — 最终对比的逐轮原始数据（4 轮 batch 1–64、3 轮 batch=1）。
- `summary.json` — 中位数、区间、分项计量与未采用项。
- `environment.txt` — 环境与构建信息。

## 复现

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
taskset -c 9  build/bench_reactor_server /tmp/shm-bench.socket 1 &
taskset -c 13 build/bench_reactor_echo   /tmp/shm-bench.socket 1 64 10 1   # batch 1–64
taskset -c 13 build/bench_reactor_echo   /tmp/shm-bench.socket 1 1  10 1   # batch=1
kill -TERM %1
```

基线需在 `d9934b13` 上以 generic 调优构建；对照当前源码只改调优时加 `-DSHM_IPC_TUNE=`（空串）。
