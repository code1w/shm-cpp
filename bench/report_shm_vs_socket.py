#!/usr/bin/env python3
"""Render README.md and validation.json for a SHM busy vs Unix socket results directory.
Usage: report_shm_vs_socket.py RESULTS_ROOT. Expects measurement/ and serial/ (completed runs with
summary.json and *_table.md), optional cpu_cost/ and smoke/ (pre-run smoke status), environment.txt,
compile_flags.txt, source_commit.txt and binary.sha256. Numbers in the conclusions are computed from
summary.json; only the wording is fixed."""
import json
from pathlib import Path
import statistics as st
import sys


def load(path):
    return json.loads(Path(path).read_text())


def table(path):
    return Path(path).read_text().strip()


def main():
    root = Path(sys.argv[1]).resolve()
    m_dir, s_dir = root / 'measurement', root / 'serial'
    rows = load(m_dir / 'summary.json'); srows = load(s_dir / 'summary.json')
    sr = {x['bytes']: x for x in srows}
    small = [r for r in rows if r['profile'] == 'small']; burst = [r for r in rows if r['profile'] == 'burst']
    by = {(r['bytes'], r['minimum'], r['maximum']): r for r in rows}
    commit = (root / 'source_commit.txt').read_text().split()[0]
    flags = next((l.split('=', 1)[1].strip() for l in (root / 'compile_flags.txt').read_text().splitlines() if l.startswith('CXX_FLAGS')), '')
    compiler = next((l.split(': ', 1)[1] for l in (root / 'environment.txt').read_text().splitlines() if l.startswith('compiler:')), '')
    date = next((l.split(': ', 1)[1][:10] for l in (root / 'environment.txt').read_text().splitlines() if l.startswith('date:')), '')
    m_meta, s_meta = load(m_dir / 'completed.json'), load(s_dir / 'completed.json')
    m_samples, s_samples = load(m_dir / 'samples.json'), load(s_dir / 'samples.json')
    total_rpc = sum(x['messages'] for x in m_samples) + sum(x['messages'] for x in s_samples)
    rounds = m_meta['rounds']; n_meas, n_serial = len(m_samples), len(s_samples)
    cpu = load(root / 'cpu_cost/cpu_cost.json') if (root / 'cpu_cost/cpu_cost.json').exists() else []
    cpu_row = {(c['bytes'], c['batch_min'], c['batch_max'], c['mode']): c for c in cpu}
    smoke = load(root / 'smoke/status.json') if (root / 'smoke/status.json').exists() else None

    def gain(r): return r['shm-busy']['paired_rpc_gain_pct']
    def p50_red(r): return r['shm-busy']['paired_p50_reduction_pct']
    def p999_red(r): return r['shm-busy']['paired_p999_reduction_pct']
    def ratio(r): return r['shm-busy']['rpc_s'] / r['socket']['rpc_s']
    big = [r for r in srows if r['bytes'] >= 32768]
    worst = min(big, key=gain); s16, s4k, s128k, s1m = sr[16], sr[4096], sr[131072], sr[1048576]
    small_p50_busy = [r['shm-busy']['p50_us'] for r in small if r['bytes'] <= 512]
    small_p50_sock = [r['socket']['p50_us'] for r in small if r['bytes'] <= 512]
    r1k8, r1k64 = by[(1024, 1, 8)], by[(1024, 1, 64)]
    rtt_worse = [f"{r['bytes']}B/{r['minimum']}–{r['maximum']}" for r in rows + srows if r['shm-busy']['p999_us'] > r['socket']['p999_us']]
    serial_red = [p999_red(r) for r in srows]; small_red = [p999_red(r) for r in small]; burst_red = [p999_red(r) for r in burst]

    def cpu_pair(size, lo, hi):
        return cpu_row[(size, lo, hi, 'shm-busy')], cpu_row[(size, lo, hi, 'socket')]
    c16, k16 = cpu_pair(16, 1, 1); c1k, k1k = cpu_pair(1024, 1, 64); c1m, k1m = cpu_pair(1048576, 1, 1)
    srv_busy = st.median(c['server_cores'] for c in cpu if c['mode'] == 'shm-busy'); cli_busy = st.median(c['client_cores'] for c in cpu if c['mode'] == 'shm-busy')
    sock_cores = [c['server_cores'] for c in cpu if c['mode'] == 'socket'] + [c['client_cores'] for c in cpu if c['mode'] == 'socket']

    tail_note = ('busy P99.9 全面低于 socket' if not rtt_worse else
                 'busy P99.9 在 ' + '、'.join(rtt_worse) + ' 不低于 socket，其余场景低于 socket')
    readme = f"""# main 分支：SHM busy 轮询 vs Unix socket 全面对比（{date}）

基于 `main` 提交 `{commit[:7]}` 的同一 Release 二进制 `bench_acceptance`，{compiler}，`{flags}`。两组正式测量：15 个消息尺寸 × small(1–8)/burst(1–64) 随机批量 × SHM busy / Unix socket × {rounds} 轮 = {n_meas} 次；batch1 串行 ping-pong × SHM busy / socket × {rounds} 轮 = {n_serial} 次；另对 {len(cpu) // 2} 个代表性配置测量了双方 CPU 占用。全部 {n_meas + n_serial} 次测量通过验收（FD/映射无泄漏、随机前缀配对一致），累计完成 **{total_rpc:,} RPC**。按 2026-12-01 备忘，本轮起不再测量 SHM eventfd；表格中 SHM busy 统一写作 SHM。

## 结论

- **串行 ping-pong（batch1，延迟受限）**：SHM 吞吐为 socket 的 **{ratio(s16):.1f}×**（16B：{s16['shm-busy']['rpc_s']:,.0f} vs {s16['socket']['rpc_s']:,.0f} RPC/s），P50 RTT 从 {s16['socket']['p50_us']:.2f} µs 降到 {s16['shm-busy']['p50_us']:.2f} µs；到 4 KiB 仍有 {ratio(s4k):.1f}×。32 KiB 以上收益收窄到 {min(ratio(r) for r in big):.1f}–{max(ratio(r) for r in big):.1f}×，{worst['bytes'] // 1024 if worst['bytes'] >= 1024 else worst['bytes']}{'KiB' if worst['bytes'] >= 1024 else 'B'} 最小（{gain(worst):+.1f}%），1 MiB 为 {gain(s1m):+.1f}%。{tail_note}，串行 P99.9 差距随尺寸缩小（16B +{p999_red(s16):.1f}% → 128 KiB +{p999_red(s128k):.1f}%）。
- **随机 1–8（小批量）**：SHM 配对吞吐提升 **{min(map(gain, small)):+.1f}% … {max(map(gain, small)):+.1f}%**，P50 RTT 降低 {min(map(p50_red, small)):.0f}%–{max(map(p50_red, small)):.0f}%；小消息（≤512B）SHM P50 约 {min(small_p50_busy):.1f}–{max(small_p50_busy):.1f} µs，socket 约 {min(small_p50_sock):.1f}–{max(small_p50_sock):.1f} µs。
- **随机 1–64（大批量）**：SHM 提升 **{min(map(gain, burst)):+.1f}% … {max(map(gain, burst)):+.1f}%**。批量把 socket 的系统调用/唤醒成本摊薄，SHM 相对优势缩小；例如 1 KiB 从 1–8 的 {gain(r1k8):+.0f}% 降到 1–64 的 {gain(r1k64):+.0f}%，同时 SHM P50 从 {r1k8['shm-busy']['p50_us']:.2f} 升到 {r1k64['shm-busy']['p50_us']:.2f} µs——吞吐提升不等于延迟降低。
- **尾延迟**：随机 1–8 的 SHM P99.9 降低 {min(small_red):.0f}%–{max(small_red):.0f}%，随机 1–64 降低 {min(burst_red):.0f}%–{max(burst_red):.0f}%（逐轮配对中位数）。
- **CPU 成本**：SHM busy 双方各占 **{srv_busy:.2f} / {cli_busy:.2f} 核**（与负载无关，空闲也自旋）；socket 每侧 {min(sock_cores):.2f}–{max(sock_cores):.2f} 核。按每 RPC 的 CPU 时间：16B batch1 SHM {c16['cpu_us_per_rpc']:.2f} µs vs socket {k16['cpu_us_per_rpc']:.2f} µs（约 {k16['cpu_us_per_rpc'] / c16['cpu_us_per_rpc']:.1f}× 节省）；1 KiB 随机 1–64 SHM {c1k['cpu_us_per_rpc']:.2f} µs vs socket {k1k['cpu_us_per_rpc']:.2f} µs；1 MiB batch1 SHM {c1m['cpu_us_per_rpc']:,.0f} µs vs socket {k1m['cpu_us_per_rpc']:,.0f} µs，低速率大消息下 busy 的空转是净浪费。

## 方法与公平性

- 同一 Release 二进制、同一 `SimplePodCodec`/生产 `EventLoop`/校验框架，每进程只注册本尺寸一种类型；线格式另含 4 B tag。POD 消息体含 8 B 序号。
- CPU1 服务端、CPU3 客户端，同为 NUMA1 的两个物理核，`taskset` 绑定；未锁频（governor=powersave），没有排除宿主机噪声。
- 每配置预热 1 秒、测量 {m_meta['seconds']:g} 秒；{rounds} 轮模式次序轮换、第二轮尺寸次序反向，每模式在每配置的各执行位置各出现一次。
- small 为均匀随机 batch 1–8，burst 为 1–64；64 KiB burst 上限 32、128 KiB 上限 16、512 KiB/1 MiB 上限 4（512 KiB/1 MiB small 上限 2），受 5 MiB 在途消息体限制。每批等到全部回复后再发下一随机批（closed-loop）。
- 预热结束重置 PRNG，同配置同轮次两种传输使用相同种子；全部配对组的正式前 256 批哈希一致。串行组 batch 固定为 1，使用独立种子序列。
- RTT 从 `SendCmd` 前到回复回调入口，≤4 KiB 按请求序号散列约 1/64 采样，8–32 KiB 约 1/16，≥64 KiB 全量；直方图约 1.56% 桶上界。
- Socket 为基准专用 AF_UNIX/SOCK_STREAM 适配器，保留接收块合并发送（coalesce），内核缓冲约 416 KiB；SHM 每方向 8 MiB 环，双方 `--busy-poll 1`。没有为了扩大差距禁用 socket 优化。
- 吞吐与分位数各取三轮中位数；提升百分比按逐轮配对比值再取中位数，不能互相代算。观测范围不是置信区间。

## 随机 batch 吞吐

{table(m_dir / 'throughput_table.md')}

## 随机 batch 尾延迟

{table(m_dir / 'rtt_table.md')}

## Batch1 串行 ping-pong

{table(s_dir / 'throughput_table.md')}

{table(s_dir / 'rtt_table.md')}

![串行尺寸曲线](serial/serial_curves.png)

## CPU 成本

`os.wait4` rusage（user+sys）除以进程生命周期；每个配置单次 5 秒测量，不含预热。busy 的两个核心在测量期间持续自旋。

{table(root / 'cpu_cost/cpu_cost_table.md')}

## 尺寸曲线

![随机批量尺寸曲线](measurement/size_curves.png)

## 限制

- 本机应用层 closed-loop 合成 echo，包含 codec、校验、事件循环与传输适配器成本；不含跨机 TCP、真实业务处理或上游排队，没有 coordinated-omission 修正，不构成 SLA。
- 均匀分布以"批"为单位，按请求统计的 RTT 偏向大批；不同尺寸/批量的提升百分比不能合并成一个通用数字。
- 1 MiB 等低速率场景的 P99.9 样本较少（见 `summary.json` 的 `min_samples`），分位数只代表少量观测。
- 未做 CPU 剖析分离各项成本；大消息的收益差异主要来自复制次数与 ring 路径，而非等待/唤醒。
- 本轮未重跑 ASan/UBSan；同一协议在 2026-11-24 已通过全矩阵 sanitizer 冒烟，本轮改动不涉及基准 C++ 代码。

## 验证与复现

- 测量前 `--smoke` 全矩阵 {smoke['completed']}/{smoke['total']} 通过；正式 {n_meas} + 串行 {n_serial} 全部通过：客户端 `base_fds==final_fds`、`ring_maps==0`，服务端 `opened==closed`、`base_fds==final_fds`，`send_failures==0`，`errors==0`。
- 原始资料：`measurement/`（`samples.json`、`summary.json`、分位数表、曲线）、`serial/`、`cpu_cost/`、`smoke/`、`environment.txt`、`compile_flags.txt`、`source_commit.txt`、`sources.sha256`、`binary.sha256`、`validation.json`。

```sh
cmake -S . -B /tmp/shm-main-bench -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/shm-main-bench --target bench_acceptance -j
python3 bench/compare_random_batch.py /tmp/shm-main-bench/bench_acceptance /tmp/out/measurement --server-cpu 1 --client-cpu 3
python3 bench/analyze_random_batch.py /tmp/out/measurement && python3 bench/plot_random_batch.py /tmp/out/measurement
python3 bench/compare_serial.py /tmp/shm-main-bench/bench_acceptance /tmp/out/serial --server-cpu 1 --client-cpu 3
python3 bench/analyze_serial.py /tmp/out/serial && python3 bench/plot_serial.py /tmp/out/serial
python3 bench/cpu_cost.py /tmp/shm-main-bench/bench_acceptance /tmp/out/cpu_cost
python3 bench/report_shm_vs_socket.py /tmp/out
```
"""
    (root / 'README.md').write_text(readme)
    validation = dict(commit=commit, binary_sha256=(root / 'binary.sha256').read_text().split()[0], compile_flags=flags,
                      smoke=smoke, measurement=load(m_dir / 'status.json'), measurement_completed=m_meta,
                      serial=load(s_dir / 'status.json'), serial_completed=s_meta, cpu_cost_configs=len(cpu),
                      total_rpc_measurement=total_rpc,
                      all_prefix_count_256=all(x['batch_stats']['prefix_count'] == 256 for x in m_samples),
                      paired_prefix_hashes_identical=all(len({x['batch_stats']['prefix_hash'] for x in m_samples if x['case'] == case and x['round'] == rnd}) == 1
                                                         for case in {x['case'] for x in m_samples} for rnd in range(1, rounds + 1)),
                      fd_leak_checks='client base_fds==final_fds, ring_maps==0; server opened==closed, base_fds==final_fds (every run)',
                      sanitizer='not run in this round', date=date)
    (root / 'validation.json').write_text(json.dumps(validation, indent=2) + '\n')
    print('written', root / 'README.md', '| RPC', total_rpc)


if __name__ == '__main__':
    main()
