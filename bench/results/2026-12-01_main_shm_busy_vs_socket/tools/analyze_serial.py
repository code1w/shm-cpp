#!/usr/bin/env python3
"""Summarize paired serial runs: per-mode medians plus round-paired SHM busy gains."""
import json
from pathlib import Path
import statistics as st
import sys

out = Path(sys.argv[1])
meta = json.loads((out / 'completed.json').read_text())
samples = json.loads((out / 'samples.json').read_text())
if not meta['completed'] or meta['smoke'] or len(samples) != meta['records']:
    raise SystemExit('incomplete or smoke run')
modes = meta['modes']; summary = []
for case in dict.fromkeys(x['case'] for x in samples):
    pairs = []
    for repeat in range(1, meta['rounds'] + 1):
        entries = [x for x in samples if x['case'] == case and x['round'] == repeat]
        pair = {x['mode']: x for x in entries}
        if len(entries) != len(modes) or set(pair) != set(modes) or len({x['seed'] for x in entries}) != 1:
            raise SystemExit('unpaired samples for ' + case)
        pairs.append(pair)
    first = pairs[0]['socket']
    row = dict(case=case, bytes=first['bytes'], profile=first['profile'], minimum=first['minimum'], maximum=first['maximum'])
    for mode in modes:
        runs = [p[mode] for p in pairs]
        row[mode] = dict(rpc_s=st.median(x['msg_s'] for x in runs),
            payload_mib_s=st.median(x['msg_s'] * x['bytes'] / 1048576 for x in runs),
            duplex_payload_mib_s=st.median(x['msg_s'] * x['bytes'] * 2 / 1048576 for x in runs),
            rpc_range=[min(x['msg_s'] for x in runs), max(x['msg_s'] for x in runs)],
            min_samples=min(x['samples'] for x in runs), max_rtt_us=st.median(x['max_ns'] / 1000 for x in runs),
            **{k + '_us': st.median(x[k + '_ns'] / 1000 for x in runs) for k in ['p50', 'p99', 'p999']})
    row['shm-busy']['paired_rpc_gain_pct'] = st.median((p['shm-busy']['msg_s'] / p['socket']['msg_s'] - 1) * 100 for p in pairs)
    row['shm-busy']['paired_rpc_gain_range_pct'] = [min((p['shm-busy']['msg_s'] / p['socket']['msg_s'] - 1) * 100 for p in pairs),
                                                     max((p['shm-busy']['msg_s'] / p['socket']['msg_s'] - 1) * 100 for p in pairs)]
    for key in ['p50', 'p99', 'p999']:
        row['shm-busy']['paired_' + key + '_reduction_pct'] = st.median((1 - p['shm-busy'][key + '_ns'] / p['socket'][key + '_ns']) * 100 for p in pairs)
    summary.append(row)
(out / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
throughput = ['| 消息体 | Socket RPC/s | SHM busy RPC/s | 配对吞吐提升 | 提升范围 |', '|---|---:|---:|---:|---:|']
rtt = ['| 消息体 | Socket P50/P99/P99.9 µs | SHM busy P50/P99/P99.9 µs | P50降低 | P99.9降低 | Socket 双向MiB/s | SHM busy 双向MiB/s |',
       '|---|---:|---:|---:|---:|---:|---:|']
for row in summary:
    a, b = row['socket'], row['shm-busy']
    label = f"{row['bytes']}B"
    throughput.append(f"| {label} | {a['rpc_s']:,.0f} | {b['rpc_s']:,.0f} | {b['paired_rpc_gain_pct']:+.1f}% | {b['paired_rpc_gain_range_pct'][0]:+.1f}% … {b['paired_rpc_gain_range_pct'][1]:+.1f}% |")
    rtt.append(f"| {label} | {a['p50_us']:.2f}/{a['p99_us']:.2f}/{a['p999_us']:.2f} | {b['p50_us']:.2f}/{b['p99_us']:.2f}/{b['p999_us']:.2f} | {b['paired_p50_reduction_pct']:+.1f}% | {b['paired_p999_reduction_pct']:+.1f}% | {a['duplex_payload_mib_s']:,.1f} | {b['duplex_payload_mib_s']:,.1f} |")
(out / 'throughput_table.md').write_text('\n'.join(throughput) + '\n')
(out / 'rtt_table.md').write_text('\n'.join(rtt) + '\n')
print('\n'.join(throughput)); print(); print('\n'.join(rtt))
