#!/usr/bin/env bash
# Our diagnostic variant of tests/shadow_multi_process.sh.
#
# Differences from the upstream scenario, each one earned by a failed run:
#   * intents are spread over SENDERS nodes instead of all coming from node 0,
#     so a single sender never exceeds maximum_nonce_gap / maximum_sender_intents (64);
#   * the run ends as soon as every node reports its intents finalized, instead of
#     always burning the full window — with a generous deadline for Debug builds;
#   * InvalidRoot, lost quorum and stalled voting are failures in their own right,
#     reported with the evidence rather than hidden behind "one or more nodes failed";
#   * every run keeps its work directory and prints a per-node summary table.
#
# usage: shadow_soak.sh [seed] [base-port]
# env:   EXC_SHADOW_SENDERS      how many nodes submit intents      (default 4)
#        EXC_SHADOW_PER_SENDER   intents per submitting node        (default 32)
#        EXC_SHADOW_STREAM_PER_S each submitting node goes on with this many transfers a second to the end of
#                                the run (default 0)
#        EXC_SHADOW_RUN_SECONDS  per-node run window                (default 240)
#        EXC_SHADOW_DEADLINE_S   harness deadline for the committee (default 300)
#        EXC_SHADOW_HOLD_S       keep a passed committee alive this long (default 0)
#        EXC_SHADOW_MAX_FINALITY_GAP_S at the end of the hold, the last finality of each
#                                live node must be at most this old (default 0: no check)
#        EXC_SHADOW_EPOCH_END_LEAD_MS ("1000 600 1400") during the hold, node 0 sends one
#                                transfer this many ms before the end of each epoch, the
#                                values in turn; the run logs the requests in the last block
#                                of each epoch (default empty: no such transfers); node 0
#                                must not be in EXC_SHADOW_CLOCK_SKEW
#        EXC_SHADOW_EPOCH_MS     epoch duration of the start document (default 1 hour, from 10 s)
#        EXC_SHADOW_MINING_EPOCH_MS  how often the storage providers prove for a reward (default 30 s); the
#                                reward of an epoch grows with it
#        EXC_SHADOW_CHECK_ROUND_MS storage check round (default half an epoch, 1 to 30 minutes)
#        EXC_SHADOW_BOOTSTRAP_EPOCHS epochs with weight from stake alone (default 24)
#        EXC_SHADOW_ALLOWED_DEAD this many committee nodes may die (chaos kills) and the
#                                run still passes on the survivors (default 0)
#        EXC_SHADOW_VECTOR_ROWS  every node also publishes an ExDFS vector with this many
#                                rows; the run passes only if every row reaches every node
#        EXC_SHADOW_VECTOR_CROSS every node also appends this many rows to every OTHER
#                                node's vector (multi-writer); audited together
#        EXC_SHADOW_VECTOR_PAYLOAD_BYTES pad each owner row to this many bytes (default 0)
#        EXC_SHADOW_VECTOR_MIN_BYTES minimum total payload bytes per replicated vector
#        EXC_SHADOW_LOAD_SECONDS publication window after DAG load (default 300)
#        EXC_SHADOW_RECOVERY_SECONDS recovery window after publication (default 60, max 3600)
#        EXC_SHADOW_DFS_BYTES    every node also publishes an ExDFS file of this size;
#                                the run passes only if it reaches every node (default 0)
#        EXC_SHADOW_DFS_MODE     "full" puts the committee's ExDFS into Full mode (pull
#                                every Known payload); default is the core's Light
#        EXC_SHADOW_REMOVE_AFTER_S every node also publishes a small file and removes it
#                                this many seconds later; the run passes only if every
#                                node ends with the row Removed and no payload on disk
#        EXC_SHADOW_CAPTURE_AUDIT_CRASH save GDB dumps from offline verifiers (default 0)
#        EXC_SHADOW_OLD_BIN      an older extrachain-node-run; together with
#        EXC_SHADOW_OLD_INDEXES  ("3 5") those committee nodes run it instead of the
#                                fresh build, for protocol compatibility runs
#        EXC_SHADOW_CLOCK_SKEW   ("3:+10 5:-8") those committee nodes see their wall clock
#                                shifted by that many seconds through libfaketime
#                                (EXC_FAKETIME_LIB); monotonic time stays real

set -u

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
REPO_DIR="$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)"
CORE_TESTS="${EXC_CORE_TESTS:-$REPO_DIR/tests}"
BUILD_DIR="${EXTRACHAIN_TEST_BUILD:-$CORE_TESTS/build}"
SEED="${1:-/tmp/gen-shadow-seed}"
BASE_PORT="${2:-17840}"
SENDERS="${EXC_SHADOW_SENDERS:-4}"
PER_SENDER="${EXC_SHADOW_PER_SENDER:-32}"
WAVES="${EXC_SHADOW_WAVES:-1}"
if ! [[ "$WAVES" =~ ^[1-9][0-9]{0,2}$ ]] || [ "$WAVES" -gt 256 ]; then
    printf "Invalid EXC_SHADOW_WAVES: expected 1..256\n" >&2
    exit 64
fi
RUN_SECONDS="${EXC_SHADOW_RUN_SECONDS:-240}"
RECOVERY_SECONDS="${EXC_SHADOW_RECOVERY_SECONDS:-60}"
if [ -n "${EXC_SHADOW_MINING_TEST+x}" ] && [ "$EXC_SHADOW_MINING_TEST" != 1 ]; then
    printf 'Invalid EXC_SHADOW_MINING_TEST: expected 1 when set\n' >&2
    exit 64
fi
FAKETIME_LIB="${EXC_FAKETIME_LIB:-/usr/lib/x86_64-linux-gnu/faketime/libfaketimeMT.so.1}"
for skew in ${EXC_SHADOW_CLOCK_SKEW:-}; do
    if ! [[ "$skew" =~ ^[0-9]+:[+-][0-9]+$ ]] || [ ! -f "$FAKETIME_LIB" ]; then
        printf 'Invalid EXC_SHADOW_CLOCK_SKEW %s or missing %s\n' "$skew" "$FAKETIME_LIB" >&2
        exit 64
    fi
done
if ! [[ "$RECOVERY_SECONDS" =~ ^[1-9][0-9]{0,3}$ ]] || [ "$RECOVERY_SECONDS" -gt 3600 ]; then
    printf 'Invalid EXC_SHADOW_RECOVERY_SECONDS: expected 1..3600\n' >&2
    exit 64
fi
# The harness must outlive the nodes' own window, otherwise their scheduled exit
# races our deadline and a normal end-of-run looks like a crash.
DEADLINE_S="${EXC_SHADOW_DEADLINE_S:-$((RUN_SECONDS + 120))}"
# Nodes 0..COMMITTEE_SIZE-1 have a stake; the others, if present, observe.
COMMITTEE_SIZE="${EXC_SHADOW_COMMITTEE_SIZE:-7}"
export EXC_SHADOW_COMMITTEE_SIZE="$COMMITTEE_SIZE"
NODE_COUNT="${EXC_SHADOW_NODE_COUNT:-$COMMITTEE_SIZE}"
DFS_BYTES="${EXC_SHADOW_DFS_BYTES:-0}"
export EXC_DFS_BYTES="$DFS_BYTES"
VECTOR_ROWS="${EXC_SHADOW_VECTOR_ROWS:-0}"
export EXC_DFS_VECTOR_ROWS="$VECTOR_ROWS"
export EXC_DFS_VECTOR_PAYLOAD_BYTES="${EXC_SHADOW_VECTOR_PAYLOAD_BYTES:-0}"
VECTOR_MIN_BYTES="${EXC_SHADOW_VECTOR_MIN_BYTES:-0}"
HISTORY_ROWS="${EXC_SHADOW_HISTORY_ROWS:-0}"
export EXC_DFS_HISTORY_ROWS="$HISTORY_ROWS"
# Multi-writer: every node appends this many rows to every other node's vector.
VECTOR_CROSS="${EXC_SHADOW_VECTOR_CROSS:-0}"
export EXC_DFS_VECTOR_CROSS="$VECTOR_CROSS"
REMOVE_AFTER="${EXC_SHADOW_REMOVE_AFTER_S:-0}"
export EXC_DFS_REMOVE_AFTER_S="$REMOVE_AFTER"
# "full" makes every committee node pull Known payloads (storage-node behaviour);
# default keeps the ExDFS Light mode the core hard-codes.
export EXC_DFS_MODE="${EXC_SHADOW_DFS_MODE:-light}"
ALLOWED_DEAD="${EXC_SHADOW_ALLOWED_DEAD:-0}"
MAX_FINALITY_GAP_S="${EXC_SHADOW_MAX_FINALITY_GAP_S:-0}"
case "$MAX_FINALITY_GAP_S" in
    ""|*[!0-9]*) printf 'Invalid EXC_SHADOW_MAX_FINALITY_GAP_S: expected seconds\n' >&2; exit 2 ;;
esac
read -r -a EPOCH_END_LEADS <<< "${EXC_SHADOW_EPOCH_END_LEAD_MS:-}"
for lead in "${EPOCH_END_LEADS[@]}"; do
    if ! [[ "$lead" =~ ^[1-9][0-9]{0,4}$ ]] || [ "$lead" -gt 30000 ]; then
        printf 'Invalid EXC_SHADOW_EPOCH_END_LEAD_MS: expected values of 1..30000 ms\n' >&2
        exit 2
    fi
done
# Nodes found dead when the watch loop ends (chaos kills); set once, before cleanup.
DEAD_NODES=""
is_dead() { case " $DEAD_NODES " in *" $1 "*) return 0 ;; esac; return 1; }
# A node restarted by the fault controller in the same home writes its new pid to
# barrier/pid-<index>; that process is the node from then on.
node_pid() { if [ -f "$BARRIER/pid-$1" ]; then cat "$BARRIER/pid-$1"; else echo "${PIDS[$1]}"; fi; }
restarted() { [ -f "$BARRIER/pid-$1" ]; }

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum < "$1" | cut -d' ' -f1
    else shasum -a 256 < "$1" | cut -d' ' -f1; fi
}

offline_verify() {
    local core="$1"
    shift
    if [ "${EXC_SHADOW_CAPTURE_AUDIT_CRASH:-0}" = 1 ]; then
        python3 "$SCRIPT_DIR/shadow_crash_capture.py" --core "$core" -- "$@"
    else
        "$@"
    fi
}

# One line per published file: "<publisher index> <owner> <file id> <size>".
dfs_published() {
    for index in $(seq 0 $((NODE_COUNT - 1))); do
        # A file whose publisher died may never have reached anyone: not required.
        is_dead "$index" && continue
        sed -E "s/$(printf '\033')\[[0-9;]*m//g" "$WORK/node-$index.log" 2>/dev/null \
            | sed -n "s/.*\[node-run\] DFS stored owner=\([0-9a-f]*\) file_id=\([0-9a-f]*\) size=\([0-9]*\).*/$index \1 \2 \3/p"
    done
}

# Catalog state of one row, read through a SQLite backup snapshot.
# Prints the numeric state (0 = Removed) or "none".
dirs_state() {
    python3 - "$1" "$2" "$3" <<'PYDIRS'
import sqlite3, sys
try:
    source = sqlite3.connect(f"file:{sys.argv[1]}?mode=ro", uri=True)
    snapshot = sqlite3.connect(":memory:")
    source.backup(snapshot)
    source.close()
    row = snapshot.execute("select state from ActorsFiles where owner_id = ? and file_id = ?",
                           (sys.argv[2], sys.argv[3])).fetchone()
    print(row[0] if row else "none")
except Exception:
    print("error")
PYDIRS
}

# Status of one vector row (by the "id" primary field), through the backup API.
# Prints the status value or "none".
vector_row_status() {
    python3 - "$1" "$2" <<'PYROW'
import sqlite3, sys
try:
    source = sqlite3.connect(f"file:{sys.argv[1]}?mode=ro", uri=True)
    snapshot = sqlite3.connect(":memory:")
    source.backup(snapshot)
    source.close()
    row = snapshot.execute("select status from Vector where id = ?", (sys.argv[2],)).fetchone()
    print(row[0] if row else "none")
except Exception:
    print("error")
PYROW
}

# One line per doomed file: "<publisher index> <owner> <file id>".
dfs_doomed() {
    for index in $(seq 0 $((NODE_COUNT - 1))); do
        is_dead "$index" && continue
        sed -n "s/.*\[node-run\] DFS doomed owner=\([0-9a-f]*\) file_id=\([0-9a-f]*\).*/$index \1 \2/p" \
            "$WORK/node-$index.log" 2>/dev/null
    done
}

# Removal audit: every doomed file must be a tombstone (state Removed) with no
# payload on every live node, and its owner must have logged the removal.
remove_audit() {
    local report="$1" complete=1 doomed total expected_publishers
    doomed="$(dfs_doomed)"
    total="$(printf '%s\n' "$doomed" | grep -c .)"
    [ "$total" -gt 0 ] || { [ "$report" = 1 ] && echo "removed: no doomed files published"; return 1; }
    expected_publishers=$((NODE_COUNT - $(wc -w <<<"$DEAD_NODES")))
    [ "$total" -eq "$expected_publishers" ] || complete=0
    for index in $(seq 0 $((NODE_COUNT - 1))); do
        if is_dead "$index"; then
            [ "$report" = 1 ] && printf 'removed: node %s died during the run; not audited\n' "$index"
            continue
        fi
        local gone=0 publisher owner file_id state payload
        while read -r publisher owner file_id; do
            [ -n "$file_id" ] || continue
            state="$(dirs_state "${NODE_HOMES[$index]}/dfs/.dirs" "$owner" "$file_id")"
            payload="${NODE_HOMES[$index]}/dfs/$owner/$file_id"
            [ "$state" = "0" ] && [ ! -f "$payload" ] && gone=$((gone + 1))
        done <<<"$doomed"
        [ "$gone" -eq "$total" ] || complete=0
        # Vector row 0 of every published vector must be a tombstone here as well.
        local rows_gone=0 rows_total=0 vpublisher vowner vfile
        while read -r vpublisher vowner vfile; do
            [ -n "$vfile" ] || continue
            rows_total=$((rows_total + 1))
            [ "$(vector_row_status "${NODE_HOMES[$index]}/dfs/$vowner/$vfile" "${vowner}:soak_vector_${vpublisher}_0")" = "0" ] \
                && rows_gone=$((rows_gone + 1))
        done <<<"$(vectors_published)"
        [ "$rows_gone" -eq "$rows_total" ] || complete=0
        [ "$report" = 1 ] && printf 'removed: node %s has %s/%s file tombstones without payload, %s/%s vector row tombstones\n' \
            "$index" "$gone" "$total" "$rows_gone" "$rows_total"
    done
    [ "$complete" -eq 1 ]
}

# One line per published vector: "<publisher index> <owner> <file id>".
vectors_published() {
    for index in $(seq 0 $((NODE_COUNT - 1))); do
        is_dead "$index" && continue
        sed -n "s/.*\\[node-run\\] DFS vector owner=\\([0-9a-f]*\\) file_id=\\([0-9a-f]*\\).*/$index \\1 \\2/p" \
            "$WORK/node-$index.log" 2>/dev/null
    done
}

history_audit() {
    [ "$HISTORY_ROWS" -eq 0 ] && return 0
    if [ "$1" = 1 ]; then
        python3 "$SCRIPT_DIR/shadow_history_audit.py" "$WORK" "$NODE_COUNT" "$HISTORY_ROWS" "$DEAD_NODES"
    else
        python3 "$SCRIPT_DIR/shadow_history_audit.py" "$WORK" "$NODE_COUNT" "$HISTORY_ROWS" "$DEAD_NODES" >/dev/null
    fi
}

vector_audit() {
    local report="$1"
    [ "$VECTOR_ROWS" -eq 0 ] && return 0
    if [ "$report" = 1 ]; then
        python3 "$SCRIPT_DIR/shadow_vector_audit.py" "$WORK" "$NODE_COUNT" "$VECTOR_ROWS" "$VECTOR_CROSS" "$DEAD_NODES" "$VECTOR_MIN_BYTES" "$SENDERS"
    else
        python3 "$SCRIPT_DIR/shadow_vector_audit.py" "$WORK" "$NODE_COUNT" "$VECTOR_ROWS" "$VECTOR_CROSS" "$DEAD_NODES" "$VECTOR_MIN_BYTES" "$SENDERS" >/dev/null
    fi
}

# ExDFS replication audit: every file a committee node published has to sit on
# every node byte for byte. With report=1 prints one line per node; returns 0
# only when the mesh is complete. A corrupt copy counts separately from a
# missing one — they point at different code.
dfs_audit() {
    local report="$1" complete=1 published total expected_publishers
    published="$(dfs_published)"
    total="$(printf '%s\n' "$published" | grep -c .)"
    if [ "$total" -eq 0 ]; then
        [ "$DFS_BYTES" -eq 0 ] && return 0
        [ "$report" = 1 ] && echo "dfs: no node published a file"
        return 1
    fi
    expected_publishers=$((NODE_COUNT - $(wc -w <<<"$DEAD_NODES")))
    [ "$DFS_BYTES" -eq 0 ] || [ "$total" -eq "$expected_publishers" ] || complete=0
    for index in $(seq 0 $((NODE_COUNT - 1))); do
        if is_dead "$index"; then
            [ "$report" = 1 ] && printf 'dfs: node %s died during the run; not audited\n' "$index"
            continue
        fi
        local have=0 corrupt=0 publisher owner file_id size src dst
        while read -r publisher owner file_id size; do
            [ -n "$file_id" ] || continue
            src="${NODE_HOMES[$publisher]}/dfs/$owner/$file_id"
            dst="${NODE_HOMES[$index]}/dfs/$owner/$file_id"
            # The reference is a copy taken from the publisher while it still had the
            # file: under payload-wipe chaos the publisher's own copy can be gone at
            # audit time, and comparing against a missing file called every intact
            # copy corrupt.
            mkdir -p "$WORK/ref"
            if [ ! -f "$WORK/ref/$file_id" ] && [ -f "$src" ] \
               && [ "$(wc -c < "$src" | tr -d ' ')" = "$size" ]; then
                cp "$src" "$WORK/ref/$file_id"
            fi
            [ -f "$WORK/ref/$file_id" ] && src="$WORK/ref/$file_id"
            [ -f "$dst" ] || continue
            if [ "$(wc -c < "$dst" | tr -d ' ')" = "$size" ] && [ "$(sha256_of "$dst")" = "$(sha256_of "$src")" ]; then
                have=$((have + 1))
            else
                corrupt=$((corrupt + 1))
            fi
        done <<<"$published"
        [ "$have" -eq "$total" ] || complete=0
        if [ "$report" = 1 ]; then
            printf 'dfs: node %s has %s/%s files' "$index" "$have" "$total"
            [ "$corrupt" -gt 0 ] && printf ' (%s corrupt)' "$corrupt"
            printf '\n'
        fi
    done
    [ "$complete" -eq 1 ]
}

WORK="${EXC_SHADOW_WORK:-$(mktemp -d /tmp/exc-shadow-soak-XXXXXX)}"
mkdir -p "$WORK"
SYNC_WORK="$WORK/bootstrap"
NODE_RUN="$BUILD_DIR/extrachain-node-run"
BUNDLE="$BUILD_DIR/extrachain-shadow-bundle"
DAG_AUDIT="$BUILD_DIR/extrachain-dag-audit"
SHADOW_VERIFY="$SCRIPT_DIR/shadow_verify.py"
BARRIER="$WORK/barrier"
# The nodes of a stand keep their voting records with the stand, not in the home folder
export EXTRACHAIN_VOTING_GUARD_DIR="${EXTRACHAIN_VOTING_GUARD_DIR:-$WORK/voting-guards}"
PIDS=()

cleanup_pid() {
    local index="$1" pid home
    pid="$(node_pid "$index")" || return 1
    [[ "$pid" =~ ^[1-9][0-9]*$ && "$pid" != 1 ]] || return 1
    if restarted "$index" && [ -d /proc ]; then
        home="$SYNC_WORK/client$index"
        [ "$index" -eq 0 ] && home="$SYNC_WORK/server"
        # The controller writes the replacement PID. It can exit before this cleanup runs.
        [[ "/proc/$pid/cwd" -ef "$home/data" || "/proc/$pid/cwd" -ef "$home" ]] || return 1
    fi
    printf '%s\n' "$pid"
}

cleanup() {
    [ "${#PIDS[@]}" -eq 0 ] && return 0
    local index pid
    local stopping=()
    for index in "${!PIDS[@]}"; do
        pid="$(cleanup_pid "$index")" || continue
        stopping[$index]="$pid"
        kill "$pid" 2>/dev/null || true
    done
    local deadline=$(( $(date +%s) + 15 ))
    local alive=1
    while [ "$alive" -eq 1 ] && [ "$(date +%s)" -lt "$deadline" ]; do
        alive=0
        for index in "${!stopping[@]}"; do
            pid="${stopping[$index]}"
            if [ "$(cleanup_pid "$index")" = "$pid" ] && kill -0 "$pid" 2>/dev/null; then
                alive=1
            fi
        done
        [ "$alive" -eq 1 ] && sleep 1
    done
    for index in "${!stopping[@]}"; do
        pid="${stopping[$index]}"
        if [ "$(cleanup_pid "$index")" = "$pid" ] && kill -0 "$pid" 2>/dev/null; then
            kill -9 "$pid" 2>/dev/null || true
        fi
    done
    for pid in "${PIDS[@]}"; do wait "$pid" 2>/dev/null || true; done
    PIDS=()
}
trap cleanup EXIT

log()  { printf '%s %s\n' "$(date +%H:%M:%S)" "$*"; }

finality_age_s() {
    local last="$1" now today yesterday at
    [[ "$last" =~ ^[0-9]{2}:[0-9]{2}:[0-9]{2}$ ]] || return 1
    # Sample the clock after reading this node's log and anchor both dates to that sample.
    read -r now today < <(date '+%s %F') || return 1
    at="$(date -d "$today $last" +%s 2>/dev/null)" || return 1
    if [ "$at" -gt "$now" ]; then
        yesterday="$(date -d "$today 12:00:00 yesterday" +%F)" || return 1
        at="$(date -d "$yesterday $last" +%s 2>/dev/null)" || return 1
    fi
    printf '%s\n' "$((now - at))"
}
fail() {
    printf 'FAIL: %s\n' "$1" >&2
    summary >&2
    printf 'stand data: %s\n' "$WORK" >&2
    exit 1
}

# How far a node actually got. The periodic counter sample stops the moment a
# node hangs or shuts down, so its last line under-reports; the engine's own
# "Finalized height N" log is written per finalization and never goes stale.
# Take whichever of the two is further along.
finalized_height() {
    local log="$WORK/node-$1.log"
    [ -f "$log" ] || return 0
    local sampled logged
    sampled="$(grep 'committee node=' "$log" 2>/dev/null \
        | tail -1 | sed -n 's/.*finalized=\([0-9]*\).*/\1/p')"
    logged="$(sed -n 's/.*\[Shadow\] Finalized height \([0-9]*\) .*/\1/p' "$log" 2>/dev/null | tail -1)"
    printf '%s\n' "$sampled" "$logged" | grep -E '^[0-9]+$' | sort -n | tail -1
}

# Per-node picture of the last reported counters — the first thing worth seeing
# whether the run passed or failed.
summary() {
    printf '\n%-5s %-6s %-7s %-6s %-6s %-9s %-9s %s\n' \
        node conns peers props votes timeouts certs finalized
    for index in $(seq 0 $((NODE_COUNT - 1))); do
        local line
        # NOT tail -1: the last sample is taken while the node is already tearing
        # down, so it reports conns=0 and reads as an isolated node. Take the last
        # line that still had peers — that is the working state we want to see.
        line="$(grep 'committee node=' "$WORK/node-$index.log" 2>/dev/null \
                | grep -v 'conns=0 ' | tail -1)"
        [ -n "$line" ] || line="$(grep 'committee node=' "$WORK/node-$index.log" 2>/dev/null | tail -1)"
        [ -n "$line" ] || { printf '%-5s (no counters reported)\n' "$index"; continue; }
        printf '%-5s %-6s %-7s %-6s %-6s %-9s %-9s %s\n' "$index" \
            "$(sed -n 's/.*conns=\([0-9-]*\).*/\1/p'         <<<"$line")" \
            "$(sed -n 's/.*shadow_peers=\([0-9]*\).*/\1/p'   <<<"$line")" \
            "$(sed -n 's/.*proposals=\([0-9]*\).*/\1/p'      <<<"$line")" \
            "$(sed -n 's/.*votes=\([0-9]*\).*/\1/p'          <<<"$line")" \
            "$(sed -n 's/.*timeouts=\([0-9]*\).*/\1/p'       <<<"$line")" \
            "$(sed -n 's/.*certificates=\([0-9]*\).*/\1/p'   <<<"$line")" \
            "$(finalized_height "$index")"
    done
    printf '\n'
    local roots
    roots="$(grep -ho 'rejected with error [0-9]*' "$WORK"/node-*.log 2>/dev/null | sort | uniq -c | sort -rn)"
    [ -n "$roots" ] && printf 'proposal rejections:\n%s\n\n' "$roots"
    return 0
}

[ -x "$NODE_RUN" ] || fail "node runner is absent: $NODE_RUN"
[ -x "$BUNDLE" ]   || fail "Shadow bundle tool is absent: $BUNDLE"
[ -x "$DAG_AUDIT" ] || fail "DAG audit tool is absent: $DAG_AUDIT"
[ -f "$SHADOW_VERIFY" ] || fail "cross-node verifier is absent: $SHADOW_VERIFY"
[ -d "$SEED/dag" ] || fail "seed DAG is absent: $SEED"
[[ "$COMMITTEE_SIZE" =~ ^[0-9]+$ ]] && [ "$COMMITTEE_SIZE" -ge 4 ] && [ "$COMMITTEE_SIZE" -le 19 ] \
    || fail "COMMITTEE_SIZE must be 4..19 (one loopback address and port per node)"
[ "$NODE_COUNT" -ge "$COMMITTEE_SIZE" ] && [ "$NODE_COUNT" -le $((COMMITTEE_SIZE + 64)) ] \
    || fail "NODE_COUNT must be COMMITTEE_SIZE to COMMITTEE_SIZE + 64"
[ "$SENDERS" -ge 1 ] && [ "$SENDERS" -le "$NODE_COUNT" ] || fail "SENDERS must be 1..$NODE_COUNT"
[ "$PER_SENDER" -le 64 ] || fail "PER_SENDER above 64 hits maximum_nonce_gap; use more senders instead"

if command -v lsof >/dev/null 2>&1; then
    for port in $(seq "$BASE_PORT" $((BASE_PORT + 20 + NODE_COUNT))); do
        lsof -ti "tcp:$port" >/dev/null 2>&1 && fail "port $port is still busy"
    done
fi

NODE_HOMES=("$SYNC_WORK/server/data")
for index in $(seq 1 $((NODE_COUNT - 1))); do NODE_HOMES+=("$SYNC_WORK/client$index/data"); done
if [ -n "${EXC_SHADOW_PREPARED_FIXTURE:-}" ]; then
    python3 - "$EXC_SHADOW_PREPARED_FIXTURE" "$SYNC_WORK" <<'PYFIXTURE' || fail "prepared fixture restoration failed"
from pathlib import Path
import json, shutil, sys
fixture, destination = map(Path, sys.argv[1:])
if json.loads((fixture / 'fixture.json').read_text())['bootstrap_path'] != str(destination.resolve()):
    raise SystemExit('The fixture must use its original absolute path for profile login')
shutil.copytree(fixture / 'bootstrap', destination)
PYFIXTURE
    log "=== restored prepared committee fixture ==="
else
log "=== bootstrap $NODE_COUNT nodes from $SEED ==="
EXTRACHAIN_TEST_BUILD="$BUILD_DIR" \
EXTRACHAIN_TEST_WORK="$SYNC_WORK" \
EXTRACHAIN_TEST_DFS_BYTES="${EXTRACHAIN_TEST_DFS_BYTES:-1048576}" \
    bash "$CORE_TESTS/multi_console_sync.sh" "$SEED" "$((NODE_COUNT - 1))" "$BASE_PORT" >"$WORK/bootstrap.log" 2>&1 \
    || { tail -30 "$WORK/bootstrap.log" >&2; fail "DAG and ExDFS bootstrap failed"; }

# multi_console_sync's cleanup kills its nodes but does not wait for them, and the
# seed's data directory is still open while the server shuts down. Running the
# ceremony's --prepare on it in that window fails (1 in ~170 cycles), so wait
# for the server to be gone first.
for _ in $(seq 1 30); do
    ps -eo args --no-headers | grep -q "[e]xtrachain-node-run serve data $BASE_PORT " || break
    sleep 1
done

log "=== Shadow ceremony ==="
PREPARED=""
for index in $(seq 0 $((NODE_COUNT - 1))); do
    role="joiner"; [ "$index" -eq 0 ] && role="seed"
    prepared="$("$BUNDLE" --prepare "${NODE_HOMES[$index]}" "$role" 2>&1)" \
        || { printf '%s\n' "$prepared" >&2; fail "transition preparation failed for node $index"; }
    marker="$(sed -n 's/.*prepared network=\([^ ]*\) boundary=\([^ ]*\).*/\1:\2/p' <<<"$prepared")"
    [ -n "$marker" ] || fail "node $index did not report its transition boundary"
    if [ -z "$PREPARED" ]; then PREPARED="$marker"
    elif [ "$PREPARED" != "$marker" ]; then fail "node $index has a different transition boundary"; fi
    # Each participant signs its record with the system account of its node; an observer has none.
    if [ "$index" -lt "$COMMITTEE_SIZE" ]; then
        "$BUNDLE" --participant "${NODE_HOMES[$index]}" "$role" >"$WORK/participant-$index.log" 2>&1 \
            || fail "the participant record of node $index was not made"
    fi
done
"$BUNDLE" "${NODE_HOMES[0]}" "${NODE_HOMES[@]:0:$COMMITTEE_SIZE}" >"$WORK/bundle.log" 2>&1 \
    || { tail -40 "$WORK/bundle.log" >&2; fail "Shadow bundle creation failed"; }
for ((index = COMMITTEE_SIZE; index < NODE_COUNT; ++index)); do
    mkdir -p "${NODE_HOMES[$index]}/consensus"
    cp "${NODE_HOMES[0]}/consensus/start.msgpack" "${NODE_HOMES[$index]}/consensus/"
done
log "boundary=$PREPARED start=$(sed -n 's/.*start=\([0-9a-f]*\).*/\1/p' "$WORK/bundle.log")"

fi
if [ -n "${EXC_SHADOW_SAVE_FIXTURE:-}" ]; then
    python3 - "$EXC_SHADOW_SAVE_FIXTURE" "$SYNC_WORK" <<'PYFIXTURE' || fail "prepared fixture creation failed"
from pathlib import Path
import json, shutil, sys
fixture, source = map(Path, sys.argv[1:])
fixture.mkdir(parents=True, exist_ok=False)
shutil.copytree(source, fixture / 'bootstrap')
(fixture / 'fixture.json').write_text(json.dumps({'bootstrap_path': str(source.resolve())}) + '\n')
PYFIXTURE
fi

# Spreading intents keeps every sender under maximum_sender_intents, and gives the
# state machine several independent nonce sequences to interleave — which is the
# condition the state_commitment defect is expected to need.
TOTAL_INTENTS=$((SENDERS * PER_SENDER * WAVES))
log "=== committee: $SENDERS senders x $PER_SENDER intents x $WAVES waves = $TOTAL_INTENTS ==="
mkdir -p "$BARRIER"
# In the seed only node 0's actor holds funds, so with several senders node 0
# must first transfer to the other senders' actors; EXC_FUND_NODES drives the
# funding phase inside node-run (node 0 funds, listed senders wait for the
# "funded" barrier marker before submitting their own load).
FUND_NODES=""
if [ "${EXC_SHADOW_FUND:-1}" = "1" ] && [ "$SENDERS" -gt 1 ]; then
    FUND_NODES="$(seq 1 $((SENDERS - 1)) | paste -sd, -)"
    log "funding phase: node 0 pre-funds nodes $FUND_NODES"
elif [ "$SENDERS" -gt 1 ]; then
    log "negative mode: senders 1..$((SENDERS - 1)) stay unfunded, expecting eviction"
fi
for index in $(seq 0 $((NODE_COUNT - 1))); do
    if [ "$index" -eq 0 ]; then parent="$SYNC_WORK/server"; role="seed"
    else parent="$SYNC_WORK/client$index"; role="joiner"; fi
    intents=0
    [ "$index" -lt "$SENDERS" ] && intents="$PER_SENDER"
    port=$((BASE_PORT + 20 + index))
    (
        cd "$parent" || exit 73
        # Mixed-version committee: EXC_SHADOW_OLD_INDEXES lists node indexes that run
        # EXC_SHADOW_OLD_BIN instead of the fresh build (protocol compatibility runs).
        node_bin="$NODE_RUN"
        case " ${EXC_SHADOW_OLD_INDEXES:-} " in
            *" $index "*) [ -n "${EXC_SHADOW_OLD_BIN:-}" ] && node_bin="$EXC_SHADOW_OLD_BIN" ;;
        esac
        for skew in ${EXC_SHADOW_CLOCK_SKEW:-}; do
            [ "${skew%%:*}" = "$index" ] || continue
            export LD_PRELOAD="$FAKETIME_LIB" FAKETIME="${skew#*:}" DONT_FAKE_MONOTONIC=1
        done
        [ "$index" -eq 0 ] && [ "${#EPOCH_END_LEADS[@]}" -gt 0 ] && export EXC_EPOCH_END_REQUESTS=1
        EXC_DEBUG_LOG=1 EXC_BIND_IP="127.0.0.$((index + 1))" EXC_FUND_NODES="$FUND_NODES" \
            exec "$node_bin" committee data "$role" "$index" "$port" "$((BASE_PORT + 20))" "$NODE_COUNT" \
                 "$intents" "$RUN_SECONDS" "$BARRIER" 1 1
    ) >"$WORK/node-$index.log" 2>&1 &
    PIDS+=("$!")
    printf '%s\n' "$!" > "$BARRIER/initial-pid-$index"
    sleep 1
done

barrier_deadline=$(( $(date +%s) + 75 ))
while [ "$(find "$BARRIER" -maxdepth 1 -type f -name 'node-*' | wc -l)" -ne "$NODE_COUNT" ]; do
    [ "$(date +%s)" -ge "$barrier_deadline" ] && fail "the committee did not reach the start barrier"
    sleep 1
done
if [ "${EXC_SHADOW_EXTERNAL_CONTROL:-0}" = "1" ]; then
    touch "$BARRIER/committee-ready"
    control_deadline=$(( $(date +%s) + 60 ))
    while [ ! -f "$BARRIER/controller-ready" ]; do
        [ "$(date +%s)" -ge "$control_deadline" ] && fail "external controller did not become ready"
        sleep 0.1
    done
fi
touch "$BARRIER/go"
# Use the same elapsed clock as shadow_endurance.py even if the guest wall clock steps.
monotonic_seconds() { python3 -S -c 'import time; print(int(time.monotonic()))'; }

committee_started=$(monotonic_seconds)
log "committee started, deadline ${DEADLINE_S}s"

# Watch instead of blocking on wait(): the interesting outcomes (all intents
# finalized / InvalidRoot / voting stalled) are all visible while the nodes run.
deadline=$(( committee_started + DEADLINE_S ))
verdict=""
while :; do
    done_nodes=0
    for index in $(seq 0 $((SENDERS - 1))); do
        # A restarted sender lost its submission list with the old process and
        # can never report its own receipts; it is judged by convergence instead.
        if grep -q "finalized intents=$PER_SENDER" "$WORK/node-$index.log" 2>/dev/null || restarted "$index"; then
            done_nodes=$((done_nodes + 1))
        fi
    done
    controller_done=1
    if [ "${EXC_SHADOW_EXTERNAL_CONTROL:-0}" = "1" ] && [ ! -f "$BARRIER/faults-done" ]; then
        controller_done=0
    fi
    if [ "$done_nodes" -eq "$SENDERS" ] && [ "$controller_done" -eq 1 ] \
       && [ "$(( $(monotonic_seconds) - committee_started ))" -ge "${EXC_SHADOW_MIN_RUNTIME_S:-0}" ]; then
        verdict="pass"
        break
    fi
    # Chaos kills: a run passes on the survivors when every sender that has not
    # finalized is dead and no more than ALLOWED_DEAD of them died.
    if [ "$ALLOWED_DEAD" -gt 0 ] && [ "$controller_done" -eq 1 ] \
       && [ "$(( $(monotonic_seconds) - committee_started ))" -ge "${EXC_SHADOW_MIN_RUNTIME_S:-0}" ]; then
        dead_senders=0; unfinished_alive=0
        for index in $(seq 0 $((SENDERS - 1))); do
            grep -q "finalized intents=$PER_SENDER" "$WORK/node-$index.log" 2>/dev/null && continue
            if kill -0 "$(node_pid "$index")" 2>/dev/null; then unfinished_alive=1; else dead_senders=$((dead_senders + 1)); fi
        done
        if [ "$unfinished_alive" -eq 0 ] && [ "$dead_senders" -le "$ALLOWED_DEAD" ]; then verdict="pass"; break; fi
    fi
    # Negative mode: unfunded senders can never finalize; the pass condition is
    # that node 0 finishes its load anyway and the poison intents were evicted.
    if [ "${EXC_SHADOW_FUND:-1}" != "1" ] && [ "$SENDERS" -gt 1 ]; then
        evictions="$(grep -ch "Evicted .* unprovable intents" "$WORK"/node-*.log 2>/dev/null \
                     | awk '{s+=$1} END {print s+0}')"
        if grep -q "finalized intents=$PER_SENDER" "$WORK/node-0.log" 2>/dev/null \
           && [ "$evictions" -ge 1 ]; then verdict="pass-negative"; break; fi
    fi

    # A single InvalidRoot could still be transient, so give the network a grace
    # period to recover from it. Bailing on the first one would hide whether the
    # rejection loop is self-healing — which is exactly what we need to know.
    rejects="$(grep -ch "rejected with error 11\|Leader batch validation failed: 11" "$WORK"/node-*.log 2>/dev/null \
               | awk '{s+=$1} END {print s+0}')"
    if [ "$rejects" -ge 50 ]; then verdict="invalid-root"; break; fi
    alive=0
    for index in $(seq 0 $((NODE_COUNT - 1))); do kill -0 "$(node_pid "$index")" 2>/dev/null && alive=$((alive + 1)); done
    if [ "$alive" -eq 0 ]; then verdict="exited"; break; fi
    if [ "$(monotonic_seconds)" -ge "$deadline" ]; then verdict="deadline"; break; fi
    sleep 5
done

RESTARTED_NODES=""
for index in $(seq 0 $((NODE_COUNT - 1))); do
    restarted "$index" && RESTARTED_NODES="$RESTARTED_NODES$index "
    kill -0 "$(node_pid "$index")" 2>/dev/null || DEAD_NODES="$DEAD_NODES$index "
done
[ -n "$RESTARTED_NODES" ] && log "note: node(s) $RESTARTED_NODES were restarted during the run and are audited as members"
if [ -n "$DEAD_NODES" ]; then
    if [ "$(printf '%s' "$DEAD_NODES" | wc -w)" -le "$ALLOWED_DEAD" ]; then
        log "note: node(s) $DEAD_NODES died during the run (allowed); the survivors are audited"
    else
        log "node(s) $DEAD_NODES died during the run"
        verdict="unexpected-death"
    fi
fi

# Publication and cross-writes must finish before the recovery audit starts.
if { [ "$verdict" = "pass" ] || [ "$verdict" = "pass-negative" ]; } \
   && { [ "$VECTOR_ROWS" -gt 0 ] || [ "$DFS_BYTES" -gt 0 ] || [ "$HISTORY_ROWS" -gt 0 ]; }; then
    load_deadline=$(( $(monotonic_seconds) + ${EXC_SHADOW_LOAD_SECONDS:-300} ))
    [ "$load_deadline" -le "$deadline" ] || load_deadline="$deadline"
    while :; do
        loaded=1
        for index in $(seq 0 $((NODE_COUNT - 1))); do
            is_dead "$index" && continue
            if ! kill -0 "$(node_pid "$index")" 2>/dev/null; then
                verdict="unexpected-death"
                break
            fi
            [ -f "$BARRIER/loaded-$index" ] || loaded=0
        done
        [ "$verdict" != "unexpected-death" ] || break
        if [ "$loaded" -eq 1 ]; then
            log "all surviving nodes finished load; checking replication"
            break
        fi
        if [ "$(monotonic_seconds)" -ge "$load_deadline" ]; then
            verdict="load-incomplete"
            break
        fi
        sleep 1
    done
fi

# A receipt proves that the submitting node applied the checkpoint. Other nodes
# can still be importing the same certified height. Keep the committee alive
# until all nodes retain the agreed checkpoint. Without a recorded checkpoint,
# require equal current finalized counts before the stopped-data audits.
if [ "$verdict" = "pass" ] || [ "$verdict" = "pass-negative" ]; then
    convergence_deadline=$(( $(monotonic_seconds) + RECOVERY_SECONDS ))
    if [ "${EXC_SHADOW_EXTERNAL_CONTROL:-0}" = "1" ]; then
        # Fault recovery uses the remaining portion of its total 300-second budget.
        convergence_deadline="$deadline"
    fi
    [ "$convergence_deadline" -le "$deadline" ] || convergence_deadline="$deadline"
    while :; do
        converged=1
        if [ -n "${EXC_SHADOW_CHECKPOINT:-}" ]; then
            EXC_VERIFY_SKIP="$DEAD_NODES" python3 "$SHADOW_VERIFY" "$WORK" \
                --checkpoint "$EXC_SHADOW_CHECKPOINT" --checkpoint-only \
                > "$WORK/live-checkpoint.log" 2>&1 || converged=0
        else
            # Without a recorded common checkpoint, current finalized counts must agree.
            reference=""
            for index in $(seq 0 $((NODE_COUNT - 1))); do
                is_dead "$index" && continue
                node_finalized="$(finalized_height "$index")"
                [ -n "$node_finalized" ] || { converged=0; continue; }
                [ -n "$reference" ] || reference="$node_finalized"
                [ "$node_finalized" = "$reference" ] || converged=0
            done
            [ -n "$reference" ] || converged=0
        fi
        if [ "${EXC_SHADOW_MINING_TEST:-0}" = 1 ]; then
            for index in $(seq 0 $((NODE_COUNT - 1))); do
                is_dead "$index" && continue
                grep -q 'native payout section=' "$WORK/node-$index.log" || converged=0
            done
        fi
        if [ "$converged" -eq 1 ]; then
            # The consensus checkpoint does not prove that ExDFS replication is complete.
            if dfs_audit 0 && vector_audit 0 && history_audit 0; then
                if [ "$verdict" != "pass" ] || [ -z "${EXC_SHADOW_RECEIPTS_PYTHON:-}" ]; then
                    break
                fi
                "$EXC_SHADOW_RECEIPTS_PYTHON" "$SCRIPT_DIR/shadow_receipts.py" "$WORK" \
                    --nodes "$NODE_COUNT" --expected "$TOTAL_INTENTS" > "$WORK/live-receipts.json" 2>&1 && break
            fi
        fi
        if [ "$(monotonic_seconds)" -ge "$convergence_deadline" ]; then
            # Name the thing that is actually still missing at the deadline.
            verdict="convergence"
            [ "$converged" -eq 1 ] && verdict="dfs-incomplete"
            break
        fi
        sleep 1
    done
fi

# Optional hold: keep the converged committee serving for a while so an outside
# node can join it live (see shadow_live_join.sh). On a fast host the whole load
# finalizes in seconds, so without this there is nothing left to join.
if [ "$verdict" = "pass" ] && [ "${EXC_SHADOW_HOLD_S:-0}" -gt 0 ]; then
    log "holding the committee for ${EXC_SHADOW_HOLD_S}s"
    # Lets a chaos agent leave a quiet tail before the final audits.
    hold_until=$(( $(date +%s) + EXC_SHADOW_HOLD_S ))
    echo "$hold_until" > "$BARRIER/hold-until"
    if [ "${#EPOCH_END_LEADS[@]}" -eq 0 ]; then
        sleep "$EXC_SHADOW_HOLD_S"
    else
        epoch_start_ms="$(sed -n 's/.* start_time_ms=\([0-9]*\).*/\1/p' "$WORK/bundle.log")"
        epoch_ms="$(sed -n 's/.* epoch_ms=\([0-9]*\).*/\1/p' "$WORK/bundle.log")"
        [ -n "$epoch_start_ms" ] && [ -n "$epoch_ms" ] || fail "the bundle did not report the epoch times"
        epoch=1 planned=0
        plan_epoch_end_request() {
            local lead="${EPOCH_END_LEADS[$((planned % ${#EPOCH_END_LEADS[@]}))]}"
            local at_ms=$((epoch_start_ms + epoch_ms - lead))
            if [ "$at_ms" -le "$(date +%s%3N)" ]; then
                log "epoch $epoch: its end is before the hold, no transfer"
                return
            fi
            printf '%s' "$at_ms" > "$BARRIER/epoch-end-request.tmp"
            mv "$BARRIER/epoch-end-request.tmp" "$BARRIER/epoch-end-request"
            planned=$((planned + 1))
            log "epoch $epoch: node 0 sends a transfer ${lead} ms before the end ($(date -d "@$((at_ms / 1000))" +%T))"
        }
        plan_epoch_end_request
        while [ "$(date +%s)" -lt "$hold_until" ]; do
            # The next epoch starts at the block time of the last block of the epoch before it
            started="$(grep -a '\[Shadow\] Started epoch' "$WORK/node-0.log" 2>/dev/null | tail -1 \
                | sed -E 's/.*Started epoch ([0-9]+) at height ([0-9]+).*/\1 \2/')"
            if [[ "$started" =~ ^([0-9]+)\ ([0-9]+)$ ]] && [ "${BASH_REMATCH[1]}" -gt "$epoch" ]; then
                next_epoch="${BASH_REMATCH[1]}" first_height="${BASH_REMATCH[2]}"
                last_time="$(grep -a "\[Shadow\] Finalized height $((first_height - 1)) at .* block time" \
                    "$WORK/node-0.log" | tail -1 | sed -E 's/.*block time ([0-9]+).*/\1/')"
                if [[ "$last_time" =~ ^[0-9]+$ ]]; then
                    epoch="$next_epoch" epoch_start_ms="$last_time"
                    plan_epoch_end_request
                fi
            fi
            sleep 5
        done
        # The last block of an epoch is the height before the first height of the next one
        empty=0
        while read -r next_epoch first_height; do
            [ "$first_height" -gt 1 ] || continue
            last_block=$((first_height - 1))
            requests="$(grep -ah "\[Shadow\] Proposed height $last_block view" "$WORK"/node-*.log \
                | sed -E 's/.*view ([0-9]+) .* ([0-9]+) intents.*/\1 \2/' | sort -n | tail -1 | cut -d' ' -f2)"
            [ "$requests" = 0 ] && empty=$((empty + 1))
            log "epoch $((next_epoch - 1)): the last block $last_block was proposed with ${requests:-unknown} requests"
        done < <(grep -a '\[Shadow\] Started epoch' "$WORK/node-0.log" \
            | sed -E 's/.*Started epoch ([0-9]+) at height ([0-9]+).*/\1 \2/')
        log "epoch end transfers: $(grep -ac 'epoch end request .* hash=' "$WORK/node-0.log") sent," \
            "$(grep -ac 'epoch end request .* missed' "$WORK/node-0.log") missed; empty last blocks: $empty"
    fi
    # The transfers can all be final before a stop: an idle network still makes heights for the StakeActive
    # requests, and a stand once passed with no height in the last two hours of its hold
    if [ "$MAX_FINALITY_GAP_S" -gt 0 ]; then
        for index in $(seq 0 $((NODE_COUNT - 1))); do
            is_dead "$index" && continue
            last="$(grep -a '\[Shadow\] Finalized height' "$WORK/node-$index.log" 2>/dev/null | tail -1 \
                | sed -E 's/\x1b\[[0-9;]*m//g' | cut -c1-8)"
            if ! age="$(finality_age_s "$last")"; then
                log "node $index: finality timestamp is ${last:-missing}"
                verdict="finality-gap"
            elif [ "$age" -gt "$MAX_FINALITY_GAP_S" ]; then
                log "node $index: the last finality is $last, ${age}s before the end of the hold"
                verdict="finality-gap"
            fi
        done
    fi
fi

# A stack from a live node is worth more than the same node killed — this is how
# the ABBA deadlock was found. Take it before the processes go away.
# Not for dfs-incomplete: the committee is healthy there, and attaching gdb to
# seven nodes stops them for minutes — the counters then show a stall that the
# sampler itself caused.
if [ "$verdict" != "pass" ] && [ "$verdict" != "pass-negative" ] && [ "$verdict" != "dfs-incomplete" ]; then
    if command -v sample >/dev/null 2>&1; then
        for pid in "${PIDS[@]}"; do
            kill -0 "$pid" 2>/dev/null && sample "$pid" 3 -f "$WORK/sample-$pid.txt" >/dev/null 2>&1 &
        done
        wait
    elif command -v gdb >/dev/null 2>&1; then
        for pid in "${PIDS[@]}"; do
            kill -0 "$pid" 2>/dev/null \
                && gdb -batch -p "$pid" -ex "thread apply all bt" > "$WORK/sample-$pid.txt" 2>&1 &
        done
        wait
    else
        printf 'no stack sampler (sample/gdb) on this host: %s\n' "$WORK" >&2
    fi
fi
cleanup

if [ "$verdict" = "pass" ] || [ "$verdict" = "pass-negative" ]; then
    # Nodes are killed one after another, so the last one alive can still commit a
    # checkpoint or two. Comparing snapshot POSITIONS across nodes therefore fails on
    # a perfectly good run. What must agree is the CONTENT at a shared section: group
    # the snapshots by section and require one hash per section.
    declare -A SNAPSHOT_HASH=() SNAPSHOT_OWNER=()
    declare -A MINING_HASH=()
    for index in $(seq 0 $((NODE_COUNT - 1))); do
        role="joiner"; [ "$index" -eq 0 ] && role="seed"
        offline_verify "$WORK/audit-$index.core" "$DAG_AUDIT" "${NODE_HOMES[$index]}" "$role" >"$WORK/audit-$index.log" 2>&1 \
            || { tail -60 "$WORK/audit-$index.log" >&2; fail "DAG or balance audit failed for node $index"; }
        snapshot="$(sed -n 's/.*balance cache: section=\([^ ]*\).*hash=\([^ ]*\).*/\1:\2/p' \
                    "$WORK/audit-$index.log")"
        [ -n "$snapshot" ] || fail "node $index did not report a balance snapshot"
        section="${snapshot%%:*}"
        hash="${snapshot#*:}"
        if [ -n "${SNAPSHOT_HASH[$section]:-}" ] && [ "${SNAPSHOT_HASH[$section]}" != "$hash" ]; then
            printf 'node %s and node %s disagree at section %s: %s vs %s\n' \
                "${SNAPSHOT_OWNER[$section]}" "$index" "$section" \
                "${SNAPSHOT_HASH[$section]}" "$hash" >&2
            fail "nodes disagree on the balance snapshot at section $section"
        fi
        SNAPSHOT_HASH[$section]="$hash"
        SNAPSHOT_OWNER[$section]="$index"
        if [ "${EXC_SHADOW_MINING_TEST:-0}" = 1 ]; then
            mining="$(sed -n 's/^mining: section=\([^ ]*\).*root=\([^ ]*\).*/\1:\2/p' "$WORK/audit-$index.log")"
            [ -n "$mining" ] || fail "node $index did not report a mining snapshot"
            section="${mining%%:*}"
            hash="${mining#*:}"
            if [ -n "${MINING_HASH[$section]:-}" ] && [ "${MINING_HASH[$section]}" != "$hash" ]; then
                fail "nodes disagree on mining state at section $section"
            fi
            MINING_HASH[$section]="$hash"
        fi
    done
    if [ "${#SNAPSHOT_HASH[@]}" -gt 1 ]; then
        log "note: nodes stopped at ${#SNAPSHOT_HASH[@]} different snapshot sections (shutdown skew, not a mismatch)"
    fi
    checkpoint_args=()
    if [ -n "${EXC_SHADOW_CHECKPOINT:-}" ]; then
        checkpoint_args=(--checkpoint "$EXC_SHADOW_CHECKPOINT")
    fi
    if [ "${EXC_SHADOW_VERIFY_PRUNED:-0}" = 1 ]; then
        checkpoint_args+=(--history-tool "$BUILD_DIR/extrachain-thin-history")
    fi
    EXC_VERIFY_SKIP="$DEAD_NODES" offline_verify "$WORK/cross-node.core" python3 "$SHADOW_VERIFY" "$WORK" "${checkpoint_args[@]}" >"$WORK/cross-node.log" 2>&1 \
        || { tail -80 "$WORK/cross-node.log" >&2; fail "cross-node content verification failed"; }
fi

if [ "$verdict" = "pass" ] && [ -n "${EXC_SHADOW_RECEIPTS_PYTHON:-}" ]; then
    "$EXC_SHADOW_RECEIPTS_PYTHON" "$SCRIPT_DIR/shadow_receipts.py" "$WORK" \
        --nodes "$NODE_COUNT" --expected "$TOTAL_INTENTS" > "$WORK/durable-receipts.json" 2>&1 \
        || { cat "$WORK/durable-receipts.json" >&2; fail "durable receipts are incomplete or disagree"; }
    if [ "$DFS_BYTES" -gt 0 ]; then
        "$EXC_SHADOW_RECEIPTS_PYTHON" "$SCRIPT_DIR/shadow_artifacts.py" "$WORK" \
            --nodes "$NODE_COUNT" --size "$DFS_BYTES" > "$WORK/deterministic-files.json" 2>&1 \
            || { cat "$WORK/deterministic-files.json" >&2; fail "workload file contents are incomplete or incorrect"; }
    fi
fi

case "$verdict" in
    pass)
        summary
        history_audit 1 || fail "ExDFS history is incomplete after shutdown"
        if [ "$DFS_BYTES" -gt 0 ]; then
            dfs_audit 1 || fail "ExDFS content is incomplete after shutdown"
        fi
        if [ "$VECTOR_ROWS" -gt 0 ]; then
            vector_audit 1 || fail "ExDFS vectors are incomplete after shutdown"
        fi
        if [ "$REMOVE_AFTER" -gt 0 ]; then
            remove_audit 1 || fail "ExDFS removal did not reach every node"
        fi
        if [ -n "$DEAD_NODES" ]; then
            log "PASS (survivors): $done_nodes/$SENDERS senders finalized $PER_SENDER intents each; node(s) $DEAD_NODES died"
        else
            log "PASS: $SENDERS senders finalized $PER_SENDER intents each ($TOTAL_INTENTS total)"
        fi
        printf 'stand data: %s\n' "$WORK"
        ;;
    pass-negative)
        summary
        log "PASS (negative): node 0 finalized $PER_SENDER intents while unfunded senders were evicted"
        grep -h "Evicted .* unprovable intents" "$WORK"/node-*.log 2>/dev/null | head -3
        printf 'stand data: %s\n' "$WORK"
        ;;
    invalid-root)
        printf '\n--- InvalidRoot evidence ---\n' >&2
        grep -h "rejected with error 11" "$WORK"/node-*.log 2>/dev/null | head -5 >&2
        fail "proposals rejected with InvalidRoot (11) — state_commitment divergence"
        ;;
    unexpected-death) fail "more nodes died than the configured limit" ;;
    exited)
        # Nodes leaving on schedule is not a crash — it means finality never came
        # within their window. Say which one it was, they need different fixes.
        fail "nodes finished their ${RUN_SECONDS}s window with $done_nodes/$SENDERS senders finalized" ;;
    deadline) fail "harness deadline reached with $done_nodes/$SENDERS senders finalized" ;;
    load-incomplete) fail "load phases did not finish before the deadline" ;;
    finality-gap) fail "finality stopped during the hold" ;;
    convergence)
        if [ -n "${EXC_SHADOW_CHECKPOINT:-}" ]; then
            fail "committee did not retain the recorded checkpoint before the recovery deadline"
        fi
        fail "committee did not converge on one finalized height before the recovery deadline"
        ;;
    dfs-incomplete)
        dfs_audit 1 >&2
        vector_audit 1 >&2
        history_audit 1 >&2
        fail "ExDFS content did not reach every node before the recovery deadline" ;;
esac
