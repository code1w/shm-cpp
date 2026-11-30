#!/usr/bin/env python3
"""Report focused POD IPC comparison from all paired runs, retaining variability."""
import argparse
import json
from pathlib import Path


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('results');args=p.parse_args()
    root=Path(args.results);rows=json.loads((root/'measurement/summary.json').read_text())
    config=json.loads((root/'measurement/config.json').read_text())
    burst=[x for x in rows if x['profile']=='burst'];serial=[x for x in rows if x['profile']=='serial']
    if len(burst)!=15 or len(serial)!=3 or any(x['rounds']!=config['rounds'] for x in rows):return 2
    report=['# 512B–4KiB：双进程 POD，UDS vs SHM busy', '',
        '当前SHM代码包含RAII注册句柄，busy循环已删除PAUSE/YIELD。本轮为两个独立进程、两个物理核心；消息体包括8B序号，线格式另加4B tag。', '',
        f"15档消息长度，每256B一档；随机batch均匀分布于1–64，整批回复完成后发送下一批。另有512B、2KiB、4KiB的batch1对照。{config['rounds']}轮，每次预热{config['warmup']}秒、测量{config['seconds']}秒；场景反向排序，UDS/SHM按AB/BA交错、配对种子相同。", '',
        '双方使用同一Release二进制、SimplePodCodec、序号/内容校验和RTT直方图。UDS保留发送合并优化，SHM采用生产busy模式；不会为了扩大差距禁用UDS优化。', '',
        f"CPU：服务端{config['cpus'][0]}、客户端{config['cpus'][1]}，NUMA1；每个进程限制在一个物理核上。SHM busy持续占用CPU，UDS可以阻塞，CPU占用方式不同。", '',
        f"RTT散列约1/{config['stride']}采样，约1/64消息做完整内容检查，其余验证序号及边界。过程日志与/proc扫描关闭，统计在结束后输出；没有新增逐消息随机生成、日志或动态统计分配。", '',
        '表内吞吐与分位数取各模式独立中位数；提升为逐轮配对百分比的中位数，两者不能相互代算。直方图是约1.56%分辨率的桶上界。未锁频，五轮观测范围不是置信区间，也不是业务SLA。', '',
        '## 主要结论', '',
        f"随机batch 1–64的配对吞吐提升为{min(x['paired_rpc_gain_pct'] for x in burst):.1f}%–{max(x['paired_rpc_gain_pct'] for x in burst):.1f}%，P50 RTT降低{min(x['paired_p50_reduction_pct'] for x in burst):.1f}%–{max(x['paired_p50_reduction_pct'] for x in burst):.1f}%。", '',
        '2KiB的随机批量结果与先前约翻倍吞吐、约70% RTT降低的结论相近；batch1对照显示更大的相对收益。UDS合并发送与批量收割已经摊薄等待/系统调用成本，SHM并不会让整个codec、校验、收发循环按减少的复制次数等比例加速。该对照支持批量摊销的解释，但没有通过CPU剖析精确分离各项成本。', '',
        '## 随机 batch 1–64：15档完整结果', '',
        '| POD消息体 | UDS RPC/s | SHM busy RPC/s | 吞吐提升 | UDS P50 µs | SHM P50 µs | RTT降低 |', '|---|---:|---:|---:|---:|---:|---:|']
    for x in burst:
        a=x['socket'];b=x['shm-busy'];report.append(f"| {x['bytes']}B | {a['rpc_s']:,.0f} | {b['rpc_s']:,.0f} | {x['paired_rpc_gain_pct']:+.1f}% | {a['p50_us']:.3f} | {b['p50_us']:.3f} | {x['paired_p50_reduction_pct']:+.1f}% |")
    report+=['','## 尾延迟与双向消息体流量','','| POD消息体 | UDS P99/P99.9 µs | SHM P99/P99.9 µs | P99.9降低 | UDS双向MiB/s | SHM双向MiB/s |','|---|---:|---:|---:|---:|---:|']
    for x in burst:
        a=x['socket'];b=x['shm-busy'];report.append(f"| {x['bytes']}B | {a['p99_us']:.3f}/{a['p999_us']:.3f} | {b['p99_us']:.3f}/{b['p999_us']:.3f} | {x['paired_p999_reduction_pct']:+.1f}% | {a['duplex_payload_mib_s']:.2f} | {b['duplex_payload_mib_s']:.2f} |")
    report+=['','流量为完成RPC/s × 消息体字节 × 2 / 1024²，不包含4B tag；SHM与UDS都计算请求＋回复的消息体。','','## Batch1：通知/等待影响的对照','','| 消息体 | UDS RPC/s | SHM busy RPC/s | 吞吐提升 | UDS/SHM P50 µs | RTT降低 |','|---|---:|---:|---:|---:|---:|']
    for x in serial:
        a=x['socket'];b=x['shm-busy'];report.append(f"| {x['bytes']}B | {a['rpc_s']:,.0f} | {b['rpc_s']:,.0f} | {x['paired_rpc_gain_pct']:+.1f}% | {a['p50_us']:.3f}/{b['p50_us']:.3f} | {x['paired_p50_reduction_pct']:+.1f}% |")
    report+=['','## 结果边界与原始资料','','本轮为本机应用层通信测试，包含codec、事件循环及传输适配器成本；不含跨机TCP或真实业务处理。吞吐与RTT不会按同一比例变化：随机批量下多个RPC在途，UDS也能摊薄发送/唤醒成本。', '',
        'SHM每方向8MiB环；UDS内核缓冲受sysctl限制，实际SO_SNDBUF/SO_RCVBUF记录在每次原始日志。4KiB×64的在途帧约256KiB，UDS合并和批量派发保持既有策略。', '',
        '[完整五轮摘要](measurement/summary.json)保存吞吐范围、配对提升范围、平均batch和RTT样本数；[原始样本](measurement/samples.json)保存全部配对记录；逐进程JSONL、命令、标准错误均在measurement。', '',
        '## 曲线', '', '![吞吐与P50 RTT](midrange.png)']
    (root/'README.md').write_text('\n'.join(report)+'\n')
    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    sizes=[x['bytes'] for x in burst]
    fig,axes=plt.subplots(2,1,figsize=(11,8),sharex=True,constrained_layout=True)
    for mode,label,color in [('socket','UDS','#64748b'),('shm-busy','SHM busy','#16a34a')]:
        y=[x[mode]['rpc_s']/1e6 for x in burst]
        axes[0].plot(sizes,y,'o-',label=label,color=color)
        axes[0].fill_between(sizes,[x[mode]['rpc_range'][0]/1e6 for x in burst],[x[mode]['rpc_range'][1]/1e6 for x in burst],color=color,alpha=.15)
        axes[1].plot(sizes,[x[mode]['p50_us'] for x in burst],'o-',label=label,color=color)
    axes[0].set_ylabel('Million RPC/s');axes[1].set_ylabel('P50 RTT (microseconds)');axes[1].set_xlabel('POD body bytes (excluding 4B tag)')
    for ax in axes:ax.grid(alpha=.25);ax.legend()
    axes[1].set_xticks(sizes);axes[1].tick_params(axis='x',labelrotation=45)
    fig.suptitle('Two-process POD IPC: UDS vs SHM busy, random batch 1-64\nShading: observed throughput range; not a confidence interval')
    fig.savefig(root/'midrange.png',dpi=160);fig.savefig(root/'midrange.svg')
    print(root/'README.md');return 0


if __name__=='__main__':
    import sys
    sys.exit(main())
