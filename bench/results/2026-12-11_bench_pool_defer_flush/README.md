# bench_pool：零拷贝发布从每帧一次推迟到每批一次（2026-12-11）

方案 A：`CommitSendDeferred()` 只推进写位置，不再每帧 `Flush()`；整批写完后由
`NotifyPeer()` 先做一次 `write_pos` release store，再写一次 eventfd。同时在 `Publish`
入口先发布此前累积的零拷贝帧，避免失败路径的 `Cancel()` 把它们一并回滚。

测试配置：`bench_pool` 零拷贝队列模式（1 业务线程 + 1 IO 线程，4 MiB 环，eventfd 通知），
5 s，CPU 10/14/26。

## 结果

| 配置 | 吞吐量 | 消息率 | eventfd 写 | 每次唤醒消息数 | 读 IO CPU |
|---|---:|---:|---:|---:|---:|
| 改前 10 KiB，batch=64 | 21.99 GB/s | 214.8 万条/s | 134,614（26,883/s） | 80.0 | 39.1% |
| 改后 10 KiB，batch=64 | 22.32 GB/s | 217.9 万条/s | 170,337（34,050/s） | 64.0 | 28.9% |
| 改后 10 KiB，batch=128 | 22.52 GB/s | 219.9 万条/s | 85,971（17,180/s） | 128.0 | 20.5% |
| 改后 10 KiB，batch=256 | 22.25 GB/s | 217.3 万条/s | 42,439（8,486/s） | 256.0 | 16.2% |
| 改前 256 KiB，batch=64 | 31.63 GB/s | 12.1 万条/s | 40,221（8,043/s） | 15.0 | 4.7% |
| 改后 256 KiB，batch=64 | 31.40 GB/s | 12.0 万条/s | 39,962（7,987/s） | 15.0 | 4.7% |
| 改前 随机 256 B~256 KiB，batch=64 | 32.37 GB/s | 24.65 万条/s | 39,456（7,891/s） | 31.3 | 5.4% |
| 改后 随机 256 B~256 KiB，batch=64 | 32.57 GB/s | 24.8 万条/s | 39,728（7,931/s） | 31.3 | 5.5% |

所有轮次链路错误 0；8 个测试程序（test_connection / test_codec / test_ringbuf_boundary /
test_random_batch / test_reactor / test_ringbuf_process / test_ringbuf_wrap / test_ringbuf_model）
全部通过。

## 结论

1. **发布次数确实降下来了**：10 KiB、batch=64 时，`write_pos` release store 从约 215 万次/s
   降到约 3.4 万次/s（每批一次），但吞吐只从 21.99 变为 22.32 GB/s（约 +1.5%，在波动范围内）。
   说明 release store 不是 10 KiB 的瓶颈。
2. **读侧 CPU 明显下降**：10 KiB 下从 39.1% 降到 28.9%（batch=64），batch=128 时进一步降到
   20.5%。原因是读端现在按批收割，空转轮询和 `TryReceiveBatch` 空转调用减少。
3. **batch=128 是当前 10 KiB 的较优值**：22.52 GB/s、eventfd 写 17,180 次/s、读 IO 20.5%；
   batch=256 吞吐不再提升（22.25 GB/s），但 eventfd 写和读 CPU 继续下降。
4. **256 KiB 与随机包长没有变化**：大包的固定开销占比可忽略，发布次数不是瓶颈。
5. **下一步**：10 KiB 距离 30 GB/s 还差约 7 GB/s，剩余开销在每条消息的 `new Item/delete`、
   `unique_ptr` 队列传递、`ReserveSend/CommitSend` 调用与检查。需要方案 C（对象池/扁平
   描述符数组）和方案 B（多帧零拷贝批量预留）才能继续逼近 4 MiB 环约 32 GB/s 的写带宽上限。
