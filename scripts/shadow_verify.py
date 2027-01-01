#!/usr/bin/env python3
"""Cross-node content verification for a shadow_soak.sh work directory.

The judge of a run is not "did the processes survive" but "do the nodes hold the
same content". Heights converge on different content all the time — we watched
that happen for a whole day — so the invariant is a per-section hash of the
transactions only. `control` is derived and legitimately differs between a node
that rebuilt it and one that is still carrying nullopt after a sync.

usage: shadow_verify.py <work-dir>
"""
import argparse
import base64
from contextlib import closing
import hashlib
import json
import os
import re
import sqlite3
import struct
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

try:
    from compression import zstd
except ImportError:
    zstd = None

# The hot store keeps large sections as zstd frames; section JSON never starts with this.
ZSTD_MAGIC = b'\x28\xb5\x2f\xfd'

HOT_COMPACT_MAGIC = b'\x89EXCHOT\x01'
HOT_PAYLOAD_LIMIT = 128 * 1024 * 1024
HOT_METADATA_MINIMUM = 1024


def decode_hot_payload(payload):
    """Restore the original section bytes from either hot-row encoding."""
    if not isinstance(payload, bytes) or not payload.startswith((ZSTD_MAGIC, HOT_COMPACT_MAGIC)):
        return payload
    if zstd is None:
        raise ValueError('compressed hot sections need Python 3.14 (compression.zstd)')
    try:
        if payload.startswith(ZSTD_MAGIC):
            return zstd.decompress(payload)
        decoder = zstd.ZstdDecompressor(options={zstd.DecompressionParameter.window_log_max: 27})
        parts = decoder.decompress(payload[len(HOT_COMPACT_MAGIC):], HOT_PAYLOAD_LIMIT + 1)
    except zstd.ZstdError as error:
        raise ValueError('invalid Zstd hot section frame') from error
    if not decoder.eof or decoder.unused_data or not 8 <= len(parts) <= HOT_PAYLOAD_LIMIT:
        raise ValueError('invalid compressed hot section')
    size, count = struct.unpack_from('<II', parts)
    if size > HOT_PAYLOAD_LIMIT or not 0 < count <= size // HOT_METADATA_MINIMUM:
        raise ValueError('invalid compact hot section header')
    output = bytearray()
    cursor = 8
    for _ in range(count):
        if cursor + 8 > len(parts):
            raise ValueError('truncated compact hot section part')
        literal, binary = struct.unpack_from('<II', parts, cursor)
        cursor += 8
        end = cursor + literal + binary
        encoded = (binary * 4 + 2) // 3
        if (end > len(parts) or encoded < HOT_METADATA_MINIMUM
                or len(output) + literal + encoded > size):
            raise ValueError('invalid compact hot section part')
        output.extend(parts[cursor:cursor + literal])
        output.extend(base64.urlsafe_b64encode(parts[cursor + literal:end]).rstrip(b'='))
        cursor = end
    if len(output) + len(parts) - cursor != size:
        raise ValueError('invalid compact hot section length')
    output.extend(parts[cursor:])
    return bytes(output)


def finalized_height(data_dir, section):
    """Require one durable finality proof at the observed DAG tip, including archived batches."""
    heights = []
    for database in sorted((Path(data_dir).resolve() / 'consensus').glob('safety*.sqlite')):
        with closing(sqlite3.connect(f'{database.as_uri()}?mode=ro', uri=True, timeout=1)) as connection:
            heights.extend(row[0] for row in connection.execute(
                'SELECT height FROM consensus_finality_proofs WHERE last_section = ?', (section,)))
    if len(heights) != 1 or not isinstance(heights[0], int) or heights[0] < 1:
        raise ValueError(f'Expected one finalized height at section {section} in {data_dir}')
    return heights[0]


def finalized_rows(data_dir, section):
    """Whole finalized batches at the section, and archived ones (hash only): a node keeps
    only the latest batches whole and archives older ones to their manifests. Each epoch has its
    own safety store."""
    rows, archived = [], []
    for database in sorted((Path(data_dir).resolve() / 'consensus').glob('safety-epoch-*.sqlite')):
        with closing(sqlite3.connect(f'{database.as_uri()}?mode=ro', uri=True, timeout=1)) as connection:
            rows += connection.execute(
                'SELECT f.finalized_hash, b.payload FROM consensus_finality_proofs f '
                'JOIN consensus_batches b ON b.hash = f.finalized_hash WHERE f.last_section = ?',
                (section,)).fetchall()
            if connection.execute("SELECT 1 FROM sqlite_master WHERE type = 'table' "
                                  "AND name = 'consensus_batch_manifests'").fetchone():
                archived += [hash for hash, in connection.execute(
                    'SELECT f.finalized_hash FROM consensus_finality_proofs f '
                    'JOIN consensus_batch_manifests m ON m.hash = f.finalized_hash WHERE f.last_section = ?',
                    (section,))]
    return rows, archived


def finalized_checkpoint(data_dir, section):
    # Finalized batches survive hot-section packing and bind the full checkpoint contents.
    rows, _ = finalized_rows(data_dir, section)
    if len(rows) != 1:
        raise ValueError(f'Expected one durable finalized batch at section {section} in {data_dir}')
    return hashlib.sha256(json.dumps(rows[0]).encode()).hexdigest(), rows[0][0]


def capture_checkpoint(homes, mining):
    states = {(item['section'], item['reserved_units'], item['minted_units']) for item in mining}
    if (len(states) != 1 or len(homes) != len(mining)
            or {item['node'] for item in mining} != set(range(len(homes)))):
        return None
    section = mining[0]['section']
    if section <= 0:
        raise ValueError('A shutdown checkpoint must follow finalized work')
    captured = {name: finalized_checkpoint(path, section) for name, path in homes}
    batches = {name: digest for name, (digest, _) in captured.items()}
    if len(set(batches.values())) != 1:
        raise ValueError(f'Finalized batches disagree at section {section}')
    return dict(section=section, batches=batches, hash=next(iter(captured.values()))[1])


def verify_checkpoint(checkpoint, homes, tips):
    section, batches = checkpoint.get('section'), checkpoint.get('batches')
    if (type(section) is not int or section <= 0 or not isinstance(batches, dict)
            or set(batches) != {name for name, _ in homes}
            or len(set(batches.values())) != 1):
        raise ValueError('Invalid shutdown checkpoint or changed node membership')
    for name, path in homes:
        rows, archived = finalized_rows(path, section)
        if len(rows) == 1:
            retained = hashlib.sha256(json.dumps(rows[0]).encode()).hexdigest() == batches[name]
        else:
            # Archived since the capture: the signed header hash still binds the batch.
            retained = not rows and archived == [checkpoint.get('hash')]
        if tips[name] < section or not retained:
            raise ValueError(f'{name} did not retain the agreed checkpoint at section {section}')


def node_dirs(work):
    """Committee homes, in node order: server is node 0, clients follow."""
    boot = os.path.join(work, "bootstrap")
    homes = [("node-0", os.path.join(boot, "server", "data"))]
    # A committee has up to 19 nodes, and one more node can observe.
    for index in range(1, 20):
        homes.append((f"node-{index}", os.path.join(boot, f"client{index}", "data")))
    # Nodes the harness saw die (chaos kills) are behind by design; skip them.
    skipped = {f"node-{index}" for index in os.environ.get("EXC_VERIFY_SKIP", "").split()}
    return [(name, path) for name, path in homes if os.path.isdir(path) and name not in skipped]



def verified_pruned_floors(homes, history_tool):
    """Use Core to check the signed floor, the records, and the physical tail."""
    pruned = [(name, path) for name, path in homes if (Path(path) / 'dag/base.msgpack').exists()]
    if not pruned:
        return {}
    archive = dict(homes).get('node-0')
    if archive is None or (Path(archive) / 'dag/base.msgpack').exists():
        raise ValueError('the server must keep the full history for the pruning audit')
    floors = {}
    for name, path in pruned:
        checked = subprocess.run([str(history_tool.resolve()), 'compare', archive, path],
                                 capture_output=True, text=True, check=False)
        match = re.search(r'^verified history: floor=(\d+) tip=(\d+)$', checked.stdout, re.MULTILINE)
        if checked.returncode != 0 or match is None:
            detail = (checked.stdout.strip() or checked.stderr.strip()).splitlines()
            raise ValueError(f"{name}: {detail[-1] if detail else 'Core did not verify the pruned history'}")
        floor, tip = map(int, match.groups())
        if floor > tip:
            raise ValueError(f'{name}: invalid audited range {floor}..{tip}')
        floors[name] = floor
        print(f'{name}: Core verified the records through section {floor} and the tail through {tip}')
    return floors

def section_hashes(data_dir):
    """Live WAL databases must be read through the backup API, never opened
    directly — a direct read of a busy sqlite file gives torn or stale rows."""
    db = os.path.join(data_dir, "dag", "hot", "HotSections.db")
    if not os.path.exists(db):
        return None
    try:
        src = sqlite3.connect(f"file:{db}?mode=ro", uri=True, timeout=5)
        dst = sqlite3.connect(":memory:")
        src.backup(dst)
        src.close()
    except sqlite3.Error as error:
        print(f"  ! cannot read {db}: {error}")
        return None

    hashes = {}
    for section, payload in dst.execute("SELECT section, payload FROM sections"):
        try:
            payload = decode_hot_payload(payload)
        except ValueError as error:
            raise SystemExit(f'FAIL: cannot decode hot section {section}: {error}') from None
        try:
            body = json.loads(payload)["transactions"]
            hashes[section] = hashlib.sha256(
                json.dumps(body, sort_keys=True).encode()
            ).hexdigest()
        except (ValueError, KeyError, TypeError):
            hashes[section] = hashlib.sha256(payload if isinstance(payload, bytes)
                                             else str(payload).encode()).hexdigest()
    dst.close()
    return hashes


def intent_receipts(data_dir):
    """Finalized intent receipts per node — the shadow-specific half of the check."""
    found = {}
    for root, _dirs, files in os.walk(data_dir):
        for name in files:
            if "intent" not in name.lower() or not name.endswith((".db", ".sqlite")):
                continue
            path = os.path.join(root, name)
            try:
                src = sqlite3.connect(f"file:{path}?mode=ro", uri=True, timeout=5)
                dst = sqlite3.connect(":memory:")
                src.backup(dst)
                src.close()
                for table in ("consensus_intent_receipts", "consensus_intents"):
                    try:
                        count = dst.execute(f"SELECT COUNT(*) FROM {table}").fetchone()[0]
                        found[table] = found.get(table, 0) + count
                    except sqlite3.Error:
                        pass
                dst.close()
            except sqlite3.Error:
                pass
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('work')
    parser.add_argument('--checkpoint', type=Path,
                        help='Durable checkpoint agreed by all live nodes before shutdown')
    parser.add_argument('--history-tool', type=Path,
                        help='Core thin-history binary to verify pruned nodes against the server')
    parser.add_argument('--checkpoint-only', action='store_true',
                        help='Check the recorded live checkpoint before stopping the nodes')
    args = parser.parse_args()
    work = args.work
    homes = node_dirs(work)
    if len(homes) < 2:
        print(f"FAIL: need at least two node homes under {work}")
        return 1

    if args.checkpoint_only:
        if args.checkpoint is None:
            parser.error('--checkpoint-only requires --checkpoint')
        try:
            tips = {name: int(json.loads((Path(path) / 'dag/range').read_text())['last'])
                    for name, path in homes}
            verify_checkpoint(json.loads(args.checkpoint.read_text()), homes, tips)
        except (OSError, ValueError, TypeError, KeyError, AttributeError, sqlite3.Error) as error:
            print(f'FAIL: live checkpoint: {error}')
            return 1
        print('PASS: all nodes retain the recorded live checkpoint')
        return 0

    print(f"=== cross-node content verification: {work} ===\n")
    try:
        floors = verified_pruned_floors(homes, args.history_tool) if args.history_tool is not None else {}
    except (OSError, ValueError) as error:
        print(f'FAIL: pruned history: {error}')
        return 1
    per_node = {}
    for name, path in homes:
        hashes = section_hashes(path)
        if hashes is None:
            print(f"FAIL: {name} has no readable hot store")
            return 1
        if not hashes:
            print(f"FAIL: {name} has no hot sections to compare")
            return 1
        per_node[name] = hashes
        print(f"{name}: {len(hashes)} hot sections, range "
              f"{min(hashes) if hashes else '-'}..{max(hashes) if hashes else '-'}")

    common = set.intersection(*(set(h) for h in per_node.values()))
    union = set.union(*(set(h) for h in per_node.values()))
    print(f"\ncommon sections: {len(common)}, union: {len(union)}")

    # Only compare where every node has the section: a node that simply has not
    # received a range yet is behind, not diverged. Counting the whole union as
    # "missing" once produced a false 20000-section alarm.
    diverged = sorted(
        s for s in common
        if len({per_node[n][s] for n in per_node}) > 1
    )

    # Missing is only meaningful inside the range everybody has started, so take
    # the highest lower bound across nodes as the floor. Within that range, compare
    # against what some node actually holds: hot storage only keeps recent sections,
    # older ones live in packs, and a node that has not packed yet drags the floor
    # down to zero — every section below the others' hot window then looks "missing"
    # on all seven at once, which is nobody diverging from anybody.
    floor = max(min(h) for h in per_node.values() if h)
    ceiling = min(max(h) for h in per_node.values() if h)
    held_by_someone = {s for h in per_node.values() for s in h if floor <= s <= ceiling}
    missing = defaultdict(list)
    for name, hashes in per_node.items():
        for section in sorted(held_by_someone):
            if section not in hashes and section > floors.get(name, -1):
                missing[name].append(section)

    print("\n--- verdict ---")
    ok = True
    if not common:
        ok = False
        print('MISSING: no common hot sections to compare')
    if diverged:
        ok = False
        print(f"DIVERGED: {len(diverged)} sections differ in transactions")
        for section in diverged[:10]:
            variants = {}
            for name in per_node:
                variants.setdefault(per_node[name][section], []).append(name)
            print(f"  section {section}: " +
                  " | ".join(f"{h[:8]}={','.join(n)}" for h, n in variants.items()))
        if len(diverged) > 10:
            print(f"  ... and {len(diverged) - 10} more")
    else:
        print(f"content: OK — all {len(common)} common sections identical")

    if missing:
        ok = False
        print(f"MISSING inside the common range {floor}..{ceiling}:")
        for name, sections in missing.items():
            print(f"  {name}: {len(sections)} sections, first {sections[:5]}")
    else:
        print(f"coverage: OK — no holes in {floor}..{ceiling}")

    tips = {name: max(h) for name, h in per_node.items() if h}
    spread = max(tips.values()) - min(tips.values())
    print(f"section spread: {spread} (tips {min(tips.values())}..{max(tips.values())})")
    if args.checkpoint is not None:
        # Live equality replaces shutdown timing as the progress check; content and
        # coverage checks still apply to all common sections, including later sections.
        try:
            checkpoint = json.loads(args.checkpoint.read_text())
            verify_checkpoint(checkpoint, homes, tips)
            print(f"shutdown checkpoint: OK — section {checkpoint['section']} retained on every node")
        except (OSError, ValueError, TypeError, AttributeError, sqlite3.Error) as error:
            ok = False
            print(f'  ! shutdown checkpoint: {error}')
    else:
        # Sequential shutdown can leave a short suffix. The gap between two section
        # tips says nothing about how many finalized batches separate them.
        try:
            heights = {name: finalized_height(path, tips[name]) for name, path in homes}
            low, high = min(heights.values()), max(heights.values())
            print(f"finalized height spread: {high - low} (heights {low}..{high})")
            if high - low > 3:
                ok = False
                print(f"  ! more than 3 checkpoints apart: {heights}")
        except (ValueError, sqlite3.Error) as error:
            ok = False
            print(f"  ! cannot verify finalized heights: {error}")

    print("\n--- intents ---")
    for name, path in homes:
        receipts = intent_receipts(path)
        if receipts:
            print(f"{name}: " + ", ".join(f"{k}={v}" for k, v in sorted(receipts.items())))

    print("\nRESULT: " + ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
