#!/usr/bin/env python3
"""Compare legacy SHM and native completion APIs using two processes."""
import argparse
import hashlib
import json
from pathlib import Path
import signal
import statistics
import subprocess
import sys
import tempfile
import time

import compare_random_batch as common


def native(args, out, mode, repeat, seed):
    directory = Path(tempfile.mkdtemp(prefix='shm-async-ab-'))
    socket = directory/'ipc.sock'
    label = f'r{repeat}-{mode}'
    busy = int(mode.endswith('busy'))
    build=args.previous_build if mode.startswith('previous') else args.build
    server_binary='bench_decoded_server' if mode.startswith('decoded') else 'bench_async_server'
    commands = {
        'server': ['taskset','-c',str(args.server_cpu),str(build/server_binary),str(socket),str(busy)],
        'client': ['taskset','-c',str(args.client_cpu),str(build/'bench_async_echo'),str(socket),str(busy),'128',str(args.seconds),str(seed)]}
    handles = []
    children = {}

    def launch(role):
        log = (out/f'{label}-{role}.log').open('w')
        error = (out/f'{label}-{role}.stderr').open('w')
        handles.extend([log,error])
        (out/f'{label}-{role}.command.json').write_text(json.dumps(commands[role])+'\n')
        children[role] = subprocess.Popen(commands[role],stdout=log,stderr=error)

    launch('server')
    ready = False
    deadline = time.monotonic()+8
    while children['server'].poll() is None and not common.interrupted and time.monotonic()<deadline:
        if 'listening on ' in (out/f'{label}-server.log').read_text(): ready=True;break
        time.sleep(.02)
    valid = False
    if ready:
        launch('client')
        valid = common.wait_child(children['client'],time.monotonic()+args.seconds+20)
    if children['server'].poll() is None:
        children['server'].send_signal(signal.SIGTERM)
    valid = common.wait_child(children['server'],time.monotonic()+5) and valid
    for child in children.values():
        if child.poll() is None: child.kill();child.wait()
    for handle in handles: handle.close()
    if socket.exists(): socket.unlink()
    directory.rmdir()
    if not valid: return None
    rows = common.records(out/f'{label}-client.log')
    if len(rows)!=1 or not rows[0]['samples'] or rows[0]['prefix_count']!=256: return None
    return dict(rows[0],mode=mode,round=repeat)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build',type=Path);parser.add_argument('output',type=Path)
    parser.add_argument('--rounds',type=int,default=3);parser.add_argument('--seconds',type=float,default=5)
    parser.add_argument('--server-cpu',type=int,default=1);parser.add_argument('--client-cpu',type=int,default=3)
    parser.add_argument('--previous-build',type=Path)
    parser.add_argument('--legacy-binary',type=Path,help='Use an independently built legacy/busy branch binary')
    parser.add_argument('--decoded-reply',action='store_true',help='Also compare POD decode-then-encode replies')
    args=parser.parse_args();args.build=args.build.resolve();out=args.output
    if args.previous_build:args.previous_build=args.previous_build.resolve()
    legacy=args.legacy_binary.resolve() if args.legacy_binary else args.build/'bench_acceptance'
    binaries=['bench_async_server','bench_async_echo']
    if args.decoded_reply:binaries.append('bench_decoded_server')
    if (out.exists() or args.rounds<1 or args.seconds<=0 or args.server_cpu==args.client_cpu
        or not legacy.is_file() or any(not (args.build/b).is_file() for b in binaries)
        or (args.previous_build and any(not (args.previous_build/b).is_file() for b in ['bench_async_server','bench_async_echo']))): return 2
    out.mkdir(parents=True)
    signal.signal(signal.SIGINT,common.stop_requested);signal.signal(signal.SIGTERM,common.stop_requested)
    config=dict(bytes=1024,batch_min=1,batch_max=128,rounds=args.rounds,seconds=args.seconds,warmup=1,
                cpus=[args.server_cpu,args.client_cpu],stride=64,
                binaries={b:hashlib.sha256((args.build/b).read_bytes()).hexdigest() for b in binaries},
                framing='legacy: POD+4B tag; native: POD+4B tag+8B message header',
                send_path='legacy SendCmd / native try_send_message; native falls back to async_send on backpressure',
                receive_path='hybrid: persistent callback, contiguous snapshot drain, batched read commit, no message completion')
    config['binaries']['bench_acceptance']=hashlib.sha256(legacy.read_bytes()).hexdigest()
    config['legacy_binary']=str(legacy)
    if args.previous_build:
        config['previous_binaries']={b:hashlib.sha256((args.previous_build/b).read_bytes()).hexdigest() for b in ['bench_async_server','bench_async_echo']}
    (out/'config.json').write_text(json.dumps(config,indent=2)+'\n')
    modes=['legacy-shm-eventfd','hybrid-shm-eventfd','legacy-shm-busy','hybrid-shm-busy']
    if args.previous_build:modes+=['previous-shm-eventfd','previous-shm-busy']
    if args.decoded_reply:modes+=['decoded-shm-eventfd','decoded-shm-busy']
    samples=[]
    args.binary=str(legacy);args.smoke=False;args.quiet_progress=True;args.stride=64
    for repeat in range(1,args.rounds+1):
        seed=0x23456789+repeat*65537
        order=modes[repeat%len(modes):]+modes[:repeat%len(modes)]
        group=[]
        for mode in order:
            if common.interrupted:return 1
            if not mode.startswith('legacy'):row=native(args,out,mode,repeat,seed)
            else:
                old=common.run_case(args,out,1024,1,128,'burst','shm-busy' if mode.endswith('busy') else 'shm-eventfd',repeat,0,seed)
                row=None if old is None else dict(old,rpc_s=old['msg_s'],mode=mode,
                    prefix_count=old['batch_stats']['prefix_count'],prefix_hash=old['batch_stats']['prefix_hash'])
            if row is None:
                (out/'status.json').write_text(json.dumps(dict(state='failed',mode=mode,round=repeat))+'\n');return 1
            samples.append(row);group.append(row)
            (out/'samples.json').write_text(json.dumps(samples,indent=2)+'\n')
            print(mode,repeat,round(row['rpc_s']),row['p50_ns']/1000,flush=True)
        if len({(x['prefix_count'],x['prefix_hash']) for x in group})!=1:return 1
    summary={}
    for mode in modes:
        selected=[x for x in samples if x['mode']==mode]
        summary[mode]=dict(rpc_s=statistics.median(x['rpc_s'] for x in selected),
            rpc_range=[min(x['rpc_s'] for x in selected),max(x['rpc_s'] for x in selected)],
            p50_us=statistics.median(x['p50_ns']/1000 for x in selected),
            p99_us=statistics.median(x['p99_ns']/1000 for x in selected))
    (out/'summary.json').write_text(json.dumps(summary,indent=2)+'\n')
    (out/'status.json').write_text(json.dumps(dict(state='passed',runs=len(samples)))+'\n')
    return 0


if __name__=='__main__':sys.exit(main())
