#!/usr/bin/env python3
"""Matched POD workload; cross legacy busy API and current hybrid API endpoints."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import signal
import statistics
import subprocess
import tarfile
import tempfile
import time


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('output',type=Path)
    ap.add_argument('--rounds',type=int,default=5)
    ap.add_argument('--seconds',type=float,default=5)
    ap.add_argument('--batch-max',type=int,default=128,help='Uniform batch 1..N; N=1 fixes batch to 1')
    ap.add_argument('--fixed-batches',help='Comma-separated fixed batch sizes, e.g. 2,4,8')
    ap.add_argument('--include-random',action='store_true',help='Append random 1..batch-max to fixed-batches')
    ap.add_argument('--busy-only',action='store_true')
    ap.add_argument('--full-pairs-only',action='store_true')
    ap.add_argument('--protobuf',action='store_true',help='Use a real 1024-byte serialized Protobuf Rpc')
    ap.add_argument('--diagnostic',action='store_true',help='Instrument snapshot copy only; results are diagnostic')
    ap.add_argument('--legacy-ref',default='157269e')
    ap.add_argument('--server-cpu',type=int,default=9)
    ap.add_argument('--client-cpu',type=int,default=13)
    args=ap.parse_args()
    workloads=[(int(b),int(b)) for b in args.fixed_batches.split(',')] if args.fixed_batches else [(1,args.batch_max)]
    if args.fixed_batches and args.include_random:workloads.append((1,args.batch_max))
    if any(not 1<=lo<=hi<=256 for lo,hi in workloads):return 2
    out=args.output.resolve();repo=Path(__file__).resolve().parents[1]
    if out.exists() or args.rounds<1 or args.seconds<=0 or args.server_cpu==args.client_cpu or not 1<=args.batch_max<=256:return 2
    out.mkdir(parents=True)
    source=out/'source_snapshot';source.mkdir()
    archived=subprocess.check_output(['git','archive',args.legacy_ref,'include'],cwd=repo)
    with tarfile.open(fileobj=io.BytesIO(archived)) as archive:archive.extractall(source/'legacy')
    # Public error enum only: appended async codes let the shared driver compile.
    (source/'legacy/include/shm_ipc/error.hpp').write_bytes((repo/'include/shm_ipc/error.hpp').read_bytes())
    for directory in ['bench','src','include']:
        if directory=='include':
            subprocess.run(['cp','-r',str(repo/directory),str(source/directory)],check=True)
        else:
            (source/directory).mkdir()
    for file in ['bench/bench_async_echo.cpp','bench/controlled_legacy.hpp','bench/bench_controlled_legacy_server.cpp',
                 'bench/controlled_message.hpp','bench/random_batch.hpp','bench/instrument_controlled.py','bench/compare_controlled_api.py','src/async_echo_server.cpp','src/async_echo_message.hpp']:
        (source/file).write_bytes((repo/file).read_bytes())
    if args.protobuf:
        (source/'proto').mkdir()
        (source/'proto/chain_bench.proto').write_bytes((repo/'proto/chain_bench.proto').read_bytes())
        server=source/'src/async_echo_server.cpp'
        text=server.read_text().replace('\"async_echo_message.hpp\"','\"../bench/controlled_message.hpp\"').replace('AsyncEchoMessage','BenchmarkMessage').replace('shm::pod_message_codec<BenchmarkMessage>{}','BenchmarkCodec{}').replace('peer.try_send_message(decoded)','peer.try_send_message(BenchmarkCodec{}, decoded)')
        server.write_text(text)
    if args.diagnostic:
        import instrument_controlled
        instrument_controlled.apply(source)
    build=out/'build';build.mkdir()
    base=['c++','-std=c++17','-O3','-DNDEBUG','-pthread','-Wall','-Wextra','-pedantic']
    commands={}
    proto_flags=[]
    proto_link=[]
    if args.protobuf:
        protobuf_root=repo/'3rd/protobuf'
        protoc=protobuf_root/'bin/protoc'
        subprocess.run([str(protoc),'--cpp_out='+str(build),'--proto_path='+str(source/'proto'),str(source/'proto/chain_bench.proto')],check=True)
        proto_flags=['-DSHM_BENCH_PROTOBUF',f'-I{build}',f'-I{protobuf_root}/include']
        proto_link=[str(build/'chain_bench.pb.cc'),str(protobuf_root/'lib64/libprotobuf.a') ]
    for api in ['legacy','asio']:
        includes=([f'-I{source}/legacy/include'] if api=='legacy' else [])+[f'-I{source}/include']
        for role in ['server','client']:
            path='bench/bench_async_echo.cpp' if role=='client' else ('bench/bench_controlled_legacy_server.cpp' if api=='legacy' else 'src/async_echo_server.cpp')
            defines=['-DSHM_BENCH_CONTROLLED_LEGACY'] if api=='legacy' and role=='client' else (['-DSHM_ECHO_DECODE_REPLY'] if api=='asio' and role=='server' else [])
            cmd=base+includes+defines+proto_flags+[str(source/path)]+proto_link+['-o',str(build/f'{api}_{role}')]
            commands[f'{api}_{role}']=cmd
            subprocess.run(cmd,check=True)
    config=dict(legacy_commit=subprocess.check_output(['git','rev-parse',args.legacy_ref],cwd=repo,text=True).strip(),
                asio_commit=subprocess.check_output(['git','rev-parse','HEAD'],cwd=repo,text=True).strip(),
                rounds=args.rounds,seconds=args.seconds,warmup=1,cpus=[args.server_cpu,args.client_cpu],
                frame_bytes=1032 if args.protobuf else 1036,serialized_bytes=1024 if args.protobuf else 1028,application_payload_bytes=1012 if args.protobuf else 1016,
                codec='protobuf' if args.protobuf else 'POD',reply='decode+encode, reused object, shared codec',
                batch=f'uniform random 1..{args.batch_max}; same paired seed; first 256 hash checked',
                batch_min=1,batch_max=args.batch_max,workloads=workloads,diagnostic=args.diagnostic,
                rtt='same driver: hash sampling stride 64, timestamp and payload checks, histogram',
                flags=base,build_commands=commands,
                binary_sha256={p.name:hashlib.sha256(p.read_bytes()).hexdigest() for p in build.iterdir() if p.name in commands},
                legacy_adaptation='Only benchmark codec/driver adapter and appended public error enum; legacy transport/event loop unchanged. any holds stable POD pointer, no per-message allocation.',
                intrinsic_differences='Transport scheduling, codec dispatch/type erasure, ring send/receive and notification paths are implementation differences under test. Startup/handshake excluded from timing. Exceptions enabled in both builds.')
    if args.protobuf:
        config['protobuf']=dict(version=subprocess.check_output([str(protoc),'--version'],text=True).strip(),
            library=str(protobuf_root/'lib64/libprotobuf.a'),library_sha256=hashlib.sha256((protobuf_root/'lib64/libprotobuf.a').read_bytes()).hexdigest(),
            schema='chain_bench_pb.Rpc: optional fixed64 sequence + bytes payload (1012B)',
            server_adaptation='Snapshot source only: shared BenchmarkCodec and BenchmarkMessage replace POD codec/type; server scheduling unchanged')
    (out/'config.json').write_text(json.dumps(config,indent=2)+'\n')
    rows=[]
    pairs=[('legacy','legacy'),('asio','asio')]
    if not args.full_pairs_only:pairs += [('asio','legacy'),('legacy','asio')]
    cases=[(lo,hi,mode,client,server) for lo,hi in workloads for mode in (['busy'] if args.busy_only else ['busy','eventfd']) for client,server in pairs]
    raw=out/'raw';raw.mkdir()
    for r in range(1,args.rounds+1):
        order=cases[r%len(cases):]+cases[:r%len(cases)]
        for lo,hi,mode,client,server in order:
            name=f'r{r}-batch{lo}-{hi}-{mode}-{client}-client-{server}-server'
            with tempfile.TemporaryDirectory(prefix='shm-controlled-') as directory:
                socket=str(Path(directory)/'ipc.sock')
                sc=['taskset','-c',str(args.server_cpu),str(build/f'{server}_server'),socket,str(int(mode=='busy'))]
                cc=['taskset','-c',str(args.client_cpu),str(build/f'{client}_client'),socket,str(int(mode=='busy')),str(hi),str(args.seconds),str(0x23456789+r*65537),str(lo)]
                (raw/f'{name}.commands.json').write_text(json.dumps(dict(server=sc,client=cc),indent=2)+'\n')
                with (raw/f'{name}.server.log').open('w') as log,(raw/f'{name}.server.stderr').open('w') as err:
                    process=subprocess.Popen(sc,stdout=log,stderr=err)
                    try:
                        deadline=time.monotonic()+10
                        while process.poll() is None and time.monotonic()<deadline:
                            if 'listening on' in (raw/f'{name}.server.log').read_text():break
                            time.sleep(.02)
                        else:raise RuntimeError('server not ready: '+name)
                        result=subprocess.run(cc,capture_output=True,text=True,timeout=args.seconds+20)
                        (raw/f'{name}.client.log').write_text(result.stdout)
                        (raw/f'{name}.client.stderr').write_text(result.stderr)
                        if result.returncode:raise RuntimeError('client failed: '+name)
                        row=json.loads(result.stdout)
                    finally:
                        if process.poll() is None:process.send_signal(signal.SIGTERM)
                        try:process.wait(timeout=5)
                        except subprocess.TimeoutExpired:process.kill();process.wait()
                    if process.returncode:raise RuntimeError('server failed: '+name)
                row.update(round=r,mode=mode,client=client,server=server,batch_min=lo,batch_max=hi)
                if row['prefix_count']!=256 or row['samples']==0:raise RuntimeError('invalid samples')
                rows.append(row)
                (out/'samples.json').write_text(json.dumps(rows,indent=2)+'\n')
                print(name,round(row['rpc_s']),row['p50_ns']/1000,row['p99_ns']/1000,flush=True)
        for lo,hi in workloads:
            if len({x['prefix_hash'] for x in rows if x['round']==r and (x['batch_min'],x['batch_max'])==(lo,hi)})!=1:raise RuntimeError('batch mismatch')
    summary={}
    for lo,hi,mode,client,server in cases:
        selected=[x for x in rows if (x['batch_min'],x['batch_max'],x['mode'],x['client'],x['server'])==(lo,hi,mode,client,server)]
        summary[f'batch{lo}-{hi}-{mode}-{client}-client-{server}-server']=dict(rpc_s=statistics.median(x['rpc_s'] for x in selected),
            rpc_range=[min(x['rpc_s'] for x in selected),max(x['rpc_s'] for x in selected)],
            p50_us=statistics.median(x['p50_ns']/1000 for x in selected),p99_us=statistics.median(x['p99_ns']/1000 for x in selected))
    (out/'summary.json').write_text(json.dumps(summary,indent=2)+'\n')
    (out/'status.json').write_text(json.dumps(dict(state='passed',runs=len(rows)))+'\n')
    return 0

if __name__=='__main__':raise SystemExit(main())
