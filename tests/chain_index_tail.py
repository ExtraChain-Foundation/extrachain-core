"""Verify that an index recovers only its tail after a hard stop, and all rows in the other cases."""
import contextlib
import pathlib
import shutil
import sqlite3
import subprocess
import sys
import tempfile

binary = pathlib.Path(sys.argv[1]).resolve()
SEALED = 9999
BASE = [(5, "1"), (7, "1"), (9999, "1"), (10010, "1"), (10020, "1"), (10030, "1")]
CRASHED = [(5, "2"), (5, "3"), (7, "1"), (9999, "1"), (10010, "1"), (10020, "1"), (10030, "1"), (10050, "1")]
# A row for an empty sealed section. Only a full rebuild removes it.
MARKER = (8, "1")


def run(phase, home):
    subprocess.run([str(binary), phase, str(home)], check=True, timeout=120)


@contextlib.contextmanager
def database(home):
    connection = sqlite3.connect(home / "dag/cache/ChainIndex.db")
    try:
        with connection:
            yield connection
    finally:
        connection.close()


def copy_row(connection, source, target):
    connection.execute(
        "INSERT INTO tx_index(section,sender,receiver,token,type,timestamp,amount)"
        " SELECT ?,sender,receiver,token,type,timestamp,amount FROM tx_index WHERE section=? LIMIT 1",
        (target, source))


def set_meta(connection, key, value):
    connection.execute("INSERT OR REPLACE INTO index_meta(key,value) VALUES(?,?)", (key, value))


def check(home, rows, position):
    with database(home) as connection:
        found = connection.execute("SELECT section,amount FROM tx_index ORDER BY section,amount").fetchall()
        meta = dict(connection.execute("SELECT key,value FROM index_meta"))
        contracts = connection.execute("SELECT COUNT(*) FROM contract_tx_index").fetchone()[0]
    assert found == sorted(rows), found
    assert meta["sealed_through"] == str(position), meta
    assert meta["derived_index_version"] == "2" and meta["clean_shutdown"] == "1", meta
    assert contracts == 0, contracts


def damage_tail(connection):
    copy_row(connection, 7, MARKER[0])
    connection.execute("DELETE FROM tx_index WHERE section=10010")
    copy_row(connection, 10020, 10020)
    copy_row(connection, 10020, 10060)
    connection.execute("INSERT INTO contract_tx_index VALUES(10060,'hash','contract')")


def reject_tail_delete(connection):
    # A full rebuild first replaces the version, so this trigger stops only the tail recovery.
    connection.execute(
        "CREATE TRIGGER reject_tail BEFORE DELETE ON tx_index"
        " WHEN (SELECT value FROM index_meta WHERE key='derived_index_version')='2'"
        " BEGIN SELECT RAISE(ABORT,'damaged'); END")


with tempfile.TemporaryDirectory(prefix="extrachain-index-tail-") as temporary:
    root = pathlib.Path(temporary)

    history = root / "history"
    run("history", history)
    run("run", history)
    check(history, BASE, SEALED)

    crashed = root / "crashed"
    shutil.copytree(history, crashed)
    run("crash", crashed)
    cases = {
        "tail": (lambda connection: None, [MARKER]),
        "version": (lambda connection: set_meta(connection, "derived_index_version", "1"), []),
        "no-position": (lambda connection: connection.execute("DELETE FROM index_meta WHERE key='sealed_through'"),
                        []),
        "bad-position": (lambda connection: set_meta(connection, "sealed_through", "9999x"), []),
        "negative-position": (lambda connection: set_meta(connection, "sealed_through", "-5"), []),
        "damaged": (reject_tail_delete, []),
    }
    for name, (change, remaining) in cases.items():
        home = root / name
        shutil.copytree(crashed, home)
        with database(home) as connection:
            damage_tail(connection)
            change(connection)
        run("run", home)
        with database(home) as connection:
            connection.execute("DROP TRIGGER IF EXISTS reject_tail")
        check(home, CRASHED + remaining, SEALED)

    # A change from a known section rebuilds only the rows above it: the marker row below it stays
    partial = root / "partial"
    shutil.copytree(history, partial)
    with database(partial) as connection:
        copy_row(connection, 7, MARKER[0])
        copy_row(connection, 10020, 10020)
    run("partial", partial)
    run("run", partial)
    check(partial, BASE + [MARKER], SEALED)

    # A change below the marker row removes it with the rest of the tail
    partial_low = root / "partial-low"
    shutil.copytree(history, partial_low)
    with database(partial_low) as connection:
        copy_row(connection, 7, MARKER[0])
    run("partial-low", partial_low)
    run("run", partial_low)
    check(partial_low, BASE, SEALED)

    # A removed position cannot describe the rows that are added after clear().
    cleared = root / "cleared"
    shutil.copytree(history, cleared)
    run("clear-crash", cleared)
    run("run", cleared)
    check(cleared, BASE, SEALED)

    full = root / "full"
    shutil.copytree(history, full)
    run("full", full)
    check(full, BASE[:3] + [(MARKER[0], "9")], -1)

    # The packer writes the sealed rows again, also when the live rows are wrong.
    reseal = root / "reseal"
    shutil.copytree(history, reseal)
    with database(reseal) as connection:
        set_meta(connection, "sealed_through", "-1")
        connection.execute("DELETE FROM tx_index WHERE section=7")
        copy_row(connection, 9999, 9999)
    for attempt in range(5):
        home = root / f"reseal-race-{attempt}"
        shutil.copytree(reseal, home)
        run("reseal-race", home)
    run("reseal", reseal)
    check(reseal, [(5, "4")] + BASE[1:], SEALED)

    # The position stops before the first section that cannot be read.
    gap = root / "gap"
    run("history-gap", gap)
    run("run", gap)
    check(gap, BASE, 95)
    run("reseal", gap)
    check(gap, [(5, "4")] + BASE[1:], 95)

    # The position stays below a range that the packer passed without a pack.
    late = root / "late"
    run("history-late", late)
    run("late", late)
    check(late, [(9999, "1")], 19)

    sealed = root / "sealed"
    run("seal-crash", sealed)
    with database(sealed) as connection:
        copy_row(connection, 7, MARKER[0])
    run("run", sealed)
    check(sealed, BASE[:3] + [MARKER], SEALED)
print("index tail recovery: ok")
