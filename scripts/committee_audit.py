#!/usr/bin/env python3
"""Measure two-fault seats on independently verified, stopped epoch histories."""
import argparse
from collections import Counter
import json
from pathlib import Path
import sys


def registry(pairs):
    owners = {}
    for key, value in pairs:
        if not key or key in owners or not isinstance(value, str) or not value.strip():
            raise ValueError(f'Invalid or repeated registry entry for {key!r}')
        owners[key] = value.strip()
    return owners


def committees(history):
    if not isinstance(history, list) or not history:
        raise ValueError('Empty epoch history')
    previous = None
    for epoch, entry in enumerate(history, 1):
        version, current, scheduled, _, _ = entry
        for number, committee in ((epoch, current), (epoch + 1, scheduled)):
            if (len(committee) not in (9, 10) or committee[0] != version
                    or committee[1] != current[1] or committee[2] != number
                    or committee[5:7] != [7500, 5049] or len(committee[3]) < 7):
                raise ValueError(f'Unexpected committee at epoch {number}')
            ids = set()
            for record in committee[3]:
                if (len(record) != 15 or record[:3] != committee[:3] or record[13] != 1
                        or not record[3] or record[3] in ids):
                    raise ValueError(f'Invalid voter at epoch {number}')
                ids.add(record[3])
        if previous is not None and current != previous:
            raise ValueError(f'Scheduled committee mismatch at epoch {epoch}')
        previous = scheduled
        yield current
    yield previous


def audit(history, owners, migration=False):
    sets = list(committees(history))
    unknown = set()
    excess = []
    totals = Counter()
    longest = Counter()
    streak = Counter()
    rows = []
    for index, committee in enumerate(sets):
        epoch = index + 1
        scheduled = epoch == len(sets)
        voters = [record[3].decode('ascii') for record in committee[3]]
        unknown.update(set(voters) - owners.keys())
        counts = Counter(owners[v] for v in voters if v in owners)
        if not scheduled:
            totals.update(counts)
            streak = Counter({owner: streak[owner] + 1 for owner in counts})
            longest |= streak
        for owner, seats in sorted(counts.items()):
            if seats > 2:
                excess.append(dict(epoch=epoch, operator=owner, seats=seats))
        rows.append(dict(epoch=epoch, scheduled=scheduled, voters=len(voters),
                         maximum_known_seats=max(counts.values(), default=0)))
    if migration:
        if len(sets) <= 26:
            raise ValueError('Migration needs active epochs through 26')
        groups = [{r[3] for r in c[3]} for c in sets[23:26]]
        if (list(map(len, groups)) != [12, 11, 11]
                or groups[1] | groups[2] != groups[0]):
            raise ValueError('Expected 12 participants and rotating groups of 11 at epochs 24–26')
    return dict(within_operator_limit=not unknown and not excess, unmapped=sorted(unknown),
                above_two=excess, active_seat_epochs=totals, longest_active_streak=longest,
                committees=rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--owners', type=Path, required=True)
    parser.add_argument('--migration', action='store_true')
    parser.add_argument('history', type=Path, nargs='+')
    args = parser.parse_args()
    try:
        import msgpack
        owners = json.loads(args.owners.read_text(encoding='utf-8'), object_pairs_hook=registry)
        if not isinstance(owners, dict):
            raise ValueError('Expected a validator ID to operator mapping')
        def read(path):
            return msgpack.unpackb(path.read_bytes(), raw=True, strict_map_key=False)
        history = read(args.history[0])
        report = audit(history, owners, args.migration)
        reference = list(committees(history))
        for path in args.history[1:]:
            if list(committees(read(path))) != reference:
                raise ValueError(f'Committee histories disagree in {path}')
        print(json.dumps(report, sort_keys=True))
        return 0 if report['within_operator_limit'] else 1
    except (ImportError, OSError, ValueError, TypeError, IndexError, AttributeError) as error:
        print(f'Committee audit failed: {error}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
