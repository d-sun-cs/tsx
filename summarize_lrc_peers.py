#!/usr/bin/env python3
"""Summarize BenchLrcPeers CSV. Pair by lost data IDs, never by parity IDs."""
import csv
import sys
from collections import defaultdict
from pathlib import Path
from statistics import mean, median


def can_repair(codec, mask):
    """Independent check against the layers actually available to each plugin."""
    if codec == 'fasttt':
        # Each local group supplies one relation, the two Gs are outside.
        missing = sum(max(0, (mask & group).bit_count() - 1)
                      for group in (0x40f, 0x8f0))
        return missing + (mask & 0x300).bit_count() <= 2
    if codec.startswith('rs'):
        return mask.bit_count() <= int(codec[2])
    # Exhaust each local repair, then D/G via the two global equations.
    # If RS is still blocked, no layer can produce another complete shard.
    groups = (0x50f, 0xaf0) if codec.startswith('regular') else (0x40f, 0x8f0)
    for group in groups:
        if (mask & group).bit_count() == 1:
            mask &= ~group
    return (mask & 0x3ff).bit_count() <= 2


def main(path):
    checked = defaultdict(dict)
    times = defaultdict(dict)
    with path.open() as f:
        for row in csv.DictReader(f):
            name, mask = row['codec'], int(row['mask'])
            key = name, mask
            if row['kind'] == 'check':
                ok = int(row['calls']) > 0
                if mask in checked[name] or ok != can_repair(name, mask):
                    raise ValueError(f'Unexpected coverage {key}')
                checked[name][mask] = ok
            else:
                idx = int(row['round'])
                if idx in times[key]:
                    raise ValueError(f'Duplicate {key} in round {idx}')
                times[key][idx] = float(row['us'])
    if len(checked) != 9:
        raise ValueError('Expected FastTT-LRC and eight native ISA profiles')
    with (path.parent / 'coverage.csv').open('w') as f:
        out = csv.writer(f)
        out.writerow(['codec', 'lost', 'ok', 'total', 'data_ok', 'data_total'])
        for name, outcomes in checked.items():
            n = 11 if name.startswith('rs3') else 12
            if outcomes.keys() != {m for m in range(1, 1 << n) if m.bit_count() <= 4}:
                raise ValueError(f'Incomplete coverage for {name}')
            for i in range(1, 5):
                masks = [m for m in outcomes if m.bit_count() == i]
                data = [m for m in masks if m < 256]
                out.writerow([name, i, sum(outcomes[m] for m in masks), len(masks),
                              sum(outcomes[m] for m in data), len(data)])
    # Compare loss positions by role. Only the 12-shard LRC profiles
    # have the same eight D, two G and two L slots.
    with (path.parent / 'four_loss.csv').open('w') as f:
        out = csv.writer(f)
        layouts = ['fasttt', 'regular-V', 'regular-C', 'data-V', 'data-C']
        out.writerow(['mask', 'roles', *layouts])
        roles = [f'D{i}' for i in range(8)] + ['G0', 'G1', 'L0', 'L1']
        for mask in sorted(checked['fasttt']):
            if mask.bit_count() == 4:
                lost = '+'.join(role for i, role in enumerate(roles) if mask & (1 << i))
                out.writerow([mask, lost, *(int(checked[n][mask]) for n in layouts)])
    if not times:
        return
    rounds = set(range(1, len(times['fasttt', 0]) + 1))
    with (path.parent / 'paired.csv').open('w') as f:
        out = csv.writer(f)
        out.writerow(['peer', 'loss', 'cases', 'rounds', 'fasttt_us', 'peer_us',
                      'saved_pct', 'fasttt_faster'])
        for peer in checked:
            if peer == 'fasttt':
                continue
            common = [m for m in range(1, 256) if m.bit_count() <= 4
                      and checked['fasttt'][m] and checked[peer][m]]
            groups = {'encode': [0], 'all': common}
            if peer.startswith('rs'):
                # A three-way comparison on exactly the same 92 loss patterns.
                groups['1-3'] = [m for m in common if m.bit_count() <= 3]
            for m in common:
                a, b = sorted(((m >> 4).bit_count(), (m & 15).bit_count()), reverse=True)
                groups.setdefault(str(a+b), []).append(m)
                if a + b > 1:
                    groups.setdefault(f'{a}+{b}', []).append(m)
            for label, masks in groups.items():
                def samples(name):
                    for m in masks:
                        if times[name, m].keys() != rounds:
                            raise ValueError(f'Incomplete timing {name} {m}')
                        yield median(times[name, m].values())
                x, y = list(samples('fasttt')), list(samples(peer))
                out.writerow([peer, label, len(masks), len(rounds), round(mean(x), 3),
                              round(mean(y), 3), round(100*(1-mean(x)/mean(y)), 2),
                              sum(a < b for a, b in zip(x, y))])


if __name__ == '__main__':
    main(Path(sys.argv[1]))
