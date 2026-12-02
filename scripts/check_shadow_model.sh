#!/usr/bin/env bash
# Checks spec/consensus/weighted_voting.qnt. In random runs, the invariants must hold and each
# important state must be reachable. When a rule is turned off, an invariant must fail: in a random
# run, or in an exact scenario if a random run does not find the failure.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
QUINT=(npx --yes @informalsystems/quint@0.32.0)
JOBS="${JOBS:-$(nproc)}"
STEPS="${STEPS:-50}"
# Random runs in total for an invariant that must hold, and the limit for a violation that must exist.
SAMPLES="${SAMPLES:-300000}"
SEARCH_SAMPLES="${SEARCH_SAMPLES:-300000}"
# Run only the checks with a name that matches this expression.
ONLY="${ONLY:-.}"

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT
tr -d '\r' < "$ROOT_DIR/spec/consensus/weighted_voting.qnt" > "$WORK_DIR/base.qnt"
cd "$WORK_DIR"
failed=0

# Prints "violated", "holds", or "error". Each process has its own seed, and a violation stops the
# processes that did not start yet.
simulate() { # spec, invariant, samples
    rm -f run_*.txt
    local batches=$((JOBS * 4))
    local per_batch=$(($3 / batches + 1))
    seq 1 "$batches" | xargs -P "$JOBS" -I{} bash -c '
        grep -qs "\[violation\]" run_*.txt && exit 0
        "${@:5}" run "$1" --main=weighted_voting --invariant="$2" --max-steps="$3" \
            --max-samples="$4" --seed="0x5eed{}" --verbosity=1 > "run_{}.txt" 2>&1 || true
    ' _ "$1" "$2" "$STEPS" "$per_batch" "${QUINT[@]}"
    if grep -qs '\[violation\]' run_*.txt; then
        echo violated
    elif [[ $(grep -ls 'No violation found' run_*.txt | wc -l) -eq $batches ]]; then
        echo holds
    else
        echo error
    fi
}

expect() { # name, expected result, spec, invariant
    [[ "$1 $4" =~ $ONLY ]] || return 0
    local samples=$SAMPLES started=$SECONDS result
    if [[ $2 == violated ]]; then
        samples=$SEARCH_SAMPLES
    fi
    result=$(simulate "$3" "$4" "$samples")
    if [[ $result == "$2" ]]; then
        echo "ok    $1: $4 $result ($((SECONDS - started)) s)"
    else
        echo "FAIL  $1: $4 $result, expected $2 ($((SECONDS - started)) s)"
        failed=1
    fi
}

# Changes one or more rules with sed. The changed model must still pass the type check.
change() { # sed expression
    sed -E -e "$1" base.qnt > changed.qnt
    if cmp -s base.qnt changed.qnt || ! "${QUINT[@]}" typecheck changed.qnt > /dev/null 2>&1; then
        echo "FAIL  the change has no effect or is not valid: $1"
        failed=1
        return 1
    fi
}

turned_off() { # name, sed expression, invariant
    if change "$2"; then
        expect "without: $1" violated changed.qnt "$3"
    fi
}

# A scenario must make a conflict without its rules. With all rules, it must stop for the given
# reason: QNT508 is "no conflict at the end", and QNT513 is "a step is not possible".
scenario() { # name, sed expression, test, reason
    [[ "$1 $3" =~ $ONLY ]] || return 0
    if ! change "$2"; then
        return 0
    fi
    "${QUINT[@]}" test base.qnt --main=weighted_voting --match="^$3\$" > base.txt 2>&1 || true
    if "${QUINT[@]}" test changed.qnt --main=weighted_voting --match="^$3\$" > changed.txt 2>&1         && grep -q '1 passing' changed.txt && grep -q "$4" base.txt; then
        echo "ok    without: $1: $3 makes a conflict"
    else
        echo "FAIL  without: $1: $3"
        failed=1
    fi
}

"${QUINT[@]}" typecheck base.qnt > /dev/null

for invariant in noConflict noHonestFault leaderCanContinue; do
    expect "all rules" holds base.qnt "$invariant"
done
for state in neverFinal neverFinalAfterGap neverDifferentHighest neverBlockAfterLast neverSecondEpochFinal; do
    expect "reachable" violated base.qnt "$state"
done

IGNORE_HIGHEST='s/timedOut\(epoch, view - 1, viewIn\(epoch, parent\)\),/timedOut(epoch, view - 1, MAX_VIEW),/'
NO_LOCK='/RULE lock$/d'

scenario "consecutive views" '/RULE consecutive views/d' branchesInTurnsTest QNT508
scenario "lock and highest parent" "$NO_LOCK; $IGNORE_HIGHEST" oldParentTest QNT513
scenario "weighted quorum"     's/^.*RULE weighted quorum.*$/    total > 0 and 3 * (group.filter(v => WEIGHTS.get(epoch).get(v) > 0).size() + FAULTY_COUNT) > 2 * 7/'     countedQuorumTest QNT513
scenario "no block after the last block"     's/^.*RULE no block after the last block.*$/    id == GENESIS or block(id).height <= 9/'     blockAfterLastTest QNT508
scenario "epoch starts from a final block"     's/^.*RULE epoch starts from a final block.*$/    certified(id),/' unfinishedEpochTest QNT513

turned_off "one vote in a view" '/RULE one vote in a view/d' noHonestFault
turned_off "lock at a vote"     "s/lock: max\(old.lock, lockFrom.*RULE lock at a vote/lock: old.lock,/; $IGNORE_HIGHEST" noHonestFault
turned_off "saved votes" '/SAVE vote/s/.*/      disk'"'"' = disk,/' noHonestFault
turned_off "no vote after a timeout" '/RULE no vote after a timeout/s/.*/      memory.get(v)/' leaderCanContinue

# The lock and the highest parent are independent. One of them is sufficient for safety.
if change "$NO_LOCK"; then
    expect "only the highest parent" holds changed.qnt noConflict
fi
if change "$IGNORE_HIGHEST"; then
    expect "only the lock" holds changed.qnt noConflict
    expect "only the lock" violated changed.qnt neverLockRefusesVote
fi

if [[ $failed -ne 0 ]]; then
    echo "RESULT: FAIL"
    exit 1
fi
echo "RESULT: PASS"
