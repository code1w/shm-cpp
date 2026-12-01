#!/usr/bin/env python3
"""Serial size curves: throughput and per-request RTT for SHM busy vs Unix socket."""
import json
from pathlib import Path
import sys
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt

out = Path(sys.argv[1])
data = json.loads((out / 'summary.json').read_text())
colors = {'shm-busy': '#16a34a', 'socket': '#ea580c'}
sizes = sorted({x['bytes'] for x in data})
points = [next(x for x in data if x['bytes'] == s) for s in sizes]
fig, axes = plt.subplots(1, 2, figsize=(14, 5), constrained_layout=True)
for mode, color in colors.items():
    axes[0].plot(sizes, [x[mode]['rpc_s'] for x in points], marker='o', ms=4, label=mode, color=color)
    axes[0].fill_between(sizes, [x[mode]['rpc_range'][0] for x in points], [x[mode]['rpc_range'][1] for x in points], color=color, alpha=.12)
    axes[1].plot(sizes, [x[mode]['p50_us'] for x in points], marker='o', ms=4, label=mode + ' P50', color=color)
    axes[1].plot(sizes, [x[mode]['p999_us'] for x in points], linestyle='--', color=color, alpha=.65, label=mode + ' P99.9')
for ax in axes:
    ax.set_xscale('log', base=2); ax.set_yscale('log'); ax.set_xlabel('payload bytes'); ax.grid(alpha=.3); ax.legend()
axes[0].set_ylabel('RPC/s (ping-pong, batch 1)'); axes[1].set_ylabel('RTT µs')
fig.suptitle('Serial ping-pong: SHM busy polling vs coalesced Unix socket\nShaded ranges are round observations, not confidence intervals')
for ext in ('png', 'svg'):
    fig.savefig(out / f'serial_curves.{ext}', dpi=150)
print('written', out / 'serial_curves.png')
