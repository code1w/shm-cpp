# 基准结果归档

只保留最近一次测量的完整结果目录。`README.md` 是结论与完整表格，`summary.json` / `samples.json` 是当时分析脚本读取的聚合数据，`*.png` / `*.svg` 是尺寸曲线。索引与历史结论见 [bench.md](../bench.md)。

当前保留三个目录，均为旧接口删除前（2026-12-01）测得的历史记录；对应的 SHM-vs-socket、受控对照与 any-vs-typed 测量脚本已随旧接口一并删除，不能从当前源码树复现：

- `2026-12-01_main_shm_busy_vs_socket/` — SHM busy vs Unix socket：15 尺寸 × 随机 1–8/1–64 × socket/busy/eventfd 3 轮，全尺寸 batch1 串行对照和双方 CPU 占用。
- `2026-12-01_controlled_asio_vs_legacy_busy/` — 统一负载下 Asio 风格接口 vs 旧接口（busy、绑核）。
- `2026-12-01_legacy_any_vs_typed_busy/` — 旧接口 `std::any` 路径 vs 类型化路径（busy、绑核）。

新测量使用 `bench_async_server` / `bench_async_echo`（SHM busy）与裸 `bench_socket` 基线，结果写入 `bench/results/<日期>_<名称>/` 并覆盖上一次。

## 2026-12-01 清理

- 移除 2026-11-07 至 2026-11-30 的全部结果目录（各轮 SHM vs socket、随机批量、chain 回环、registration、asio/controlled 对照、7 天 soak 等），只保留 `2026-12-01_main_shm_busy_vs_socket/`。
- 更早一轮已先移除逐进程原始日志（`*.jsonl`、`*.stderr`、`*.command.json`、`raw/`、`source_snapshot*/`、`*.log`）。
- 被删除的报告与汇总保留在 git 历史 `66d24b78`；原始逐进程日志保留在 `1c1a3c81` 及之前。
- 2026-12-02：随旧接口删除 `compare_*.py` / `analyze_*.py` / `plot_*.py` / `report_*.py` / `run_*.py` 等测量脚本，归档结果仅作历史记录。
