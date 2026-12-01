# 基准结果归档

只保留最近一次测量的完整结果目录。`README.md` 是结论与完整表格，`summary.json` / `samples.json` 是分析脚本读取的聚合数据，`*.png` / `*.svg` 是尺寸曲线。索引与历史结论见 [bench.md](../bench.md)、[chain.md](../chain.md)、[random_batch.md](../random_batch.md)。

## 2026-12-01 清理

- 移除 2026-11-07 至 2026-11-30 的全部结果目录（各轮 SHM vs socket、随机批量、chain 回环、registration、asio/controlled 对照、7 天 soak 等），只保留 `2026-12-01_main_shm_busy_vs_socket/`。
- 更早一轮已先移除逐进程原始日志（`*.jsonl`、`*.stderr`、`*.command.json`、`raw/`、`source_snapshot*/`、`*.log`）。
- 被删除的报告与汇总保留在 git 历史 `66d24b78`；原始逐进程日志保留在 `1c1a3c81` 及之前。
- 串行 ping-pong、分析与 CPU 成本脚本已移至 `bench/compare_serial.py`、`bench/analyze_serial.py`、`bench/plot_serial.py`、`bench/cpu_cost.py`，不随结果目录删除。
