import tempfile
import unittest
from pathlib import Path

import msgpack

from shadow_mining import mining_progress


def write(home, state):
    folder = Path(home) / 'consensus'
    folder.mkdir(parents=True, exist_ok=True)
    (folder / 'mining-state-v2.msgpack').write_bytes(msgpack.packb(['header', state]))


class MiningProgressTest(unittest.TestCase):
    def test_reads_the_counters_in_node_order(self):
        with tempfile.TemporaryDirectory() as directory:
            homes = [Path(directory) / name for name in ('server', 'client1')]
            write(homes[0], ['network', 40, 300, 100, '', {}, {}, 2, {}, []])
            write(homes[1], ['network', 60, 300, 200, '', {}, {}, 2, {}, [], {"actor": 2}])
            self.assertEqual(mining_progress(homes), [
                dict(node=0, section=40, reserved_units=300, minted_units=100),
                dict(node=1, section=60, reserved_units=300, minted_units=200)])

    def test_a_node_without_a_snapshot_is_not_ready(self):
        with tempfile.TemporaryDirectory() as directory:
            homes = [Path(directory) / name for name in ('server', 'client1')]
            write(homes[0], ['network', 40, 300, 100, '', {}, {}, 2, {}, []])
            self.assertIsNone(mining_progress(homes))

    def test_invalid_counters_are_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            home = Path(directory) / 'server'
            for state in (['network', 40, 100, 300, '', {}, {}, 2, {}, []], ['network', 40, 300], 'state'):
                write(home, state)
                with self.subTest(state=state), self.assertRaises(RuntimeError):
                    mining_progress([home])


if __name__ == '__main__':
    unittest.main()
