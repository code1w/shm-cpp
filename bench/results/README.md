# 基准结果归档

只保留最近一次测量的结果目录（基准备忘 2026-12-02）：新测量写入 `<日期>_<名称>/` 并覆盖上一次结果，只保留最近一次；逐进程原始日志不入库，目录内只保留结论、聚合数据和各轮测量输出。

当前目录：

- `2026-12-11_shm_vs_socket_random/` — SHM 零拷贝队列 vs Unix Socket 的随机包长（256 B–1 MiB）对比：同一业务线程/队列/IO 线程，仅替换数据面；另含 256 B–1 MiB 固定包长扫描与 Socket 逐条/批量两种写法。
- `2026-12-11_bench_pool_full_sweep/` — `bench_pool` 零拷贝队列的完整扫描：256 B–256 KiB 固定包长、随机包长、10 KiB batch 对比、双 IO 线程与拷贝路径基线；所有轮次链路错误 0。
- `2026-12-11_bench_pool_random_payload/` — `bench_pool` 零拷贝队列（1 业务 + 1 IO，4 MiB 环，batch=64，eventfd 通知）的随机包长测试：payload 在 256 B–256 KiB 间均匀随机，吞吐与流量按实际字节数统计，并与固定包长结果对照。
- `2026-12-11_bench_pool_defer_flush/` — 零拷贝发布从每帧一次推迟到每批一次（`CommitSendDeferred()` + 整批一次 `NotifyPeer()`）：10 KiB 吞吐持平，读侧 CPU 与 `write_pos` release store 次数明显下降；256 KiB 与随机包长无变化。
- `2026-12-11_bench_pool_ring4m/` — `bench_pool` 单向零拷贝链路（1 业务 + 1 IO，256 KiB，batch=64，eventfd 通知），默认环容量由 8MB 改为 4MB 后的吞吐、唤醒与 CPU 数据，附 1–64 MiB 环容量扫描；重复测量确认 2 MiB 因 TLB 覆盖最优，4 MiB 是支持 ~2 MiB 消息的最小容量。
- `2026-12-07_shm_vs_socket_sizes/` — SHM（readiness 接口，busy，batch=1）vs Unix socket 的 15 档包长扫描（64 B – 1 MiB）：RTT、RPC/s、双向吞吐与加速比，附 5 轮复测的离散度。
- `2026-12-07_perf/` — 热路径提效：轮询读方免栅栏、写侧 `read_pos` 快照过半才刷新、`-mtune` 调优对 1 KiB 常量 memcpy 代码生成的影响。同会话交替对比 `d9934b13`：batch 1–64 +25.4%，batch=1 +7.5%；另列分项计量与未采用项。

历史：

- `2026-12-04_reactor_vs_socket/` — readiness 接口 vs Unix socket 的首次完整测量（1024 B 串行 ping-pong、拆分前后的对比），已被 `2026-12-07_perf/` 覆盖，内容见 git 历史（`0b92b5c3`）。
- `2026-12-03_shm_vs_socket/` 与 `2026-12-03_shm_batch_sweep/` 由已删除的 `bench_async_*` 测得，不能从当前源码树复现；已于 2026-12-04 移除，内容见 git 历史（`4bf3a4c0` 及之前）。
- 2026-12-01 的三个旧目录由 `bench_acceptance` 测得，同样已移除（报告与汇总 `66d24b78`）。
- 2026-11-07 至 2026-11-30 的各轮结果已在 2026-12-01 清理。
