#!/usr/bin/env bash
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
source_file="$here/shadow_soak.sh"
WORK=$(mktemp -d)
trap 'rm -rf -- "$WORK"' EXIT
export TZ=UTC

eval "$(sed -n '/^finality_age_s() {$/,/^}$/p' "$source_file")"
gate="$(sed -n '/^    if \[ "\$MAX_FINALITY_GAP_S" -gt 0 \]; then$/,/^    fi$/p' "$source_file")"

gnu_date=false
if command date --version >/dev/null 2>&1; then
    gnu_date=true
fi

parse_date() {
    if $gnu_date; then
        command date -d "$1" "$2"
    elif [[ "$1" == *" yesterday" ]]; then
        command date -j -v-1d -f '%Y-%m-%d %H:%M:%S' "${1% yesterday}" "$2"
    else
        command date -j -f '%Y-%m-%d %H:%M:%S' "$1" "$2"
    fi
}

date() {
    if [ "$1" = '+%s %F' ]; then
        local calls timestamp
        calls=$(cat "$WORK/clock-calls")
        echo "$((calls + 1))" > "$WORK/clock-calls"
        if [ "$calls" -eq 0 ]; then
            timestamp="$first_clock"
        else
            timestamp="$later_clock"
        fi
        printf '%s %s\n' "$(parse_date "$timestamp" +%s)" "${timestamp% *}"
    else
        [ "$1" = '-d' ]
        parse_date "$2" "$3"
    fi
}

log() { printf '%s\n' "$*"; }
is_dead() { return 1; }

expect_equal() {
    if [ "$1" != "$2" ]; then
        printf 'Expected %s. Got %s.\n' "$2" "$1" >&2
        exit 1
    fi
}

NODE_COUNT=20
MAX_FINALITY_GAP_S=120
first_clock='2026-12-29 23:59:59'
later_clock='2026-12-30 00:00:00'
echo 0 > "$WORK/clock-calls"

for index in $(seq 0 19); do
    timestamp=00:00:00
    [ "$index" -ne 0 ] || timestamp=23:59:59
    printf '%s.900 [Shadow] Finalized height 1 at Dag section 25020\n' "$timestamp" > "$WORK/node-$index.log"
done
verdict=pass
eval "$gate"
expect_equal "$verdict" pass
expect_equal "$(cat "$WORK/clock-calls")" 20

expect_equal "$(finality_age_s 23:59:59)" 1
expect_equal "$(finality_age_s 23:58:00)" "$MAX_FINALITY_GAP_S"
expect_equal "$(finality_age_s 23:57:59)" 121

printf '%s\n' '23:57:59.000 [Shadow] Finalized height 1 at Dag section 25020' > "$WORK/node-19.log"
eval "$gate" > "$WORK/gate.log"
expect_equal "$verdict" finality-gap
grep -Fq '121s before the end of the hold' "$WORK/gate.log"

printf '%s\n' 'missing or malformed finality' > "$WORK/node-19.log"
verdict=pass
eval "$gate" > "$WORK/gate.log"
expect_equal "$verdict" finality-gap
grep -Fq 'finality timestamp is missing' "$WORK/gate.log"

echo 'PASS: fresh 20-node audit across midnight, previous-day age, exact cutoff, stale and missing nodes'
