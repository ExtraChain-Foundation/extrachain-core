# Two-fault release checks

The profile remains experimental. Keep the release blocked while any required evidence
is missing. Record the exact source, dependencies, build profile, binary digests,
network ID, start hash, frozen manifest, report and retained failure evidence for each run.

## Ownership and rotation

Run on stopped data after the normal verifier has authenticated each history. Pass
histories from the same boundary. Supply an independently reviewed JSON object mapping
each validator ID to a stable operator label. Group all accounts under common control.
Keep the registry and output outside the checkout.

```sh
python scripts/committee_audit.py --owners /stand/operators.json --migration \
  /stand/copies/*/data/consensus/epoch-history.msgpack > /stand/ownership.json
```

Exit 0 means the supplied mapping covers all voters and no operator has more than two
seats in any current or scheduled committee. Exit 1 flags incomplete coverage or excess
seats. Exit 2 means invalid inputs, disagreement between histories, or a failed rotation
check. The migration option assumes a 24-epoch bootstrap, twelve participants and a
different standby in epochs 25 and 26. Omit it for other profiles. The final scheduled
committee is excluded from active seat totals and streaks.

The protocol checks distinct validator IDs, actor IDs, node identifiers and keys.
After eligibility checks, voting weight is one per record. These checks do not establish
independent control, distinct storage hardware or independence of storage checkers.
A single operator with three seats exceeds the two-fault assumption even though seven
votes are required among eleven. Even two operators with two seats each can exceed
the assumption together. Require separate evidence for ownership, overlapping storage,
checker relationships and incentives. Compare equal aggregate stake across ownership
groups, seat totals, uninterrupted tenures, standby time and proof outcomes over several
complete rotations. Investigate sustained exclusion of eligible independent operators.

## Release evidence

| Check | Required evidence |
| --- | --- |
| Exit | Seven and eleven voters, concurrent requests, partial replacement, penalties, restart, historical replay and no payout before both sets exclude the account and the evidence period ends. Reject incompatible peers before voting. |
| Finality | One and two faulty participants, partitions across epochs, restart during voting, lost state and rejoin. Compare finalized hashes and scheduled sets at every shared height. A voter without verified voting history must remain offline. |
| Four losses | One continuous eleven-voter run covering all 330 distinct subsets with recovery, identical finalized history and successful stopped audits on all nodes. A coverage marker alone is insufficient. |
| Migration | Keep an untouched stopped backup. Rehearse continuation in isolation at a common final header and DAG boundary. Compare network ID, all balances, nonces, stakes including penalties and pending exits, contract roots and entries, DFS catalog and content. Verify epochs 24–26 and restore the backup before any live switch. |
| Data integrity | Combined DAG and DFS load, cold restart, control repair, missing rows, concurrent vector and dictionary updates, selective replication, SQLite contention, bounded disk exhaustion and recovery. Verify payload bytes and durable receipts even when finality progresses. |
| Build | Full standard CTest with all failures resolved, dedicated two-fault tests, Linux and macOS release builds, macOS sanitizers and reproducible artifacts. |
| Operations | Exercise finality stall alarms, quorum and weight monitoring, key rotation, restore, overload handling, version rollout and rollback. Require independent consensus review. |

Follow [STAND.md](STAND.md) for all acceptance stages and retention. Keep the six-hour
continuous run and final stopped audits. Also record the proposed scale runs separately
at 12 nodes for 6 h, 25 for 24 h, 50 for 48 h, 100 or more for 72 h and independent
public operators for 30 days. Capture throughput, finality p50/p95/p99, CPU, RSS,
traffic, disk growth, catch-up time and weight restoration time.

## Quorum loss

Without quorum, stop finalization. Never reduce the threshold on a timeout. Preserve
voting records and the last authenticated final state on each side. Resume normal
voting only with a valid quorum and reconciled history. Permanent loss remains a
release blocker until recovery authority, checkpoint selection, conflicting history
rejection and retirement of the previous network are specified and independently
reviewed. A backup or matching height alone cannot authorize a new committee.
