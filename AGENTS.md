# 错误处理约定

- 错误处理使用返回错误码，调用方必须检查并处理错误；优先使用已有的 `shm::ErrorCode`。
- 不得引入 `try`、`catch` 或 `throw`，测试也不得通过抛异常验证新增功能。
- 内存分配失败返回 `kNoMemory`，采用不抛异常的分配和存储方式，不通过捕获异常转换错误码。
- 仓库中的历史异常处理代码不能作为新增异常处理的依据。修改历史实现时仍应遵循上述约定，并保持资源清理和失败恢复行为。

# 基准测试备忘（2026-12-01，2026-12-02 更新）

- 后续 bench 测试不再测量、也不再报告 SHM eventfd 模式；SHM 一律使用 busy 轮询（`bench_reactor_server PATH 1` / `bench_reactor_echo PATH 1 BATCH_MAX SECONDS SEED [BATCH_MIN]`），对照组为 Unix socket。
- 报告表格与图例中的 SHM 统一写作 `SHM`。
- 旧的 SHM-vs-socket / 受控对照 / chain 自动化脚本已随旧接口一并删除；`bench/results/` 下由已删除基准测得的目录只是历史记录，不能从当前源码树复现。新测量只使用 `bench_reactor_server` / `bench_reactor_echo`（SHM busy）与裸 `bench_socket` 基线。
- 新结果写入 `bench/results/<日期>_<名称>/` 并覆盖上一次结果，只保留最近一次；逐进程原始日志不入库。
