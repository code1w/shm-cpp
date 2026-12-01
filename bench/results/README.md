# 基准结果归档

每个子目录对应一次测量，`README.md` 是结论与完整表格，`summary.json` / `samples.json` 是分析脚本读取的聚合数据，`*.png` / `*.svg` 是尺寸曲线。索引与历史结论见 [bench.md](../bench.md)、[chain.md](../chain.md)、[random_batch.md](../random_batch.md)。

## 2026-12-01 清理

仓库曾跟踪约 138 MB、2.2 万个基准文件，其中绝大部分是逐进程原始日志。本次移除了：

- `*.jsonl`、`*.stderr`、`*.command.json`：每次测量的逐进程输出与命令记录；
- `raw/`、`source_snapshot*/`：原始运行目录和源码副本；
- `*.log`：构建、配置、进度与控制台日志；
- 7 天 soak 的 `server.jsonl` / `client.jsonl` / `resources.csv` / 控制台日志（`result.json` 等汇总保留）；
- 无 README、无引用的 `2026-11-10_final/`。

上述文件保留在 git 历史中（提交 `da449f4` 及之前）。个别 README 中"原始资料"段落仍按测量时的目录结构描述，请以本说明为准。各目录内的 `run*.py` / `analyze*.py` 保留，配合 `bench/` 下的驱动脚本可重跑。
