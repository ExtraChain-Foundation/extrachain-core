"""Verify that the control index recovers only its tail after a hard stop, and all rows in the other cases."""
import contextlib
import pathlib
import shutil
import sqlite3
import subprocess
import sys
import tempfile

binary = pathlib.Path(sys.argv[1]).resolve()
SEALED = 29980
HISTORY = {section: str(section) for section in range(0, 30041, 20)}
# A wrong sealed value. Only a full rebuild corrects it.
KEPT = {20: "kept"}


def run(phase, home, *, timeout=120):
    subprocess.run([str(binary), phase, str(home)], check=True, timeout=timeout)


@contextlib.contextmanager
def database(home):
    connection = sqlite3.connect(home / "dag/cache/Control.db")
    try:
        with connection:
            yield connection
    finally:
        connection.close()


@contextlib.contextmanager
def hot_database(home):
    with contextlib.closing(sqlite3.connect(home / "dag/hot/HotSections.db")) as connection:
        with connection:
            yield connection


def hot_rows(home):
    with hot_database(home) as connection:
        return {row[0] for row in connection.execute("SELECT section FROM sections")}


def set_hash(connection, section, value):
    connection.execute("INSERT OR REPLACE INTO control_index(section,hash) VALUES(?,?)", (section, value))


def set_position(connection, value):
    connection.execute("INSERT OR REPLACE INTO control_meta(key,value) VALUES('sealed_through',?)", (value,))


def state(home):
    with database(home) as connection:
        rows = dict(connection.execute("SELECT section,hash FROM control_index"))
        position = connection.execute("SELECT value FROM control_meta WHERE key='sealed_through'").fetchone()
    return rows, position[0] if position else None


def check(home, rows, position):
    found, found_position = state(home)
    different = {section for section in found.keys() | rows.keys() if found.get(section) != rows.get(section)}
    assert not different, {section: found.get(section) for section in sorted(different)[:5]}
    assert found_position == position, found_position


def damage_tail(connection):
    set_hash(connection, 20, "kept")
    connection.execute("DELETE FROM control_index WHERE section=30020")
    set_hash(connection, 30040, "wrong")
    set_hash(connection, 30080, "wrong")


def reject(event):
    # The marker is in the index only during a tail recovery.
    def change(connection):
        row = "OLD" if event == "DELETE" else "NEW"
        connection.execute(
            f"CREATE TRIGGER reject_tail BEFORE {event} ON control_index WHEN {row}.section=30040"
            " AND EXISTS(SELECT 1 FROM control_index WHERE hash='kept')"
            " BEGIN SELECT RAISE(ABORT,'damaged'); END")
    return change


with tempfile.TemporaryDirectory(prefix="extrachain-control-tail-") as temporary:
    root = pathlib.Path(temporary)

    def copy(source, name):
        home = root / name
        shutil.copytree(source, home)
        return home

    history = root / "history"
    run("history", history)
    run("stop", history)
    check(history, HISTORY, SEALED)

    crashed = copy(history, "crashed")
    run("crash", crashed)
    recovered = HISTORY | {30060: "30060"}
    cases = {
        "tail": (lambda connection: None, KEPT),
        "no-position": (lambda connection: connection.execute("DELETE FROM control_meta WHERE key='sealed_through'"),
                        {}),
        "text-position": (lambda connection: set_position(connection, "29980x"), {}),
        "negative-position": (lambda connection: set_position(connection, -1000), {}),
        "missing-row": (lambda connection: connection.execute("DELETE FROM control_index WHERE section=60"), {}),
        "failed-delete": (reject("DELETE"), {}),
        "failed-insert": (reject("INSERT"), {}),
    }
    for name, (change, kept) in cases.items():
        home = copy(crashed, name)
        with database(home) as connection:
            damage_tail(connection)
            change(connection)
        run("run", home)
        check(home, recovered | kept, SEALED)

    # A position cannot cover sections that are not in the packs.
    home = copy(history, "high-position")
    with database(home) as connection:
        damage_tail(connection)
        set_hash(connection, 30020, "wrong")
        set_position(connection, 30020)
    run("run", home)
    check(home, HISTORY, SEALED)

    # The position cannot pass a missing pack.
    home = copy(history, "lost-pack")
    with database(home) as connection:
        damage_tail(connection)
    (home / "dag/packs/1.pack").unlink()
    run("run", home)
    check(home, {section: value for section, value in HISTORY.items() if not 10000 <= section < 20000}, 9980)

    # A thinned history has rows only after the state it begins with, and a start does not read the older packs again.
    home = copy(history, "drop")
    run("drop", home)
    thinned = {section: value for section, value in HISTORY.items() if section >= 20200}
    check(home, thinned, SEALED)
    with database(home) as connection:
        set_hash(connection, 20220, "kept")
    run("stop", home)
    check(home, thinned | {20220: "kept"}, SEALED)
    with database(home) as connection:
        connection.execute("DELETE FROM control_index WHERE section=20240")
    run("run", home)
    check(home, thinned, SEALED)

    # A section is written while the removal waits for the pack that is being sealed.
    home = copy(history, "drop-while-packing")
    run("drop-while-packing", home)
    assert not (home / "dag/packs/1.pack").exists()

    home = copy(history, "drop-hot-tail")
    run("drop-tail", home)
    assert {0, 9999, 30020, 30021, 30050} <= hot_rows(home)
    assert all(section < 10000 or section >= 30020 for section in hot_rows(home))
    assert not (home / "dag/packs/3.pack").exists()
    run("stop", home)
    assert {0, 30020, 30021, 30050} <= hot_rows(home)
    assert not (home / "dag/packs/3.pack").exists()

    # A durable state can be reopened after the deletion transaction failed.
    home = copy(history, "drop-interrupted")
    with hot_database(home) as connection:
        connection.execute("CREATE TRIGGER reject_prune BEFORE DELETE ON sections WHEN OLD.section=10001 "
                           "BEGIN SELECT RAISE(ABORT,'stopped before the sections were removed'); END")
    run("drop-interrupted", home)
    assert {0, 9999, 10001, 20199, 20200, 20201, 30050} <= hot_rows(home)
    assert (home / "dag/packs/1.pack").exists()
    with hot_database(home) as connection:
        connection.execute("DROP TRIGGER reject_prune")
    for _ in range(2):
        run("stop", home)
        rows = hot_rows(home)
        assert {0, 20200, 30050} <= rows
        assert not {10001, 20199} & rows
        assert (home / "dag/packs/0.pack").exists()
        assert not (home / "dag/packs/1.pack").exists()
        assert (home / "dag/packs/2.pack").exists()

    # A reader of an older snapshot prevents truncating the WAL. When the pruned range is already
    # empty, resuming cleanup should not need that checkpoint.
    with hot_database(home) as reader:
        reader.execute("BEGIN")
        reader.execute("SELECT value FROM chain_meta").fetchall()
        with hot_database(home) as writer:
            writer.execute("INSERT INTO chain_meta(key,value) VALUES('checkpoint_test',1)")
        wal = home / "dag/hot/HotSections.db-wal"
        assert wal.stat().st_size > 32
        # A redundant checkpoint waits for the store's five-second busy timeout.
        run("stop", home, timeout=4)
        assert wal.stat().st_size > 32

    # Without the hot sections, recovery cannot find the changed sealed sections.
    home = copy(history, "no-hot-store")
    with database(home) as connection:
        set_hash(connection, 20, "kept")
    for path in (home / "dag/hot").iterdir():
        path.unlink()
    (home / "dag/hot/HotSections.db").write_bytes(b"damaged" * 1000)
    run("run", home)
    check(home, {section: value for section, value in HISTORY.items() if section < 30000}, SEALED)

    # A changed sealed section keeps only the rows below it.
    home = copy(history, "changed")
    run("crash-sealed", home)
    with database(home) as connection:
        set_hash(connection, 20, "kept")
        set_hash(connection, 60, "wrong")
    run("run", home)
    check(home, HISTORY | KEPT | {40: "changed"}, 39)

    # A changed row lowers the position first, so it cannot stay without its section.
    for phase, row in (("put", {40: "changed"}), ("erase", {})):
        home = copy(history, phase)
        run(phase, home)
        check(home, {section: value for section, value in HISTORY.items() if section != 40} | row, 39)
        run("run", home)
        check(home, HISTORY, SEALED)

    home = copy(history, "write-without-hot")
    run("write-without-hot", home)
    assert state(home)[1] == 40, state(home)[1]

    home = copy(history, "clear")
    run("clear", home)
    check(home, {}, None)
    run("run", home)
    check(home, HISTORY, SEALED)

    # A stop between a received pack and the end of its sync.
    home = copy(history, "replay")
    with database(home) as connection:
        set_hash(connection, 20, "kept")
    (home / "dag/cache/pack-replay-required").touch()
    run("run", home)
    check(home, HISTORY, SEALED)

    # A complete index gets a full rebuild.
    home = copy(history, "full")
    run("run", home)
    with database(home) as connection:
        set_hash(connection, 20, "kept")
    run("full", home)
    check(home, HISTORY, SEALED)

    # The position stops before a section without a control that can be read.
    for phase in ("history-no-control", "history-unreadable"):
        home = root / phase
        run(phase, home)
        for _ in range(2):
            run("stop", home)
            check(home, {section: value for section, value in HISTORY.items() if section != 100}, 80)

    # Sealing writes the packed rows again, also when the live rows are wrong.
    home = copy(history, "seal")
    run("seal", home)
    check(home, HISTORY, SEALED)
    home = copy(history, "seal-stopped")
    run("seal-stopped", home)
    check(home, HISTORY | {40: "wrong"}, -1)
    for attempt in range(5):
        home = copy(history, f"seal-race-{attempt}")
        run("seal-race", home)
        rows, position = state(home)
        assert rows == HISTORY | {40: "changed"} and position < 40, (rows.get(40), position)

    # An index from the old code has no position. It gets one without a hard stop.
    home = copy(history, "seal-all")
    run("run", home)
    with database(home) as connection:
        set_hash(connection, 20, "kept")
        connection.execute("DELETE FROM control_meta WHERE key='sealed_through'")
    run("seal-all", home)
    check(home, HISTORY, SEALED)

    packed = root / "packed"
    run("pack", packed)
    rows, position = state(packed)
    assert position == 9980 and len(rows) == 500 and len(rows[40]) == 64, (position, len(rows), rows[40])
    with database(packed) as connection:
        set_hash(connection, 20, "kept")
    run("run", packed)
    recovered, position = state(packed)
    assert position == 9980 and len(recovered) == 511 and recovered.items() >= (rows | KEPT).items(), position
print("control index tail recovery: ok")
