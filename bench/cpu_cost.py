#!/usr/bin/env python3
"""CPU cost per side for a few representative configs; same flags as run_case.
Uses os.wait4 rusage (user+sys) of the measured child and wall time of the measurement."""
import json, os, signal, subprocess, sys, tempfile, time
from pathlib import Path
binary = str(Path(sys.argv[1]).resolve()); out = Path(sys.argv[2]); out.mkdir(parents=True, exist_ok=True)
CONFIGS = [(16, 1, 1), (1024, 1, 1), (65536, 1, 1), (1024, 64, 1), (1048576, 1, 1)]
SECONDS = 5; rows = []
def records(path): return [json.loads(l) for l in path.read_text().splitlines(keepends=True) if l.startswith('{') and l.endswith('\n')]
def launch(role, path, mode, size, batch, low, log):
    flags = ['--transport', 'socket' if mode == 'socket' else 'shm', '--busy-poll', int(mode == 'shm-busy'),
             '--bytes', size, '--batch', batch, '--batch-min', low, '--seed', '777', '--single-type', '1', '--quiet-progress', '1']
    cmd = ['taskset', '-c', '1' if role == 'server' else '3', binary, role, path] + list(map(str, flags)) + (['--warmup', '1', '--seconds', str(SECONDS)] if role == 'client' else [])
    (out / f'{size}B-{low}-{batch}-{mode}-{role}.command.json').write_text(json.dumps(cmd) + '\n')
    return subprocess.Popen(cmd, stdout=log, stderr=subprocess.DEVNULL)
for size, batch, low in CONFIGS:
    for mode in ['shm-busy', 'socket']:
        d = tempfile.mkdtemp(prefix='shm-cpu-'); path = str(Path(d) / 'ipc.sock'); tag = f'{size}B-{low}-{batch}-{mode}'
        with (out / f'{tag}-server.jsonl').open('w') as slog, (out / f'{tag}-client.jsonl').open('w') as clog:
            t_srv = time.monotonic(); server = launch('server', path, mode, size, batch, low, slog)
            deadline = time.monotonic() + 8
            while not any(x['role'] == 'ready' for x in records(out / f'{tag}-server.jsonl')):
                assert server.poll() is None and time.monotonic() < deadline; time.sleep(.02)
            client = launch('client', path, mode, size, batch, low, clog); t0 = time.monotonic()
            _, status, ru_c = os.wait4(client.pid, 0); wall = time.monotonic() - t0
            assert os.WEXITSTATUS(status) == 0, tag
            metric = [x for x in records(out / f'{tag}-client.jsonl') if x['role'] == 'result'][0]
            server.send_signal(signal.SIGTERM); _, sstatus, ru_s = os.wait4(server.pid, 0); srv_wall = time.monotonic() - t_srv; server_cpu = ru_s.ru_utime + ru_s.ru_stime
            assert os.WEXITSTATUS(sstatus) == 0
        rows.append(dict(case=tag, mode=mode, bytes=size, batch_min=low, batch_max=batch, seconds=metric['seconds'], rpc_s=metric['msg_s'],
                         client_cpu_s=ru_c.ru_utime + ru_c.ru_stime, server_cpu_s=server_cpu,
                         client_cores=(ru_c.ru_utime + ru_c.ru_stime) / (metric['seconds'] + 1), server_cores=server_cpu / srv_wall, total_cores=((ru_c.ru_utime + ru_c.ru_stime) / (metric['seconds'] + 1)) + server_cpu / srv_wall,
                         cpu_us_per_rpc=((ru_c.ru_utime + ru_c.ru_stime) / (metric['seconds'] + 1) + server_cpu / srv_wall) * 1e6 / metric['msg_s']))
        (Path(path).unlink() if Path(path).exists() else None); os.rmdir(d); print(rows[-1])
(out / 'cpu_cost.json').write_text(json.dumps(rows, indent=2) + '\n')
md = ['| 配置 | 模式 | RPC/s | 服务端 CPU 核 | 客户端 CPU 核 | 合计 CPU 核 | µs CPU / RPC |', '|---|---|---:|---:|---:|---:|---:|']
for r in rows: md.append(f"| {r['bytes']}B batch{r['batch_min']}–{r['batch_max']} | {r['mode']} | {r['rpc_s']:,.0f} | {r['server_cores']:.2f} | {r['client_cores']:.2f} | {r['total_cores']:.2f} | {r['cpu_us_per_rpc']:.2f} |")
(out / 'cpu_cost_table.md').write_text('\n'.join(md) + '\n'); print('\n'.join(md))
