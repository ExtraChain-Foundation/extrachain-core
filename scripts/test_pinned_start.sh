#!/usr/bin/env bash
set -Eeuo pipefail

fail() {
    printf 'PIN SMOKE FAIL: %s\n' "$*" >&2
    exit 1
}

self=$(readlink -f -- "${BASH_SOURCE[0]}")
if [[ ${1:-} != --in-private-netns ]]; then
    [[ $# == 0 ]] || fail "usage: $self"
    exec unshare -Urn -- bash "$self" --in-private-netns "$(readlink /proc/self/ns/net)"
fi
[[ $# == 2 && $(readlink /proc/self/ns/net) != "$2" ]] || fail "private network namespace required"
[[ $(ip -o link show | wc -l) == 1 ]] || fail "only loopback may be present"
ip link set lo up

# Only synthetic, stopped fixture data is supported. Preserve logs on failure.
logs=$(realpath -- "${PIN_TEST_OUTPUT:?set the existing test output directory}")
node=$(realpath -- "${PIN_TEST_NODE:?set the pinned extrachain-node-run path}")
prepare=$(realpath -- "${PIN_TEST_BUNDLE:?set the fixture extrachain-shadow-bundle path}")
seed=$(realpath -- "${PIN_TEST_SEED:?set the funded stand seed directory}")
start=$(realpath -- "${EXTRACHAIN_PINNED_START_FIXTURE:?set the matching test start path}")
hash_file="${start%.*}.hash"
[[ $logs != "$seed" && $logs != "$seed/"* ]] || fail "output must be outside the seed"
[[ -x $node ]] || fail "missing pinned test runner $node"
[[ -x $prepare ]] || fail "missing fixture preparation tool $prepare"
[[ -d $seed && -s $start && -s $hash_file ]] || fail "missing smoke-test fixture"
[[ -z $(find "$seed" -type l -print -quit) ]] || fail "unexpected symlink in the seed fixture"
hash=$(<"$hash_file")
[[ $hash =~ ^[0-9a-f]{64}$ ]] || fail "invalid fixture hash"

work=$(mktemp -d -- "$logs/pin-peer-test.XXXXXXXX")
server_pid=
printf 'PIN SMOKE logs: %s\n' "$work"

cleanup() {
    if [[ -n $server_pid ]]; then
        kill -TERM "$server_pid" 2>/dev/null || true
        for ((check = 0; check < 150; ++check)); do
            kill -0 "$server_pid" 2>/dev/null || break
            sleep 0.1
        done
        kill -KILL "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'printf "PIN SMOKE command failed at line %s. Evidence: %s\n" "$LINENO" "$work" >&2' ERR

mkdir -- "$work/home" "$work/server"
cd -- "$work"
isolated_env=(env -i "PATH=$PATH" "HOME=$work/home" LANG=C LC_ALL=C)
cp -a --reflink=auto -- "$seed/." "$work/server/"
timeout --kill-after=5 180 "${isolated_env[@]}" "$prepare" --prepare "$work/server" seed \
    > "$work/prepare.log" 2>&1 || fail "cannot prepare Full server. See $work/prepare.log"
mkdir -p -- "$work/server/consensus"
cp -- "$start" "$work/server/consensus/start.msgpack"

server_ip=127.0.0.1
server_port=29130
"${isolated_env[@]}" "EXC_BIND_IP=$server_ip" "$node" serve "$work/server" "$server_port" \
    > "$work/server.log" 2>&1 &
server_pid=$!
deadline=$((SECONDS + 120))
until grep -Fq '[node-run] serving from' "$work/server.log"; do
    kill -0 "$server_pid" 2>/dev/null || fail "Full server exited. See $work/server.log"
    ((SECONDS < deadline)) || fail "Full server startup timed out. See $work/server.log"
    sleep 0.25
done

run_client() {
    local role=$1 phase=$2 peer=$3 host=$4 port=$5
    local output="$work/$role-$phase.log"
    timeout --kill-after=5 200 "${isolated_env[@]}" "EXC_BIND_IP=$host" \
        "$node" pin-client "$work/$role" "$role" "$peer" "$port" "$server_port" \
        > "$output" 2>&1 || fail "$role $phase failed. See $output"
    grep -Eq "\[node-run\] pinned start ready phase=$phase mode=$role network=[0-9a-f]{40} hash=$hash$" \
        "$output" || fail "$role $phase did not confirm the expected pin. See $output"
    cmp -- "$start" "$work/$role/consensus/start.msgpack" || fail "$role $phase document differs from the fixture"
}

run_client light fetch "$server_ip" 127.0.0.2 29131
run_client full fetch "$server_ip" 127.0.0.3 29132
for role in light full; do
    grep -Fq 'Installed the pinned network start from a peer' "$work/$role-fetch.log" \
        || fail "$role did not log WebSocket installation. See $work/$role-fetch.log"
done

kill -TERM "$server_pid"
deadline=$((SECONDS + 20))
while kill -0 "$server_pid" 2>/dev/null; do
    ((SECONDS < deadline)) || fail "Full server did not stop. See $work/server.log"
    sleep 0.1
done
wait "$server_pid" || fail "Full server did not shut down cleanly. See $work/server.log"
server_pid=
run_client light reopen - 127.0.0.2 29131
run_client full reopen - 127.0.0.3 29132
printf 'PIN SMOKE PASS: Light and Full fetched the pinned start over WebSocket and reopened it offline. Logs: %s\n' "$work"
