#!/usr/bin/env python3
"""Serial (batch 1, ping-pong) paired comparison: SHM busy polling vs coalesced UDS.
Reuses compare_random_batch.run_case so process pinning, warm-up, validation and
logging match the random-batch protocol. Usage:
  python3 compare_serial.py BINARY OUTPUT [--rounds 3] [--seconds 5] [--smoke] [--server-cpu 1] [--client-cpu 3] [--sizes ...]
"""
import argparse
import hashlib
import json
from pathlib import Path
import signal
import sys

BENCH = Path(__file__).resolve().parents[4] / "bench"
sys.path.insert(0, str(BENCH))
import compare_random_batch as common  # noqa: E402

MODES = ['shm-busy', 'socket']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary'); parser.add_argument('output')
    parser.add_argument('--rounds', type=int, default=3); parser.add_argument('--seconds', type=float, default=5)
    parser.add_argument('--smoke', action='store_true')
    parser.add_argument('--server-cpu', type=int, default=1); parser.add_argument('--client-cpu', type=int, default=3)
    parser.add_argument('--sizes', type=int, nargs='+', default=common.SIZES)
    args = parser.parse_args()
    if args.server_cpu == args.client_cpu or args.seconds <= 0 or args.rounds <= 0 or any(s not in common.SIZES for s in args.sizes):
        print('Invalid options', file=sys.stderr); return 2
    binary = Path(args.binary).resolve()
    if not binary.is_file():
        print('Binary not found', file=sys.stderr); return 2
    args.binary = str(binary); args.quiet_progress = True
    out = Path(args.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    if (out / 'samples.json').exists():
        print('Output already contains samples; choose a new directory', file=sys.stderr); return 2
    signal.signal(signal.SIGINT, common.stop_requested); signal.signal(signal.SIGTERM, common.stop_requested)
    rounds = 1 if args.smoke else args.rounds
    cases = [(size, 1, 1, 'serial') for size in args.sizes]
    samples = []; total = len(cases) * len(MODES) * rounds
    (out / 'binary.sha256').write_text(hashlib.sha256(binary.read_bytes()).hexdigest() + '  ' + str(binary) + '\n')
    for repeat in range(rounds):
        order = list(enumerate(cases))
        if repeat % 2:
            order.reverse()
        for index, (size, low, high, profile) in order:
            seed = 0x2468ACE1 + index * 4099 + repeat * 65537
            for position in range(len(MODES)):
                mode = MODES[(index + repeat + position) % len(MODES)]
                result = common.run_case(args, out, size, low, high, profile, mode, repeat + 1, position, seed)
                if result is None:
                    (out / 'status.json').write_text(json.dumps(dict(state='failed', completed=len(samples), total=total)) + '\n')
                    return 1
                samples.append(result)
                (out / 'samples.json').write_text(json.dumps(samples, indent=2) + '\n')
                (out / 'status.json').write_text(json.dumps(dict(state='running', completed=len(samples), total=total, latest=result['case'])) + '\n')
    (out / 'completed.json').write_text(json.dumps(dict(completed=True, smoke=args.smoke, records=len(samples),
        rounds=rounds, seconds=.3 if args.smoke else args.seconds, modes=MODES, sizes=args.sizes,
        server_cpu=args.server_cpu, client_cpu=args.client_cpu, distribution='serial_batch1',
        seed_reset_after_warmup=True, prefix_length=256, socket_coalesced=True)) + '\n')
    (out / 'status.json').write_text(json.dumps(dict(state='passed', completed=len(samples), total=total)) + '\n')
    return 0


if __name__ == '__main__':
    sys.exit(main())
