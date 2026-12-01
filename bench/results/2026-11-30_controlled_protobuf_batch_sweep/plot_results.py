import json
from pathlib import Path
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
p=Path(__file__).resolve().parent
s=json.loads((p/'summary.json').read_text())
batches=[1,2,4,8,16,32,64,128]
old=[s[f'batch{b}-{b}-busy-legacy-client-legacy-server'] for b in batches]
new=[s[f'batch{b}-{b}-busy-asio-client-asio-server'] for b in batches]
fig,axes=plt.subplots(1,2,figsize=(11,4),constrained_layout=True)
for values,label in [(old,'Legacy busy API'),(new,'Current Asio-style hybrid')]:
 axes[0].plot(batches,[x['rpc_s']/1e6 for x in values],marker='o',label=label)
 axes[1].plot(batches,[x['p50_us'] for x in values],marker='o',label=label)
axes[0].set_ylabel('Throughput (million RPC/s)')
axes[1].set_ylabel('P50 RTT (microseconds)')
for ax in axes:
 ax.set_xscale('log',base=2);ax.set_xticks(batches);ax.set_xticklabels(batches)
 ax.set_xlabel('Fixed batch size');ax.grid(alpha=.25);ax.legend(fontsize=8)
fig.suptitle('1KiB serialized Protobuf, busy polling, matched workload — median of 5 rounds')
fig.savefig(p/'fixed_batch_comparison.svg')
fig.savefig(p/'fixed_batch_comparison.png',dpi=160)
