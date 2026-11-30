#!/usr/bin/env python3
"""Sweep fixed in-flight batches for 1KiB RPCs and measure main-thread CPU."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import statistics
import subprocess
import tempfile
import time

import compare_random_batch as common


def cpu_snapshot(process):
    path = Path(f'/proc/{process.pid}/task/{process.pid}')
    if not (path / 'stat').exists():
        return None
    fields = (path / 'stat').read_text().rsplit(')', 1)[1].split()
    return dict(time=time.monotonic(), user=int(fields[11]), system=int(fields[12]),
                threads=len(list(path.parent.iterdir())))


def run(binary, out, batch, mode, repeat, cpus, seconds, batch_min=0, seed=1):
    directory = Path(tempfile.mkdtemp(prefix='shm-1k-cpu-'))
    label = f'b{batch}-r{repeat}-{mode}'
    processes, handles = {}, []
    flags = ['--bytes', '1024', '--batch', str(batch), '--single-type', '1',
             '--quiet-progress', '1', '--stride', '64', '--transport',
             'socket' if mode == 'uds' else 'shm', '--busy-poll', str(int(mode == 'shm-busy'))]
    if batch_min:
        flags += ['--batch-min', str(batch_min), '--seed', str(seed)]

    def launch(role, cpu):
        log = (out / f'{label}-{role}.jsonl').open('w')
        err = (out / f'{label}-{role}.stderr').open('w')
        handles.extend([log, err])
        command = ['taskset', '-c', str(cpu), binary, role, str(directory / 'ipc.sock')]
        command += flags + ['--warmup', '1', '--seconds', str(seconds)]
        (out / f'{label}-{role}.command.json').write_text(json.dumps(command) + '\n')
        processes[role] = subprocess.Popen(command, stdout=log, stderr=err)

    launch('server', cpus[0])
    deadline = time.monotonic() + 8
    ready = False
    while processes['server'].poll() is None and time.monotonic() < deadline and not common.interrupted:
        if any(x['role'] == 'ready' for x in common.records(out / f'{label}-server.jsonl')):
            ready = True
            break
        time.sleep(.02)
    valid, snapshots = False, {}
    if ready:
        launch('client', cpus[1])
        # Wait for actual connection, then sample inside the measured phase.
        deadline = time.monotonic() + 8
        connected = False
        while processes['client'].poll() is None and time.monotonic() < deadline and not common.interrupted:
            if any(x['role'] == 'client_connected' for x in common.records(out / f'{label}-client.jsonl')):
                connected = True
                break
            time.sleep(.02)
        if connected:
            time.sleep(1.2)
            before = {role: cpu_snapshot(proc) for role, proc in processes.items()}
            time.sleep(seconds - .5)
            after = {role: cpu_snapshot(proc) for role, proc in processes.items()}
            ticks = os.sysconf('SC_CLK_TCK')
            for role in processes:
                a, b = before[role], after[role]
                if a is not None and b is not None:
                    elapsed = b['time'] - a['time']
                    snapshots[role] = dict(user_pct=(b['user']-a['user'])/ticks/elapsed*100,
                        system_pct=(b['system']-a['system'])/ticks/elapsed*100,
                        total_pct=(b['user']+b['system']-a['user']-a['system'])/ticks/elapsed*100,
                        window_s=elapsed, threads_start=a['threads'], threads_end=b['threads'])
            valid = common.wait_child(processes['client'], time.monotonic()+seconds+10)
        if processes['server'].poll() is None:
            processes['server'].send_signal(signal.SIGTERM)
        valid = common.wait_child(processes['server'], time.monotonic()+5) and valid
    for proc in processes.values():
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    for handle in handles:
        handle.close()
    socket = directory / 'ipc.sock'
    if socket.exists():
        socket.unlink()
    directory.rmdir()
    if not valid or len(snapshots) != 2:
        return None
    client = common.records(out / f'{label}-client.jsonl')
    server = common.records(out / f'{label}-server.jsonl')
    metrics = [x for x in client if x['role'] == 'result']
    cf, sf = client[-1], server[-1]
    if (len(metrics) != 1 or metrics[0]['errors'] or not metrics[0]['samples']
        or cf['role'] != 'client_final' or not cf['completed'] or cf['failed']
        or cf['base_fds'] != cf['final_fds'] or cf['ring_maps'] != 0
        or sf['role'] != 'server_final' or sf['opened'] != sf['closed']
        or sf['base_fds'] != sf['final_fds'] or sf['ring_maps'] != 0
        or any(x.get('send_failures', 0) for x in server)):
        return None
    row = dict(metrics[0], mode=mode, round=repeat, cpu=snapshots)
    if batch_min:
        stats = [x for x in client if x['role'] == 'batch_stats']
        if len(stats) != 1:
            return None
        stats = stats[0]
        counts = stats['counts']
        if (sum(counts) != stats['batches']
            or sum(i*n for i,n in enumerate(counts)) != stats['messages']
            or stats['messages'] != row['messages'] or stats['prefix_count'] != 256
            or any(n for i,n in enumerate(counts) if i < batch_min or i > batch)):
            return None
        row.update(batch_min=batch_min, seed=seed, batch_stats=stats)
    print(label, round(row['msg_s']), {r: round(c['total_pct'], 1) for r,c in snapshots.items()}, flush=True)
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary'); parser.add_argument('output')
    parser.add_argument('--rounds', type=int, default=3)
    parser.add_argument('--seconds', type=float, default=5)
    parser.add_argument('--batches', nargs='+', type=int, default=[1, 16, 64, 128, 256])
    parser.add_argument('--batch-min', type=int, default=0)
    parser.add_argument('--seed', type=int, default=0x23456789)
    parser.add_argument('--server-cpu', type=int, default=1)
    parser.add_argument('--client-cpu', type=int, default=3)
    args = parser.parse_args()
    binary = Path(args.binary).resolve(); out = Path(args.output)
    if (not binary.is_file() or out.exists() or args.rounds < 1 or args.seconds < 2
        or args.server_cpu == args.client_cpu or args.batch_min < 0
        or any(b < max(1,args.batch_min) or b > 4096 for b in args.batches)):
        return 2
    out.mkdir(parents=True)
    signal.signal(signal.SIGINT, common.stop_requested)
    signal.signal(signal.SIGTERM, common.stop_requested)
    config = dict(vars(args), binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
                  warmup=1, bytes=1024, stride=64, cpu_method='main TID utime+stime / elapsed / CLK_TCK')
    (out/'config.json').write_text(json.dumps(config,indent=2)+'\n')
    samples = []
    for repeat in range(1,args.rounds+1):
        batches = args.batches if repeat % 2 else list(reversed(args.batches))
        for index,batch in enumerate(batches):
            modes = ['uds','shm-busy'] if (index+repeat)%2 else ['shm-busy','uds']
            pair = []
            for mode in modes:
                if common.interrupted:
                    return 1
                row = run(str(binary),out,batch,mode,repeat,[args.server_cpu,args.client_cpu],args.seconds,
                          args.batch_min,args.seed+repeat*65537+batch*4099)
                if row is None:
                    (out/'status.json').write_text(json.dumps(dict(state='failed',batch=batch,mode=mode))+'\n')
                    return 1
                samples.append(row)
                pair.append(row)
                (out/'samples.json').write_text(json.dumps(samples,indent=2)+'\n')
            if args.batch_min and len({x['batch_stats']['prefix_hash'] for x in pair}) != 1:
                (out/'status.json').write_text(json.dumps(dict(state='failed',reason='random prefix mismatch'))+'\n')
                return 1
    summary = []
    for batch in args.batches:
        row = dict(batch=batch)
        for mode in ['uds','shm-busy']:
            values = [x for x in samples if x['batch']==batch and x['mode']==mode]
            row[mode] = dict(rpc_s=statistics.median(x['msg_s'] for x in values),
                rpc_range=[min(x['msg_s'] for x in values),max(x['msg_s'] for x in values)],
                p50_us=statistics.median(x['p50_ns']/1000 for x in values),
                p99_us=statistics.median(x['p99_ns']/1000 for x in values),
                p999_us=statistics.median(x['p999_ns']/1000 for x in values),
                cpu={role:{key:statistics.median(x['cpu'][role][key] for x in values)
                     for key in ['total_pct','user_pct','system_pct']} for role in ['server','client']})
            if args.batch_min:
                row[mode]['mean_batch'] = statistics.median(x['batch_stats']['messages']/x['batch_stats']['batches'] for x in values)
        pairs = [{x['mode']:x for x in samples if x['batch']==batch and x['round']==r} for r in range(1,args.rounds+1)]
        row['paired_rpc_gain_pct'] = statistics.median((p['shm-busy']['msg_s']/p['uds']['msg_s']-1)*100 for p in pairs)
        for key in ['p50','p99','p999']:
            row['paired_'+key+'_reduction_pct'] = statistics.median((1-p['shm-busy'][key+'_ns']/p['uds'][key+'_ns'])*100 for p in pairs)
        summary.append(row)
    (out/'summary.json').write_text(json.dumps(summary,indent=2)+'\n')
    (out/'status.json').write_text(json.dumps(dict(state='passed',runs=len(samples)))+'\n')
    return 0


if __name__ == '__main__':
    import sys
    sys.exit(main())
