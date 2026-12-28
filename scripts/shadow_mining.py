"""Reads the mining counters that stand nodes saved. The endurance run and the fault cycles use it."""
from pathlib import Path

import msgpack

MAXIMUM_SNAPSHOT_BYTES = 64 * 1024 * 1024


def mining_progress(homes):
    """Returns the counters of each node data folder, in node order, or None if a node has no snapshot."""
    progress = []
    for index, home in enumerate(homes):
        try:
            with (Path(home) / 'consensus/mining-state-v2.msgpack').open('rb') as stream:
                data = stream.read(MAXIMUM_SNAPSHOT_BYTES + 1)
        except FileNotFoundError:
            return None
        if len(data) > MAXIMUM_SNAPSHOT_BYTES:
            raise RuntimeError('Mining snapshot exceeds its byte limit')
        snapshot = msgpack.unpackb(data, raw=True, strict_map_key=False,
                                   max_array_len=8192, max_map_len=8192,
                                   max_str_len=1048576, max_bin_len=1048576)
        if not isinstance(snapshot, list) or len(snapshot) != 2:
            raise RuntimeError('Invalid mining snapshot')
        state = snapshot[1]
        if (not isinstance(state, list) or len(state) not in (10, 11)
                or not all(type(value) is int for value in state[1:4])
                or not 0 <= state[3] <= state[2] <= 10000 * 100000000):
            raise RuntimeError('Invalid mining counters')
        progress.append(dict(node=index, section=state[1], reserved_units=state[2], minted_units=state[3]))
    return progress
