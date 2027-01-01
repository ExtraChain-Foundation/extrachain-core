import base64
from contextlib import closing, redirect_stdout
import io
import json
import os
import sqlite3
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

from shadow_verify import capture_checkpoint, main, node_dirs


class MembershipTest(unittest.TestCase):
    def test_includes_optional_observer(self):
        with tempfile.TemporaryDirectory() as temporary, patch.dict(os.environ, {'EXC_VERIFY_SKIP': ''}):
            root = Path(temporary)
            (root / 'bootstrap/server/data').mkdir(parents=True)
            for index in range(1, 7):
                (root / f'bootstrap/client{index}/data').mkdir(parents=True)
            self.assertEqual(len(node_dirs(temporary)), 7)
            (root / 'bootstrap/client7/data').mkdir(parents=True)
            self.assertEqual([name for name, _ in node_dirs(temporary)],
                             [f'node-{index}' for index in range(8)])


class ShutdownCheckpointTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        environment = patch.dict(os.environ, {'EXC_VERIFY_SKIP': ''})
        environment.start()
        self.addCleanup(environment.stop)
        self.mining = [dict(node=index, section=200, reserved_units=100, minted_units=10)
                       for index in range(8)]
        for index in range(8):
            home = self.work / 'bootstrap' / ('server' if index == 0 else f'client{index}') / 'data'
            (home / 'consensus').mkdir(parents=True)
            (home / 'dag/hot').mkdir(parents=True)
            (home / 'dag/range').write_text(json.dumps({'last': str(200 + 20 * index)}))
            with closing(sqlite3.connect(home / 'consensus/safety-epoch-1.sqlite')) as database, database:
                database.executescript(
                    'CREATE TABLE consensus_finality_proofs (last_section INTEGER, finalized_hash TEXT);'
                    'CREATE TABLE consensus_batches (hash TEXT PRIMARY KEY, payload TEXT);')
                database.execute('INSERT INTO consensus_finality_proofs VALUES (200, ?)', ('a' * 64,))
                database.execute('INSERT INTO consensus_batches VALUES (?, ?)', ('a' * 64, 'batch'))
            with closing(sqlite3.connect(home / 'dag/hot/HotSections.db')) as database, database:
                database.execute('CREATE TABLE sections (section INTEGER PRIMARY KEY, payload TEXT)')
                database.executemany('INSERT INTO sections VALUES (?, ?)',
                                     [(section, '{"transactions": []}')
                                      for section in range(100, 201 + 20 * index)])
        self.homes = node_dirs(self.work)
        self.checkpoint = self.work / 'checkpoint.json'
        self.checkpoint.write_text(json.dumps(capture_checkpoint(self.homes, self.mining)))

    def verify(self, checkpoint=True, checkpoint_only=False, history_tool=False):
        arguments = ['shadow_verify.py', str(self.work)]
        if checkpoint:
            arguments += ['--checkpoint', str(self.checkpoint)]
        if checkpoint_only:
            arguments += ['--checkpoint-only']
        if history_tool:
            arguments += ['--history-tool', str(self.work / 'extrachain-thin-history')]
        with patch.object(sys, 'argv', arguments), redirect_stdout(io.StringIO()):
            return main()

    def mutate(self, relative, sql):
        with closing(sqlite3.connect(Path(self.homes[-1][1]) / relative)) as database, database:
            database.execute(sql)

    def set_two_tips(self, gap):
        for index, (_, path) in enumerate(self.homes):
            lag = gap if index else 0
            home = Path(path)
            with closing(sqlite3.connect(home / 'dag/hot/HotSections.db')) as db, db:
                db.execute('DELETE FROM sections WHERE section > 200')
                db.executemany('INSERT INTO sections VALUES (?, ?)',
                               [(section, '{"transactions": []}') for section in range(201, 201 + lag * 20)])
            database = next((home / 'consensus').glob('safety*.sqlite'))
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('ALTER TABLE consensus_finality_proofs ADD COLUMN height INTEGER')
                db.execute('UPDATE consensus_finality_proofs SET height = ?, last_section = ?',
                           (80 + lag, 200 + lag * 20))

    def test_two_distinct_tips_72_heights_apart_fail(self):
        self.set_two_tips(72)
        self.assertEqual(self.verify(checkpoint=False), 1)

    def test_three_heights_of_shutdown_skew_pass(self):
        self.set_two_tips(3)
        self.assertEqual(self.verify(checkpoint=False), 0)

    def test_four_heights_of_shutdown_skew_fail(self):
        self.set_two_tips(4)
        self.assertEqual(self.verify(checkpoint=False), 1)

    def test_missing_tip_proof_fails(self):
        self.set_two_tips(0)
        self.assertEqual(self.verify(checkpoint=False), 0)
        self.mutate('dag/hot/HotSections.db', "INSERT INTO sections VALUES (201, '{}')")
        self.assertEqual(self.verify(checkpoint=False), 1)

    def test_retains_shared_checkpoint_with_valid_shutdown_suffixes(self):
        self.assertEqual(self.verify(checkpoint=False), 1)
        self.assertEqual(self.verify(), 0)

    def test_live_gate_accepts_newer_tips_with_the_recorded_checkpoint(self):
        self.assertEqual(self.verify(checkpoint_only=True), 0)

    def test_live_gate_rejects_a_tip_before_the_checkpoint(self):
        (Path(self.homes[-1][1]) / 'dag/range').write_text('{"last": "199"}')
        self.assertEqual(self.verify(checkpoint_only=True), 1)

    def test_live_gate_requires_the_recorded_batch(self):
        self.mutate('consensus/safety-epoch-1.sqlite', 'DELETE FROM consensus_batches')
        self.assertEqual(self.verify(checkpoint_only=True), 1)

    def test_live_gate_rejects_a_missing_checkpoint(self):
        self.checkpoint.unlink()
        self.assertEqual(self.verify(checkpoint_only=True), 1)

    def test_live_gate_rejects_changed_membership(self):
        with patch.dict(os.environ, {'EXC_VERIFY_SKIP': '7'}):
            self.assertEqual(self.verify(checkpoint_only=True), 1)

    def test_lagging_live_node_cannot_capture_checkpoint(self):
        self.mining[-1]['section'] = 180
        self.assertIsNone(capture_checkpoint(self.homes, self.mining))

    def test_live_counters_must_agree(self):
        self.mining[-1]['minted_units'] = 9
        self.assertIsNone(capture_checkpoint(self.homes, self.mining))

    def test_live_finalized_batches_must_agree(self):
        self.mutate('consensus/safety-epoch-1.sqlite', "UPDATE consensus_batches SET payload = 'other'")
        with self.assertRaises(ValueError):
            capture_checkpoint(self.homes, self.mining)

    def test_stopped_node_must_retain_batch(self):
        self.mutate('consensus/safety-epoch-1.sqlite', 'DELETE FROM consensus_batches')
        self.assertEqual(self.verify(), 1)

    def test_stopped_node_must_retain_finality_proof(self):
        self.mutate('consensus/safety-epoch-1.sqlite', 'DELETE FROM consensus_finality_proofs')
        self.assertEqual(self.verify(), 1)

    def archive(self, hash):
        self.mutate('consensus/safety-epoch-1.sqlite',
                    'CREATE TABLE consensus_batch_manifests (hash TEXT PRIMARY KEY, height INTEGER, payload TEXT)')
        self.mutate('consensus/safety-epoch-1.sqlite', f"INSERT INTO consensus_batch_manifests VALUES ('{hash}', 1, 'm')")
        self.mutate('consensus/safety-epoch-1.sqlite', 'DELETE FROM consensus_batches')

    def test_stopped_node_may_archive_the_batch(self):
        self.archive('a' * 64)
        self.assertEqual(self.verify(), 0)
        self.assertEqual(self.verify(checkpoint_only=True), 0)

    def test_archived_batch_must_keep_its_hash(self):
        self.archive('b' * 64)
        self.mutate('consensus/safety-epoch-1.sqlite', f"UPDATE consensus_finality_proofs SET finalized_hash = '{'b' * 64}'")
        self.assertEqual(self.verify(), 1)

    def test_pruned_range_requires_a_successful_core_audit(self):
        client_home = Path(self.homes[-1][1])
        (client_home / 'dag/base.msgpack').write_bytes(b'checked by Core')
        self.mutate('dag/hot/HotSections.db', 'DELETE FROM sections WHERE section BETWEEN 101 AND 179')
        self.assertEqual(self.verify(), 1)
        with patch('shadow_verify.subprocess.run', return_value=SimpleNamespace(
                returncode=1, stdout='FAIL: the DAG base differs from the signed epoch state', stderr='')):
            self.assertEqual(self.verify(history_tool=True), 1)
        with patch('shadow_verify.subprocess.run', return_value=SimpleNamespace(
                returncode=0, stdout='PASS: no verified floor reported', stderr='')):
            self.assertEqual(self.verify(history_tool=True), 1)
        with patch('shadow_verify.subprocess.run', return_value=SimpleNamespace(
                returncode=0, stdout='verified history: floor=180 tip=340', stderr='')) as checked:
            self.assertEqual(self.verify(history_tool=True), 0)
            checked.assert_called_once_with(
                [str((self.work / 'extrachain-thin-history').resolve()), 'compare',
                 self.homes[0][1], str(client_home)], capture_output=True, text=True, check=False)

            self.mutate('dag/hot/HotSections.db', "UPDATE sections SET payload = '{\"transactions\": [1]}' "
                        "WHERE section = 100")
            self.assertEqual(self.verify(history_tool=True), 1)

            self.mutate('dag/hot/HotSections.db', "UPDATE sections SET payload = '{\"transactions\": []}' "
                        "WHERE section = 100")
            self.mutate('dag/hot/HotSections.db', 'DELETE FROM sections WHERE section = 181')
            self.assertEqual(self.verify(history_tool=True), 1)

    def test_compressed_hot_sections_are_read(self):
        from shadow_verify import zstd
        if zstd is None:
            self.skipTest('compression.zstd needs Python 3.14')
        with closing(sqlite3.connect(Path(self.homes[-1][1]) / 'dag/hot/HotSections.db')) as database, database:
            database.execute('UPDATE sections SET payload = ? WHERE section = 190',
                             (zstd.compress(b'{"transactions": []}'),))
        self.assertEqual(self.verify(), 0)

    def test_compact_hot_sections_restore_exact_metadata(self):
        from shadow_verify import HOT_COMPACT_MAGIC, decode_hot_payload, zstd
        if zstd is None:
            self.skipTest('compression.zstd needs Python 3.14')
        proof = bytes(range(256)) * 4
        encoded = base64.urlsafe_b64encode(proof).rstrip(b'=')
        first = b'{"transactions": [{"type": 15, "meta": "'
        last = b'"}]}'
        original = first + encoded + last
        parts = struct.pack('<IIII', len(original), 1, len(first), len(proof)) + first + proof + last
        stored = HOT_COMPACT_MAGIC + zstd.compress(parts)
        self.assertEqual(decode_hot_payload(stored), original)
        with self.assertRaises(ValueError):
            decode_hot_payload(HOT_COMPACT_MAGIC + zstd.compress(parts[:-1]))
        for _, home in self.homes:
            with closing(sqlite3.connect(Path(home) / 'dag/hot/HotSections.db')) as database, database:
                database.execute('UPDATE sections SET payload = ? WHERE section = 190', (stored,))
        self.assertEqual(self.verify(), 0)

    def test_stopped_batch_must_not_change(self):
        self.mutate('consensus/safety-epoch-1.sqlite', "UPDATE consensus_batches SET payload = 'other'")
        self.assertEqual(self.verify(), 1)

    def test_stopped_node_cannot_roll_back(self):
        self.mutate('dag/hot/HotSections.db', 'DELETE FROM sections WHERE section >= 200')
        self.assertEqual(self.verify(), 1)

    def test_common_content_must_still_match(self):
        self.mutate('dag/hot/HotSections.db',
                    "UPDATE sections SET payload = '{\"transactions\": [1]}' WHERE section = 190")
        self.assertEqual(self.verify(), 1)

    def test_common_coverage_must_still_match(self):
        self.mutate('dag/hot/HotSections.db', 'DELETE FROM sections WHERE section = 190')
        self.assertEqual(self.verify(), 1)

    def test_empty_common_range_cannot_pass(self):
        self.mutate('dag/hot/HotSections.db', 'DELETE FROM sections WHERE section <= 200')
        self.assertEqual(self.verify(), 1)

    def test_missing_checkpoint_fails(self):
        self.checkpoint.unlink()
        self.assertEqual(self.verify(), 1)

    def test_changed_membership_fails(self):
        with patch.dict(os.environ, {'EXC_VERIFY_SKIP': '7'}):
            self.assertEqual(self.verify(), 1)


if __name__ == '__main__':
    unittest.main()
