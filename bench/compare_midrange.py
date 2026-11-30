#!/usr/bin/env python3
"""Focused two-process POD comparison, optimized UDS versus SHM busy polling."""
import argparse
import json
from pathlib import Path
import signal
import sys
import hashlib
import statistics as st
import compare_random_batch as common

SIZES = list(range(512, 4097, 256))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('binary'); p.add_argument('output')
    p.add_argument('--rounds', type=int, default=5); p.add_argument('--seconds', type=float, default=5)
    p.add_argument('--smoke', action='store_true'); p.add_argument('--stride', type=int, default=64)
    p.add_argument('--server-cpu', type=int, default=1); p.add_argument('--client-cpu', type=int, default=3)
    args = p.parse_args()
    binary = Path(args.binary).resolve(); out = Path(args.output).resolve()
    if not binary.is_file() or args.rounds <= 0 or args.seconds <= 0 or args.stride <= 0 or args.server_cpu == args.client_cpu:
        return 2
    if (out / 'samples.json').exists():
        print('Choose a fresh output directory', file=sys.stderr); return 2
    out.mkdir(parents=True, exist_ok=True)
    signal.signal(signal.SIGINT, common.stop_requested); signal.signal(signal.SIGTERM, common.stop_requested)
    args.binary = str(binary); args.quiet_progress = True
    cases = [(size, 'burst', 1, 64) for size in SIZES] + [(size, 'serial', 1, 1) for size in [512, 2048, 4096]]
    rounds = 1 if args.smoke else args.rounds
    modes = ['socket', 'shm-busy']; samples = []; total = len(cases) * len(modes) * rounds
    config = dict(rounds=rounds,seconds=.3 if args.smoke else args.seconds,warmup=0 if args.smoke else 1,
        cpus=[args.server_cpu,args.client_cpu],stride=args.stride,quiet_progress=True,body_sizes=SIZES,
        distribution='uniform batches 1..64; serial control 1',binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest())
    (out / 'config.json').write_text(json.dumps(config, indent=2)+'\n')
    for repeat in range(rounds):
        order = list(enumerate(cases))
        if repeat % 2: order.reverse()
        for index, (size, profile, low, high) in order:
            seed = 0x23456789 + index * 4099 + repeat * 65537; group = []
            for position in range(2):
                mode = modes[(index + repeat + position) % 2]
                row = common.run_case(args, out, size, low, high, profile, mode, repeat+1, position+1, seed)
                if row is None:
                    (out / 'status.json').write_text(json.dumps(dict(state='failed',completed=len(samples),total=total))+'\n')
                    return 1
                samples.append(row); group.append(row)
                (out / 'samples.json').write_text(json.dumps(samples,indent=2)+'\n')
                (out / 'status.json').write_text(json.dumps(dict(state='running',completed=len(samples),total=total))+'\n')
            if len({(x['batch_stats']['prefix_count'],x['batch_stats']['prefix_hash']) for x in group}) != 1:
                (out / 'status.json').write_text(json.dumps(dict(state='failed',reason='random prefix mismatch'))+'\n'); return 1
    summaries=[]
    for size,profile,low,high in cases:
        selected=[x for x in samples if x['bytes']==size and x['profile']==profile]
        row=dict(bytes=size,profile=profile,batch_min=low,batch_max=high,rounds=rounds)
        pairs=[{x['mode']:x for x in selected if x['round']==r+1} for r in range(rounds)]
        for mode in modes:
            values=[x for x in selected if x['mode']==mode]
            row[mode]=dict(rpc_s=st.median(x['msg_s'] for x in values),
                rpc_range=[min(x['msg_s'] for x in values),max(x['msg_s'] for x in values)],
                duplex_payload_mib_s=st.median(x['msg_s']*size*2/1048576 for x in values),
                min_samples=min(x['samples'] for x in values),
                mean_batch=st.median((x['batch_stats']['messages']/x['batch_stats']['batches']) for x in values),
                **{key+'_us':st.median(x[key+'_ns']/1000 for x in values) for key in ['p50','p99','p999']})
        gains=[(x['shm-busy']['msg_s']/x['socket']['msg_s']-1)*100 for x in pairs]
        row['paired_rpc_gain_pct']=st.median(gains); row['paired_rpc_gain_range_pct']=[min(gains),max(gains)]
        for key in ['p50','p99','p999']:
            row['paired_'+key+'_reduction_pct']=st.median((1-x['shm-busy'][key+'_ns']/x['socket'][key+'_ns'])*100 for x in pairs)
        summaries.append(row)
    (out / 'summary.json').write_text(json.dumps(summaries,indent=2)+'\n')
    (out / 'status.json').write_text(json.dumps(dict(state='passed',completed=len(samples),total=total))+'\n')
    return 0


if __name__ == '__main__':
    sys.exit(main())
