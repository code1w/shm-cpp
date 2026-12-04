# readiness 接口 vs Unix socket（2026-12-04）

控制面为 readiness 模型。本目录是该接口下的首次完整测量：SHM 一律使用 busy 轮询（`bench_reactor_server PATH 1` + `bench_reactor_echo PATH 1 ...`），对照组为裸 `bench_socket`。负载为 1024 B 消息，服务端 `taskset -c 9`、客户端 `taskset -c 13`，每种配置 3 轮取中位数。

## 拆分为 .h / .cc 之后的数字（当前代码）

非模板实现拆进 `.cc`、库改为静态库之后重测（同机同绑核，含预热轮，3 轮中位数）：

| 配置 | RPC/s | 每条消息 RTT P50 / P99 |
|---|---:|---|
| batch=1 | 1,012,472 | 736 / 1,016 ns |
| batch 1–64 | 2,843,901 | 8,320 / 16,640 ns |

相对拆分前的 header-only 版本：batch=1 持平（区间重叠），batch 1–64 低约 4%
（交替 4 轮：3,017–3,059k vs 2,875–2,943k，区间不重叠）。已排除的原因包括热路径
被移出头文件、静态库里存在热路径符号副本、LTO；硬件计数器（指令数、分支预测
失败率、L1/LLC 缺失）两版几乎一致，剩余差异归因于代码布局。

**不要开启 LTO**：三方对比显示 LTO 本身让 batch 吞吐从 3.03M 降到 2.90M（−4.3%），
而拆分与 LTO 无关（header-only+LTO 2.900M ≈ 静态库+LTO 2.895M）。

## 与 Unix socket 对比（1024 B 串行 ping-pong）

| 指标 | Unix socket | SHM | 变化 |
|---|---:|---:|---:|
| RPC/s（往返/s） | 114,391 | 1,016,667 | **×8.9** |
| 平均 RTT | 8.74 µs | 0.73 µs | −91.7% |
| 双向吞吐 | 223 MiB/s | 1,986 MiB/s | ×8.9 |

`bench_socket` 的输出列依次是 `msg_size / rounds / total_us / avg_rtt_ns / throughput_MB/s`，RPC/s 需用 `rounds ÷ total_us × 1e6` 换算（50000 ÷ 437103 × 1e6 ≈ 114,391），不能直接取第三列。

## 拆分前的数字（header-only，2026-12-04 早些时候）

| 配置 | 旧（completion 模型） | 新（readiness） | 变化 |
|---|---:|---:|---:|
| batch=1 RPC/s | 950,045 | 1,016,667 | **+7.0%** |
| batch=1 P50 / P99 | 936 / 1,536 ns | 728 / 1,040 ns | −22.2% / −32.3% |
| batch 1–64 RPC/s | 3,020,947 | 2,953,023 | −2.2%（持平） |
| batch 1–64 P50 / P99 | 7,104 / 13,184 ns | 8,064 / 15,360 ns | +13.5% / +16.5% |

- **batch=1 两项指标都是新版本更快**：延迟单位是纳秒，越小越快；RPC/s 同时升高，两个指标同向。
- **batch 1–64 的单条消息延迟确实更高**，其中相当一部分来自测量位置：新实现先把整批填入调用方数组再由调用方处理，基准在处理时才取时间戳；旧实现在收割循环内逐条投递并立即取时间戳。把单次收割上限从 256 降到 8（时间戳更靠近真实到达时刻）后，同一负载的 P50 从 8,064 降到 7,552 ns、P99 从 15,360 降到 13,568 ns，吞吐 2,915,018 RPC/s。剩余约 +6% 是数组间接层与每次收割多一次 Peek 的真实开销。
- batch=1 的提升来自去掉的完成队列与操作对象：每次往返不再有 operation 构造/析构、引用计数与完成排队。

## 文件

- `ab_old_vs_new.txt` — 与删除前的 completion 模型实现交替 3 轮的原始 JSON（`prefix_*` 字段是 batch 前缀校验，可忽略）。
- `shm_after_split_3runs.jsonl` — 拆分为 .h/.cc 之后的 3 轮原始 JSON。
- `socket_unix_3runs.txt` — `bench_socket` 3 轮输出（1024 B 档）。
- `environment.txt` — 环境与构建信息。

## 复现

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
./build/bench_socket 13 9
taskset -c 9  build/bench_reactor_server /tmp/shm-bench.socket 1 &
taskset -c 13 build/bench_reactor_echo   /tmp/shm-bench.socket 1 1  10 1   # batch=1
taskset -c 13 build/bench_reactor_echo   /tmp/shm-bench.socket 1 64 10 1   # batch 1–64
kill -TERM %1
```

旧实现的对照数据来自删除前的提交 `4bf3a4c0`，需从 git 历史构建 `bench_async_server` / `bench_async_echo` 才能复现。
