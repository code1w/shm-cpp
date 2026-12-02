# SHM 忙轮询接收模式

默认接收方式是 eventfd 通知：读方读空后经 `RingChannel::PrepareWait` 声明睡眠，写方仅在发现读方等待时写一次 eventfd。`io_context` 支持把数据面切换为忙轮询，必须在注册任何连接、定时器或 `post` 之前开启：

```cpp
shm::io_context context;
const auto ec = context.set_busy_polling(true); // 默认每 256 轮 spin 检查一次控制 fd
if (ec != shm::ErrorCode::kOk) return ec;
shm::acceptor listener(context);
shm::connection peer(context);
// open / async_accept / async_connect / start_receive，随后 context.run()
```

服务端和客户端各自在自己的 `io_context` 上配置。两端均启用可测试完整忙轮询；也支持只启用一端，与默认 eventfd 模式的对端互通。

## 运行机制

启用后 `connection_state` 在连接安装时调用 `RingChannel::SetReaderPolling()`，把共享环的 `reader_wait` 置为 awake 且不再武装睡眠；对端沿用 `ShouldNotify` 协议，发现读方 awake 就跳过 eventfd 写入。轮询方直接 Peek / 解析 / CommitRead，不读取通知 fd。共享内存布局和握手协议均未改变。

`io_context::run` 每轮先执行就绪的完成回调（最多 256 个，避免 handler 互相 `post` 时饿死控制 fd），然后调用 `reactor_.probe()`：对每个已注册连接执行 `drain_stream()`，对连续可读快照解析全部完整帧并直接投递（默认每轮最多 `receive_options::max_messages_per_turn` 条）。若本轮没有分发任何回调、探测无新就绪，且 spin 计数未达到 `control_interval`，则直接进入下一轮；达到计数或出现就绪/完成时，才以 `timeout=0` 调用一次非阻塞 `poll` 检查控制 fd（UDS 断连、监听 socket、握手完成、timerfd、跨线程 `post` 的唤醒 fd），然后分发就绪事件。`set_busy_polling(true, N)` 可以把 N 配置为其他正整数；N 越大控制检查越稀疏，CPU 占用不变，但定时器/断连的最大延迟越大。

busy 模式下 `drain_stream` 在环空时不调用 `PrepareWait`（否则会把自己标成等待并让对端开始写 eventfd）；若一段快照只含不完整帧且 `write_pos` 未变化，则本轮直接返回 idle，避免死循环。

## 代价与边界

- 运行期间，即使没有消息，每个 busy `io_context` 也会持续占用一个逻辑 CPU。应把两端绑定到不同的物理核心，并保证可信 SPSC、有限连接和可控处理量。
- 业务消息回调必须及时返回；控制检查间隔以循环轮数计，不是时间上界，当前无限制排空策略仍可能延后定时器/断连处理。这里没有新增实时性保证。
- "不使用 fd 通知"仅指稳定运行后的消息通知路径。握手仍创建/传递 eventfd，保留 UDS 生命周期检测，`io_context` 仍有控制 fd 及周期性 poll 系统调用；连接安装前的发送也可能产生一次通知。不应将其描述为完全无 fd 或完全无系统调用。

## 测试与基准

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target test_async_context test_async_connection test_batched_receive test_batched_send \
                              bench_async_server bench_async_echo -j
./build/test_async_context     # busy / eventfd 两种模式都跑一遍 run / stop / post / timer
./build/test_async_connection   # busy / eventfd 两种模式都跑一遍 accept / connect / 背压 / 关闭
```

基准双方均开启 busy 轮询（`bench_async_server` 第二参数、`bench_async_echo` 第三参数），例如在两个终端运行：

```sh
taskset -c 9  build/bench_async_server /tmp/shm-poll-demo.socket 1
taskset -c 13 build/bench_async_echo /tmp/shm-poll-demo.socket 1 64 10 1   # BUSY=1 BATCH_MAX=64 SECONDS=10 SEED=1
```

客户端测量完成自动退出，服务端需发送 SIGTERM/SIGINT 停止。BUSY 参数为 `0` 即为默认 eventfd 模式，按备忘不再测量。

## 错误码契约

`set_busy_polling` 返回 `kOk` 或 `kInvalidArgument`（已有未完成操作、正在运行或检查间隔为零）；失败不改变配置。
