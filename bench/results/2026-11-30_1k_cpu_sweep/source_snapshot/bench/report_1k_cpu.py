#!/usr/bin/env python3
"""Report a 1KiB fixed-batch sweep, including measured main-thread CPU."""
import argparse
import json
from pathlib import Path
import statistics


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('results')
    args = parser.parse_args()
    root = Path(args.results)
    folders = ['measurement', 'extended']
    report = ['# 1KiB UDS 与 SHM busy：在途批量及主线程 CPU 专项测试', '',
        '两个独立进程，服务端 CPU1、客户端 CPU3，两个不同物理核、同属 NUMA1。'
        '每个场景三轮，每轮预热1秒、正式测量5秒；模式顺序交错，第二轮反向场景。', '',
        '固定 batch，整批回复完成后发送下一批。1KiB 消息体包括8B序号，另加4B tag。'
        'UDS 开启发送合并，SHM 为生产 busy 模式；双方使用同一 Release 二进制及 SimplePodCodec。'
        'RTT 约1/64采样，完整内容约1/64检查，所有消息检查序号；关闭过程日志。', '',
        'CPU 从外部读取主线程 /proc/PID/task/PID/stat 的 utime/stime，预热后采样4.5秒；'
        '100%表示一个核。CPU 包含用户态、内核态及 busy 空转，不表示全部时间都在处理消息。'
        '吞吐和延迟取三轮中位数；吞吐提升取逐轮配对百分比的中位数。', '']
    for folder in folders:
        data = root/folder
        if not data.exists():
            continue
        status = json.loads((data/'status.json').read_text())
        if status['state'] != 'passed':
            return 2
        rows = json.loads((data/'summary.json').read_text())
        samples = json.loads((data/'samples.json').read_text())
        report += ['## '+('初始扫描' if folder=='measurement' else '扩大在途量后的对比'), '',
            '| 在途请求数 | UDS RPC/s | SHM busy RPC/s | 配对吞吐提升 | UDS CPU 客户端/服务端 | SHM CPU 客户端/服务端 | UDS/SHM P50 RTT µs |',
            '|---:|---:|---:|---:|---:|---:|---:|']
        for row in rows:
            a,b = row['uds'],row['shm-busy']
            selected = [x for x in samples if x['batch']==row['batch']]
            pairs = [{x['mode']:x for x in selected if x['round']==r} for r in sorted({x['round'] for x in selected})]
            gain = statistics.median((p['shm-busy']['msg_s']/p['uds']['msg_s']-1)*100 for p in pairs)
            report.append(f"| {row['batch']} | {a['rpc_s']:,.0f} | {b['rpc_s']:,.0f} | {gain:+.1f}% | "
                f"{a['cpu']['client']['total_pct']:.1f}% / {a['cpu']['server']['total_pct']:.1f}% | "
                f"{b['cpu']['client']['total_pct']:.1f}% / {b['cpu']['server']['total_pct']:.1f}% | "
                f"{a['p50_us']:.3f} / {b['p50_us']:.3f} |")
        report += ['',f'[完整摘要]({folder}/summary.json) · [逐轮结果]({folder}/samples.json)', '']
    extended = root/'extended/summary.json'
    if extended.exists():
        rows = json.loads(extended.read_text())
        low = next((r for r in rows if r['batch']==1024), None)
        high = next((r for r in rows if r['batch']==4096), None)
        if low is not None and high is not None:
            a,b = high['uds'],high['shm-busy']
            increase = (a['rpc_s']/low['uds']['rpc_s']-1)*100
            report += ['## CPU 与吞吐平台', '',
                f"在途量从1024增加到4096，UDS吞吐仅增加{increase:.1f}%。batch4096时客户端主线程CPU为"
                f"{a['cpu']['client']['total_pct']:.1f}%，服务端为{a['cpu']['server']['total_pct']:.1f}%；"
                '客户端接近满核，服务端仍有余量。SHM busy两端接近满核，但CPU包含轮询空转。', '',
                f"batch4096时UDS客户端用户态/内核态CPU分别为{a['cpu']['client']['user_pct']:.1f}%/"
                f"{a['cpu']['client']['system_pct']:.1f}%；SHM busy分别为{b['cpu']['client']['user_pct']:.1f}%/"
                f"{b['cpu']['client']['system_pct']:.1f}%。这是CPU时间分类，不是精确函数级成本归因。", '']
    report += ['## 范围与验证', '',
        '扩展扫描仅把基准程序的固定容量 RTT 时间戳数组、batch 计数数组及批量上限由256扩到4096，'
        '仍保留5MiB在途帧限制；没有修改通信库。初始扫描与扩展扫描各自使用一个双方共享的二进制，'
        '指纹见 config.json 及 environment.json / extended_environment.json。', '',
        '所有成功样本检查请求序号、内容抽检、错误计数、连接关闭、fd及共享内存映射恢复。'
        '逐进程命令、JSONL与标准错误均归档。CPU采样记录包含用户态/内核态占比及线程数量。', '',
        '本测试为固定批量的闭环 echo，不含真实业务。大批量可提高吞吐，也会增加排队 RTT。'
        '未锁频，三轮范围不是置信区间；主线程 CPU接近100%不能单独证明消息处理饱和。', '',
        '![吞吐与主线程CPU](cpu_sweep.png)']
    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    fig,axes = plt.subplots(2,1,figsize=(10,7),sharex=True,constrained_layout=True)
    for folder in folders:
        data=root/folder
        if not data.exists():
            continue
        rows=json.loads((data/'summary.json').read_text())
        batches=[r['batch'] for r in rows]
        for mode,color in [('uds','#64748b'),('shm-busy','#16a34a')]:
            axes[0].plot(batches,[r[mode]['rpc_s']/1e6 for r in rows],'o-',color=color,label=f'{mode} ({folder})')
            for role,style in [('client','-'),('server','--')]:
                axes[1].plot(batches,[r[mode]['cpu'][role]['total_pct'] for r in rows],style,color=color,label=f'{mode} {role} ({folder})')
    axes[0].set_ylabel('Million RPC/s'); axes[1].set_ylabel('Main-thread CPU (%)')
    axes[1].set_xlabel('Fixed in-flight batch'); axes[1].set_xscale('log',base=2)
    for ax in axes:
        ax.grid(alpha=.25); ax.legend(fontsize=8)
    fig.savefig(root/'cpu_sweep.png',dpi=160)
    (root/'README.md').write_text('\n'.join(report)+'\n')
    return 0


if __name__ == '__main__':
    import sys
    sys.exit(main())
