#!/usr/bin/env python3
"""Compare TSX 8+3 and TSX-LRC 8+2+2 using the in-memory Ceph benchmark."""
import argparse
import csv
import itertools
import os
from pathlib import Path
import random
import shlex
import statistics
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
BENCH = Path(os.getenv('BUILD_DIR', ROOT / 'build')) / 'bin/ceph_erasure_code_benchmark_tsx'
PLUGINS = os.getenv('PLUGIN_DIR', '/usr/local/lib/ceph/erasure-code')
# G- changes its physical ID. The mapped experiment assigns P0 to L0 only.
DATA = tuple(f'D{i}' for i in range(8))
COMMON = DATA + ('G+', 'G-')
LAYOUT = {'tsx': DATA + ('G+', 'P0', 'G-'),
          'redis': COMMON + ('L0', 'L1'), 'inline': COMMON + ('L0', 'L1')}
LAYOUT['tsx-inline'] = LAYOUT['tsx']
SIZE = 8 * 2**21


def mapped_mask(mask):
    return tuple('L0' if x == 'P0' else x for x in mask)


def command(mode, minimum, cpu):
    args = ['taskset', '-c', str(cpu), str(BENCH), '--erasure-code-dir', PLUGINS]
    if mode in ('tsx', 'tsx-inline'):
        args += ['-p', 'tsx', '-P', 'k=8', '-P', 'm=3']
    else:
        args += ['-p', 'tsx_lrc', '-P', 'k=8', '-P', 'm=2', '-P', 'locality=4']
    if mode in ('tsx', 'redis'):
        args += ['-P', 'mode=fasttt-redis']
    args += ['-s', str(SIZE), '--decode-only-erased']
    if minimum:
        args.append('--use-minimum')
    return args


def cases(suite, redis=False):
    original, lrc = ('tsx', 'redis') if redis else ('tsx-inline', 'inline')
    # Each list is a block of measurements taken back-to-back. P0 and L
    # are different targets, grouped for scheduling only.
    if suite == 'mapped':
        # n=0 measures encoding. Each original erasure set has one LRC counterpart.
        for n in range(4):
            for mask in itertools.combinations(LAYOUT['tsx'], n):
                yield [(original, False, mask), (lrc, False, mapped_mask(mask))]
        return
    if suite == 'extended':
        for n in (2, 3):
            for mask in itertools.combinations(COMMON, n):
                yield [(mode, False, mask) for mode in (original, lrc)]
            for mask in itertools.combinations(COMMON, n - 1):
                yield [(original, False, mask + ('P0',)),
                       (lrc, False, mask + ('L0',)), (lrc, False, mask + ('L1',))]
            for mask in itertools.combinations(COMMON, n - 2):
                yield [(lrc, False, mask + ('L0', 'L1'))]
        return
    masks = [()] + [(x,) for x in COMMON]
    if suite in ('controls', 'tails'):
        masks += [('D0', 'D1'), ('D0', 'D4'), ('D0', 'G+'), ('D0', 'G-'),
                  ('G+', 'G-'), ('D0', 'D1', 'D2'), ('D0', 'D1', 'D4')]
    modes = [original, lrc]
    if redis and suite in ('controls', 'tails'):
        modes.append('inline')
    minimum = suite == 'controls'
    for mask in masks:
        yield [(mode, minimum and bool(mask), mask) for mode in modes]
    yield [(mode, minimum, (p,)) for mode in modes
           for p in (('P0',) if mode == original else ('L0', 'L1'))]


def main():
    parser = argparse.ArgumentParser(description=__doc__ + ' Inline tails and preallocated outputs by default.')
    parser.add_argument('suite', nargs='?', default='mapped',
                        choices=['mapped', 'single', 'extended', 'controls', 'tails'],
                        help='mapped: original 231 cases with P0 mapped to L0 (default). '
                             'single: all single losses and encode. extended: all pairs and triples. '
                             'controls: minimum selection. tails: same controls with all survivors.')
    parser.add_argument('--public', action='store_true',
                        help='include the public Ceph API and output allocation in timing')
    parser.add_argument('--redis', action='store_true',
                        help='use legacy Redis at 127.0.0.1:6379 with public timing')
    parser.add_argument('--rounds', type=int)
    parser.add_argument('--iterations', type=int)
    opts = parser.parse_args()
    mapped = opts.suite == 'mapped'
    preallocate = not (opts.public or opts.redis or opts.suite == 'controls')
    rounds = opts.rounds if opts.rounds is not None else (4 if opts.suite in ('extended', 'mapped') else 6)
    default_count = 64 if mapped else (40 if opts.suite == 'extended' else 128)
    count = opts.iterations if opts.iterations is not None else default_count
    if rounds < 2 or rounds % 2 or not 0 < count < 131072:
        parser.error('Use even rounds >= 2 and 1..131071 iterations')
    cpu = int(os.getenv('CPU', min(os.sched_getaffinity(0))))
    os.environ['OMP_NUM_THREADS'] = '1'
    base = Path(os.getenv('RESULT_DIR', ROOT / 'local_workspace/ec-tests'))
    base.mkdir(parents=True, exist_ok=True)
    suite = opts.suite + ('-redis' if opts.redis else '') + ('' if preallocate else '-public')
    out = Path(tempfile.mkdtemp(prefix='lrc-' + suite + '-', dir=base))
    print('Results', out, 'CPU', cpu, 'rounds', rounds, 'iterations', count, flush=True)
    blocks = list(cases(opts.suite, opts.redis))
    times = {key: [] for block in blocks for key in block}
    rows = {}
    if opts.redis and subprocess.check_output(['redis-cli', 'ping'], text=True).strip() != 'PONG':
        raise RuntimeError('Redis unavailable')
    with (out/'commands.log').open('w') as log:
        def run(cmd):
            print(shlex.join(cmd), file=log, flush=True)
            return subprocess.check_output(cmd, text=True)

        # Verify random data separately. Record actual helper lists in verbose logs.
        for mode, minimum in sorted({key[:2] for key in times}):
            for n in sorted({len(k[2]) for k in times if k[:2] == (mode, minimum)} - {0}):
                cmd = command(mode, minimum, cpu)
                data = run(cmd + ['-w', 'decode', '-E', 'exhaustive', '-e', str(n), '-i', '1',
                                  '--verify', '-v', '--input-pattern', 'random', '--input-seed', '1'])
                (out/f'check-{mode}-{int(minimum)}-{n}.log').write_text(data)
                found = set()
                for line in data.splitlines():
                    if not line.startswith('decode want='):
                        continue
                    fields = dict(x.split('=') for x in line.split()[1:])
                    mask = tuple(LAYOUT[mode][int(i)] for i in fields['want'].strip(',').split(','))
                    found.add(mask)
                    rows[mode, minimum, frozenset(mask)] = (fields['helpers'], fields['helper_bytes'])
                if found != set(itertools.combinations(LAYOUT[mode], n)):
                    raise RuntimeError('Incomplete verification')
                print('Verified', mode, 'minimum', minimum, 'erasures', n, len(found), flush=True)

        def measure(key, iterations):
            mode, minimum, mask = key
            cmd = command(mode, minimum, cpu) + ['-i', str(iterations), '-w', 'decode' if mask else 'encode']
            cmd.append('--verify' if preallocate else '--public')
            for shard in mask:
                cmd += ['--erased', str(LAYOUT[mode].index(shard))]
            seconds, kib = run(cmd).splitlines()[-1].split()
            if int(kib) != SIZE // 1024 * iterations or float(seconds) <= 0:
                raise RuntimeError('Invalid timing')
            return 1000 * float(seconds) / iterations

        # Prime each path once. Balance order across rounds, shuffle case order.
        paths = set()
        for key in times:
            path = key[:2] + (len(key[2]),)
            if path not in paths:
                measure(key, 8)
                paths.add(path)
        rng = random.Random(20261224)
        with (out/'times.csv').open('w') as f:
            writer = csv.writer(f)
            writer.writerow(['round', 'position', 'mode', 'minimum', 'mask', 'cpu', 'iterations', 'ms'])
            for r in range(rounds):
                rng.shuffle(blocks)
                for block in blocks:
                    for pos, key in enumerate(block if r % 2 == 0 else reversed(block)):
                        ms = measure(key, count)
                        times[key].append(ms)
                        writer.writerow([r+1, pos+1, key[0], int(key[1]), ' '.join(key[2]) or 'encode',
                                         cpu, count, ms])
                    f.flush()
                print('Finished round', r+1, flush=True)
    write_results(out, times, rows, mapped, opts.redis)


def write_results(out, times, rows, mapped, redis):
    with (out/'summary.csv').open('w') as f:
        writer = csv.writer(f)
        writer.writerow(['mode', 'minimum', 'mask', 'input_ids', 'input_bytes', 'median_ms', 'min_ms', 'max_ms'])
        for key, sample in times.items():
            mode, minimum, mask = key
            inputs = rows[mode, minimum, frozenset(mask)] if mask else ('', '')
            writer.writerow([mode, int(minimum), ' '.join(mask) or 'encode', *inputs,
                             statistics.median(sample), min(sample), max(sample)])

    # Keep the original mask and the actual LRC target visible on every row.
    with (out/'paired.csv').open('w') as f:
        writer = csv.writer(f)
        peer = 'redis' if redis else 'inline'
        writer.writerow(['mask', 'minimum', 'group', 'tsx_ms', f'lrc_{peer}_ms',
                         'time_saved_pct', 'speedup', 'faster_rounds', 'rounds', 'lrc_mask',
                         'tsx_erased_ids', 'lrc_erased_ids'])
        for (mode, minimum, mask), tsx in times.items():
            if mode not in ('tsx', 'tsx-inline'):
                continue
            target = mapped_mask(mask) if mapped else mask
            lrc = times.get((peer, minimum, target))
            if not lrc:
                continue
            data = [int(x[1:]) for x in mask if x in DATA]
            group = 'encode' if not mask else 'global parity'
            if data:
                group = 'data' if len(data) == len(mask) else 'data and global parity'
                if len(data) > 1:
                    group += ' same group' if data[0]//4 == data[-1]//4 else ' split groups'
            if 'P0' in mask:
                group = 'P0 to L0' + (' with data' if data else ' parity only')
            a, b = statistics.median(tsx), statistics.median(lrc)
            wins = sum(y < x for x, y in zip(tsx, lrc))
            writer.writerow([' '.join(mask) or 'encode', int(minimum), group, a, b, 100*(1-b/a),
                             a/b, wins, len(tsx), ' '.join(target) or 'encode',
                             ' '.join(str(LAYOUT[mode].index(x)) for x in mask),
                             ' '.join(str(LAYOUT[peer].index(x)) for x in target)])


if __name__ == '__main__':
    main()
