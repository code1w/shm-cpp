# Asio 风格重构：验证与性能记录

分支：`refactor/asio-style-ipc`。新公共入口为 `<shm_ipc/async.hpp>`，旧接口保留。

## 验证

- 新增 context/connection/Protobuf 三个测试以 `-fno-exceptions` 编译并通过。
- 覆盖延迟完成、取消、停止/恢复、跨线程post、定时器公平性及极端截止时间、分配失败恢复、并行慢握手、满环背压、非镜像回绕、视图生命周期、旧通道互通与资源清理。
- ASan/UBSan 和 leak detection 通过。
- 原有22个回归测试全部通过，见 [regression.json](regression.json)。
- 独立客户端/服务端完成20,000次echo、双方退出0且socket路径清理，见 [examples.json](examples.json)。
- 四进程旧接口POD与Protobuf各6个1KiB配置通过，覆盖UDS/eventfd/busy、batch1–8/1–64，每次固定257RPC；这些短运行验证兼容性，不用于性能推断。

## 新旧API配对基准

两个独立进程，各绑定一个物理核：服务端CPU1、客户端CPU3。1KiB POD，随机batch均匀1–128；每轮预热1秒、测量5秒，三轮交错配对，同轮前256批哈希一致，RTT约1/64采样。

新基准使用 `try_send_message` 发送有界批量，背压时才转入异步等待；服务端使用借用视图回显。旧基准使用 `SendCmd`/`SimplePodCodec`。旧格式为POD+4B tag，新格式另加8B外层消息帧头；操作组织也不同。不是相同线上协议的逐指令A/B。

| 模式 | 旧接口 RPC/s | 新接口 RPC/s | 配对吞吐变化 | 旧接口 P50 µs | 新接口 P50 µs |
|---|---:|---:|---:|---:|---:|
| eventfd | 2,475,942 | 2,406,568 | -2.5% | 14.720 | 18.176 |
| busy | 2,952,008 | 2,675,934 | -9.4% | 14.208 | 17.152 |

本轮新API busy吞吐仍低于旧接口，P50也更高；不能宣称重构性能持平或提升。该分支交付异步执行、明确取消与缓冲区生命周期，保留旧接口供现有高吞吐路径继续使用。未做函数级成本归因，也未锁频。

[完整三轮结果](native_api/samples.json) · [吞吐范围和P99](native_api/summary.json) · [配置及二进制指纹](native_api/config.json) · [源码与编译环境](fingerprints.json)

[四进程POD](chain_pod/status.json) · [四进程Protobuf](chain_protobuf/status.json)
