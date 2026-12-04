# readiness 接口 vs Unix socket（2026-12-04）

控制面已从 Asio 风格的 completion 模型改为 readiness 模型（`IoContext` 删除）。本目录是该改动后的首次完整测量：SHM 一律使用 busy 轮询（`bench_reactor_server PATH 1` + `bench_reactor_echo PATH 1 ...`），对照组为裸 `bench_socket`。负载为 1024 B 消息的串行 ping-pong 与随机 batch，服务端 `taskset -c 9`、客户端 `taskset -c 13`，每种配置 3 轮取中位数。

## 与 Unix socket 对比（1024 B 串行 ping-pong）

| 指标 | Unix socket | SHM | 变化 |
|---|---:|---:|---:|
| RPC/s（往返/s） | 437,103 | 1,018,177 | ×2.33 |
| 平均 RTT | 8.74 µs | 0.73 µs | −91.7% |
| 双向吞吐 | 223 MiB/s | 2,036 MiB/s | ×9.1 |

socket 的 RPC/s 列取 `bench_socket` 输出的第三个字段；SHM 的吞吐按 1024 B 消息体 × RPC/s × 2 计算。

## 与删除前的异步接口对比（同会话交替 3 轮）

| 配置 | 旧（IoContext） | 新（readiness） | 变化 |
|---|---:|---:|---:|
| batch=1 RPC/s | 957,596 | 1,018,177 | **+6.3%** |
| batch=1 P50 / P99 | 928 / 1,536 ns | 728 / 1,024 ns | −21.6% / −33.3% |
| batch 1–64 RPC/s | 2,961,062 | 2,954,189 | −0.2%（持平） |
| batch 1–64 P50 / P99 | 7,232 / 13,696 ns | 8,064 / 15,744 ns | +11.5% / +15.0% |

batch=1 提升来自去掉的完成队列与操作对象：每次往返不再有 operation 构造/析构、引用计数与完成排队。batch 1–64 的吞吐持平，单条消息延迟略高是因为新实现先把整批填入调用方数组再由调用方处理，而旧实现是在收割循环内逐条投递。

## 文件

- `ab_old_vs_new.txt` — 新旧实现交替 3 轮的原始 JSON。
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
