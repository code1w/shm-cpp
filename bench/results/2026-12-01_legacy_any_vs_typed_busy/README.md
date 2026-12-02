# 旧接口 std::any 路径 vs 类型化路径（main，2026-12-01）

> **历史记录**：旧接口的 `std::any` 路径已在后续提交中整体移除（`SendCmd` / `AnyMessageCallback` / `SetMessageViewCallback` 均不再存在，消息模型统一为 `SendPod` / `SendTagged` + `MessageView`）。本目录是移除前最后一次对照的存档，用来说明移除的收益来源；对比脚本 `compare_legacy_any_vs_typed.py` 已随 any 路径一并删除，无法再复现 any 侧数据。

同一份 `bench_app`（`Release`，`2e701e2aff26`…）在 `--busy` 下分别走旧接口的
`std::any` 路径（`SendCmd` / `AnyMessageCallback`）与新增的类型化路径（`SendPod` / `MessageView`），帧格式相同、
线上字节一致。7 轮 × 4 组 × 2 路径 = 56 次测量全部完成，每轮两路径交替换序。

## 结论

- 4KB 消息（batch 64）类型化路径 **1,189,200 → 1,696,649 msg/s，配对提升中位 +43.2%**（逐轮 +37.2% … +56.2%）。any 路径解码时要把 4KB 帧体 memcpy 进 any 对象（服务端、客户端各一次），类型化路径的 `MessageView` 零拷贝、服务端直接从读环回写到写环，每条消息省掉两次 4KB 拷贝（约 8KB/条的内存流量），再加上省掉的 `any::type()` / `type_index` 查表。本基准里 any 路径两端都复用 any，没有逐消息堆分配，所以这个差值不是分配成本。
- 16B 小消息 batch 64：**4,698,446 → 4,793,498 msg/s，配对提升中位 +1.8%**（逐轮 +1.0% … +2.9%，7 轮全部为正）。微基准里 any 路径每次发送多出约 15–20 ns（`any::type()` 两次 + `type_index` 线性扫描两次 + `any_cast`），但小消息 echo 的瓶颈在跨核缓存行传递与收割路径，这些 ALU 工作大多被隐藏，所以吞吐上只有 1–3%。
- batch 512：**12,714,888 → 14,534,537 msg/s，配对提升中位 +14.4%**（逐轮 +4.1% … +22.8%）。每次唤醒收割的消息更多，逐消息的解码/编码 CPU 成本占比上升，与 batch 64 的差异一致。
- ping-pong（batch 1）两路径均为 97,307 / 97,673 msg/s（约 10 µs/条）：busy 事件循环每圈一次 `poll(…, 0)` 系统调用，RTT 被系统调用主导，与编解码路径无关，不能用来分辨两路径。
- 类型化路径的波动不大于 any 路径（cv 见表）。

## 统一条件

- 单进程双线程：服务端事件循环 CPU9、客户端 CPU13（`--pin`，各自绑核；未绑核时调度器会把两个互相唤醒的线程放到同一核，结果相差一个数量级）。两线程均 busy 轮询，不睡眠。
- `SimplePodCodec`：帧 `[tag u32][T]`。any 路径客户端复用一个 `std::any`（不逐消息构造）、服务端直接回发收到的 any；类型化路径客户端复用 `T` 对象、服务端 `SendTagged(view.tag, view.data, view.size)` 零拷贝回发。
- 客户端按批发送，收齐本批全部响应后发下一批；每条消息 = 一次请求 + 一次响应。
- `g++ (GCC) 11.2.0`，`3.10.0-1160.el7.x86_64`，Intel(R) Xeon(R) Gold 6226R CPU @ 2.90GHz。
- 提交 `64abcc0c`（工作区含未提交改动）。

## 完整结果

7 轮中位数；提升为逐轮配对比值再取中位数；ns/条 = 1e9 / 中位速率（请求 + 响应）。

| 用例 | batch | any msg/s | typed msg/s | 配对提升 | ns/条 any → typed | cv any / typed | 观测范围 any / typed |
|---|---:|---:|---:|---:|---:|---:|---:|
| ping-pong-16B | 1 | 97,307 | 97,673 | +0.6% | 10277 → 10238 | 0.3% / 0.7% | 96,906–97,686 / 96,977–99,061 |
| batch64-16B | 64 | 4,698,446 | 4,793,498 | +1.8% | 213 → 209 | 1.2% / 0.9% | 4,656,720–4,798,180 / 4,741,618–4,862,703 |
| batch512-16B | 512 | 12,714,888 | 14,534,537 | +14.4% | 79 → 69 | 3.8% / 3.8% | 11,677,673–12,766,544 / 13,143,150–14,607,893 |
| batch64-4KB | 64 | 1,189,200 | 1,696,649 | +43.2% | 841 → 589 | 3.0% / 1.8% | 1,093,918–1,190,791 / 1,628,748–1,709,009 |

## 结果边界

- 本结果只比较旧接口内部的两种消息模型；与 Asio 风格接口的 +20% 差距（见 `2026-12-01_controlled_asio_vs_legacy_busy`）无关，那部分来自 `std::function` 回调、逐条 `SendCmd` 无批量、每条消息 `shared_from_this()` 等，不是 `std::any`。
- 闭环节拍 echo，未锁频，没有 coordinated-omission 修正，不构成 SLA；eventfd 模式按备忘未测。
- `bench_app` 的 busy 模式每圈自旋仍带一次 `poll(…, 0)` 系统调用，ping-pong 结果受其主导。

## 复现

```sh
cmake --build build --target bench_app
python3 bench/compare_legacy_any_vs_typed.py            # 默认写入 bench/results/<日期>_legacy_any_vs_typed_busy
```

目录包含 `config.json`（二进制哈希、编译器、提交、核心绑定）、`samples.json`（逐轮结果）、`summary.json`、`status.json` 与 `run.console.log`。
