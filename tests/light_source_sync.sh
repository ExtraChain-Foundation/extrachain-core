#!/usr/bin/env bash
# A Full node synchronizes the complete chain from a Light peer that is its only peer.
#
#   tests/light_source_sync.sh [SEED_DIR] [PORT]
#
# The Light peer serves a copy of the seed. The Full node starts empty, gets the
# sections as file sections, and must end with the same audited balance snapshot
# as the seed and a consistent control chain.

set -u

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
BUILD_DIR="${EXTRACHAIN_TEST_BUILD:-$SCRIPT_DIR/build}"
NODE_RUN="$BUILD_DIR/extrachain-node-run"
DAG_AUDIT="$BUILD_DIR/extrachain-dag-audit"
SEED="${1:-/tmp/gen-25k}"
PORT="${2:-17693}"
WORK="${EXTRACHAIN_TEST_WORK:-/tmp/exc-light-source-sync}"
PIDS=()

cleanup() {
    for pid in "${PIDS[@]}"; do kill "$pid" 2>/dev/null; done
    sleep 1
    for pid in "${PIDS[@]}"; do kill -9 "$pid" 2>/dev/null; done
}
trap cleanup EXIT

fail() {
    printf 'FAIL: %s\n' "$1"
    printf 'stand data: %s\n' "$WORK"
    exit 1
}

range_last() { [ -f "$1/dag/range" ] && sed -n 's/.*"last":"\([0-9]*\)".*/\1/p' "$1/dag/range"; }
snapshot() { sed -n 's/.*balance cache: section=\([^ ]*\).*hash=\([^ ]*\).*/\1:\2/p' "$1"; }

[ -x "$NODE_RUN" ] || fail "node runner is absent: $NODE_RUN"
[ -x "$DAG_AUDIT" ] || fail "DAG audit tool is absent: $DAG_AUDIT"
[ -d "$SEED/dag" ] || fail "seed DAG is absent: $SEED"

TARGET="$(range_last "$SEED")"
[ -n "$TARGET" ] || fail "seed range is absent"
rm -rf "$WORK"
mkdir -p "$WORK/light" "$WORK/full/data"
cp -R "$SEED" "$WORK/light/data"
cp -R "$SEED" "$WORK/reference"

printf '=== Light peer serves %s sections (port %s) ===\n' "$TARGET" "$PORT"
( cd "$WORK/light" && exec "$NODE_RUN" serve-light data "$PORT" ) >"$WORK/light/console.log" 2>&1 &
PIDS+=("$!")
for _ in $(seq 1 90); do
    grep -q "serving from" "$WORK/light/console.log" && break
    sleep 1
done
grep -q "serving from" "$WORK/light/console.log" || fail "the Light peer did not start"

printf '=== Full node joins the Light peer only ===\n'
( cd "$WORK/full" && exec "$NODE_RUN" join data 127.0.0.1 "$TARGET" "$((PORT + 1))" "$PORT" ) \
    >"$WORK/full/console.log" 2>&1
grep -q "REACHED target $TARGET" "$WORK/full/console.log" || {
    tail -20 "$WORK/full/console.log"
    fail "the Full node did not reach section $TARGET from the Light peer"
}
cleanup
PIDS=()

printf '=== audit the Full node against the seed ===\n'
"$DAG_AUDIT" "$WORK/reference" seed >"$WORK/audit-seed.log" 2>&1 || {
    tail -20 "$WORK/audit-seed.log"
    fail "the seed audit failed"
}
"$DAG_AUDIT" "$WORK/full/data" joiner >"$WORK/audit-full.log" 2>&1 || {
    tail -20 "$WORK/audit-full.log"
    fail "the Full node audit failed"
}
grep -E '^\[(1/2|3)\]' "$WORK/audit-full.log"
SEED_SNAPSHOT="$(snapshot "$WORK/audit-seed.log")"
FULL_SNAPSHOT="$(snapshot "$WORK/audit-full.log")"
[ -n "$SEED_SNAPSHOT" ] && [ "$SEED_SNAPSHOT" = "$FULL_SNAPSHOT" ] \
    || fail "balance snapshots differ: seed=$SEED_SNAPSHOT full=$FULL_SNAPSHOT"
printf 'PASS: the Full node synchronized %s sections from a Light peer (snapshot %s)\n' "$TARGET" "$FULL_SNAPSHOT"
