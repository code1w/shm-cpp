# SHM 忙轮询接收模式

> 一句话：busy 模式让读方持续轮询环，不再睡眠等待 eventfd；延迟更低，
> 但读方会占满一个核。
>
> 读完你能得到什么：知道 busy 模式如何开启、它与 eventfd 模式的行为差异，
> 以及它的 CPU 代价和适用边界。

默认接收方式是 eventfd 通知：读方读空后经 `RingChannel::PrepareWait` 声明睡眠，写方仅在发现读方等待时写一次 eventfd。`Connection` 可以把接收切换为忙轮询，必须在首次收发之前开启：

```cpp
shm::Reactor reactor;
shm::Connection peer;
peer.Connect(shm::Endpoint("/tmp/shm-demo.socket"));
peer.Attach(reactor);
while (!peer.HandshakeDone())
{
    peer.Progress();
    reactor.Wait(1);
}
peer.SetBusyPolling(true);   // 之后不再进入 poll 等待
```

两端各自在自己的连接上配置。两端均启用可测试完整忙轮询；也支持只启用一端，与默认 eventfd 模式的对端互通。

## 运行机制

`SetBusyPolling(true)` 在连接已建立时调用 `RingChannel::SetReaderPolling()`，把共享环的 `reader_wait` 置为 polling（永不睡眠，且不再武装等待）；对端沿用 `ShouldNotify` 协议，读到 polling 直接返回——既不写 eventfd，也不执行通知路径上的 seq_cst 栅栏（轮询读方永不睡眠，与发布不构成丢唤醒竞争）。轮询方直接 `TryReceiveBatch`（Peek / 解析 / `CommitRead`），不读取通知 fd。共享内存布局和握手协议均未改变。

忙轮询的循环由调用方编写：反复调用 `TryReceiveBatch` 直到返回 `kWouldBlock`，此时不要再调用 `Reactor::Wait`（那会引入一次 `poll` 系统调用），直接进入下一轮。`bench_reactor_server` / `bench_reactor_echo` 是这种写法的参考实现。

`TryReceiveBatch` 在环空时不调用 `PrepareWait`（否则会把自己标成等待并让对端开始写 eventfd），直接返回 `kWouldBlock`。

## 代价与边界

- 运行期间，即使没有消息，每个忙轮询的进程也会持续占用一个逻辑 CPU。应把两端绑定到不同的物理核心，并保证可信 SPSC、有限连接和可控处理量。
- 忙轮询期间不会进入 `Reactor::Wait`，因此**就绪状态不再刷新**：对端退出只能靠 `TryReceiveBatch` 在环空时对握手 socket 的探测发现，且该探测每次就绪只做一次。需要可靠检测断连时不要开启忙轮询。
- 一次开启不能撤销：对端已停止写通知 eventfd，退回 `Reactor::Wait` 会永久阻塞。需要恢复通知模式请重新建连。
- "不使用 fd 通知"仅指稳定运行后的消息通知路径。握手仍创建/传递 eventfd，保留 UDS 生命周期检测；连接安装前的发送也可能产生一次通知。不应将其描述为完全无 fd 或完全无系统调用。

## 测试与基准

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target test_connection bench_reactor_server bench_reactor_echo -j
./build/test_connection   # 握手、超时、背压、对端退出、裸通道互通
```

基准双方均开启忙轮询（`bench_reactor_server` 第二参数、`bench_reactor_echo` 第三参数），例如在两个终端运行：

```sh
taskset -c 9  build/bench_reactor_server /tmp/shm-poll-demo.socket 1
taskset -c 13 build/bench_reactor_echo /tmp/shm-poll-demo.socket 1 64 10 1   # BUSY=1 BATCH_MAX=64 SECONDS=10 SEED=1
```

客户端测量完成自动退出，服务端需发送 SIGTERM/SIGINT 停止。BUSY 参数为 `0` 即为默认 eventfd 模式，按备忘不再单独测量。

## 错误码契约

`SetBusyPolling` 无返回值：它只设置本地标志，并在连接已建立时写一次共享内存的 `reader_wait`。真正的失败（环损坏、对端退出）由后续 `TryReceiveBatch` 的返回值报告。
