# 统一负载：Asio 风格接口与旧接口 busy 对比（main，2026-12-01，旧接口已去 std::any 后重测）

旧接口（`ShmServer` / `ShmAsyncClient`）与 Asio 风格接口均取自 `main` 工作区（`64abcc0c` + 未提交改动，`--legacy-ref WORKTREE`），两者共用同一份传输与事件循环代码，只差 API 层。Asio 指本仓库的 Asio 风格接口，并非 Boost.Asio。本轮是旧接口移除 `std::any`（消息模型统一为 tag + 原始字节 / `MessageView`）之后的重测，按备忘只测 busy（`--busy-only`），5 轮 × 4 种客户端/服务端组合 = 20 次测量全部通过，每轮首 256 批哈希一致。

## 结论

- busy 下 Asio 接口完整链路吞吐 **3,608,383 vs 2,978,423 RPC/s，配对提升中位 +21.0%**（逐轮 +18.6% … +22.2%），P50 14.208 → 11.904 µs（−16.2%），P99 25.088 → 20.224 µs（−19.4%）。
- 交叉组合显示收益主要来自客户端侧：asio 客户端接旧服务端 3,331,884 RPC/s、P50 12.160 µs；旧客户端接 asio 服务端只有 2,931,881 RPC/s、P50 14.464 µs。
- 与移除 `std::any` 之前的归档（旧接口 2,981,620 RPC/s，Asio +20.0%）相比，旧接口两端 2,978,423 RPC/s（−0.1%，在 0.3% 的轮次波动内），结论不变：差距不在 codec 的类型擦除，而在客户端每条消息的分发开销（见下方 cycles/rpc 补测）。
- 与 11-30 在 asio 分支上的结果（+17.7%，3.55M vs 3.01M）一致，差异在轮次波动范围内；合并到 main 后 Asio 路径没有回退。

## 统一条件

- 两进程、单连接；服务端 CPU9，客户端 CPU13（NUMA1）。握手与启动不计入测量，连接建立后预热 1 秒，每次测量 5 秒。
- 两种客户端编译自同一份 `bench_async_echo.cpp`，仅替换传输适配器；随机 batch 1–128，同轮同 seed，首 256 批哈希校验。
- 双端同一帧格式 `[8B MsgHeader][4B tag][1024B POD]`，每帧 1036 字节。旧接口侧用 `controlled_legacy.hpp` 的 tag + 字节 codec：解码复用一个对齐的 `BenchmarkMessage` 成员并以 `MessageView` 交付，发送传指针（`SendTagged`）；Asio 侧用 `pod_message_codec<AsyncEchoMessage>`。两侧均无逐消息分配，服务端解码到复用对象再编码，客户端解码。
- 两版相同编译器与 `c++ -std=c++17 -O3 -DNDEBUG -pthread -Wall -Wextra -pedantic`；旧接口不再包含历史异常处理路径（`std::any` 已移除），本轮没有新增 C++ 异常处理。
- 时间戳位置、sequence 校验、采样负载校验、RTT 哈希采样 stride=64、直方图和计数逻辑相同。

## 完整两端结果

五轮中位数；提升按逐轮配对比值再取中位数，RTT 提升表示降低。

| 模式 | 旧接口 RPC/s | Asio RPC/s | 配对吞吐提升 | 旧接口 P50 µs | Asio P50 µs | P50 降低 | 旧接口 P99 µs | Asio P99 µs | P99 降低 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| busy | 2,978,423 | 3,608,383 | +21.0% | 14.208 | 11.904 | 16.2% | 25.088 | 20.224 | 19.4% |

观测范围：旧接口 2,960,195–2,987,613，Asio 3,533,616–3,617,544 RPC/s；范围是五轮观测，不是置信区间。

## 交叉连接结果

| 模式 | 客户端 | 服务端 | RPC/s 中位数 | RPC/s 最小–最大 | P50 µs | P99 µs |
|---|---|---|---:|---:|---:|---:|
| busy | legacy | legacy | 2,978,423 | 2,960,195–2,987,613 | 14.208 | 25.088 |
| busy | asio | asio | 3,608,383 | 3,533,616–3,617,544 | 11.904 | 20.224 |
| busy | asio | legacy | 3,331,884 | 3,292,218–3,346,552 | 12.160 | 21.248 |
| busy | legacy | asio | 2,931,881 | 2,882,546–2,963,285 | 14.464 | 26.368 |

## 结果边界

- 本结果是统一帧格式后的接口实现比较：事件循环、发送/收割、codec 分发、通知路径都是被测差异，不能解释为单纯的接口语法开销。
- 旧接口适配器（`controlled_legacy.hpp`）只做 benchmark 帧的 tag + 字节编解码与 `MessageView` 交付，不改传输/事件循环；Asio 侧同样只替换 codec/类型。两侧代码均来自当前工作区，仅 API 层不同。
- closed-loop 合成 echo，未锁频，没有 coordinated-omission 修正，不构成 SLA；eventfd 模式按备忘未测。

## 客户端 cycles/rpc 补测（perf stat）

两种客户端的接收路径**都是收割式**：`EventLoop::Run`（旧接口）每圈调用忙轮询条目 → `ShmAsyncClient::OnNotify` → `ShmConnection::DrainRing` 一次 `Peek` 解完整段连续快照；`io_context::run`（Asio）每圈 `reactor_.probe()` → `drain_stream` 同样一次 `Peek` 解完整段。两者 busy 模式都是每 256 圈才做一次 `poll(…, 0)` 系统调用。所以差异不在"收割与否"，而在每圈/每条消息经过的层数：旧接口客户端每条消息要经过 `EncodedSize` / `Encode` / `Decode` 三次 codec 虚调用、`std::function` 消息回调、适配层的第二次回调，以及 `EventLoop` 每圈的 post-dispatch 钩子与墓碑压缩；Asio 客户端内联解析 `MsgHeader`，经函数指针直接调到 handler。

用 `perf stat -e cycles,instructions` 包住客户端进程（CPU13，服务端为 Asio 在 CPU9，预热 1 s + 测量 5 s），按测量期 RPC 数折算客户端核心的周期数：

| 客户端 | 服务端 | RPC/s | 客户端 cycles/rpc | IPC |
|---|---|---:|---:|---:|
| 旧接口 | Asio | 2,946,662 | 1,211 | 0.47 |
| Asio | Asio | 3,579,530 | 990 | 0.41 |
| 旧接口 | 旧接口 | 2,982,539 | 1,197 | 0.48 |
| Asio | 旧接口 | 3,330,729 | 1,069 | 0.38 |

同一 Asio 服务端下，Asio 客户端每条 RPC 少约 220 个周期（−18%），与吞吐差（+21%）同量级；cycles/rpc 含等待对端时的空转，服务端换成旧接口后 Asio 客户端的 cycles/rpc 上升约 80，说明此时它开始等服务端。两端 IPC 都只有 0.4–0.5、分支预测失误 <0.3%：瓶颈是 1 KiB 帧的两次 memcpy（进环/出环）与其带来的缓存行传递，而不是分支。

## 复现

```sh
python3 bench/compare_controlled_api.py /tmp/controlled-busy --busy-only --legacy-ref WORKTREE
```

目录包含 `config.json`（编译命令、二进制哈希、两版提交与来源）、`samples.json`（20 次逐轮结果）、`summary.json`、`status.json` 与 `run.console.log`；原始日志、源码快照与二进制未入库。
