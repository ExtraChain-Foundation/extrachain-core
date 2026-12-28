# Reserve rotation experiments

The normal build keeps its existing quorum rule. Optional committee rules below are for isolated, fresh networks. Build every voting node and verifier on a given test network with the same options. Never change quorum modes on a running network.

## Two-fault configuration

Enable `EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION`, `EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION` and `EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION`. Leave `EXTRACHAIN_EXPERIMENTAL_PREAPPROVED` and `EXTRACHAIN_EXPERIMENTAL_FLEX_QUORUM` off. The latter is an earlier comparison mode. Its six-of-ten rule assumes at most one Byzantine voter.

Use one ExC of starting stake per participant and the 7500/5049 seat parameters. After bootstrap the two-fault experiment gives each qualified participant one vote and selects 7 to 11 voters. Nodes derive candidates from finalized activity, stake and storage records. The next committee already committed by the preceding epoch takes effect before a newly selected replacement can vote. A timeout alone cannot install a reserve.

For N voters both Prepare and Timeout require Q = floor((N + 2) / 2) + 1 votes. Two quorums share at least three voters. The argument assumes at most two Byzantine identities in each active committee, persistent honest voting state and an agreed start. It does not establish independence of operators, safety of arbitrary membership changes or protection against stake splitting.

| Voters | Votes required | Maximum total silent voters |
| ---: | ---: | ---: |
| 7 | 5 | 2 |
| 8 | 6 | 2 |
| 9 | 6 | 3 |
| 10 | 7 | 3 |
| 11 | 7 | 4 |

An eleven-voter committee can tolerate four simultaneous losses only if the other seven cooperate. With ten voters, six survivors must wait for another voter. A group of seven can finalize a smaller committee before a later loss. An inactive standby cannot replace a missing vote in a decision that has yet to reach quorum.

When fewer than seven eligible candidates remain, the previous set can carry forward if its stake and key bindings still hold. This preserves existing authority and does not create new evidence of storage. Invalid bindings, missing stake or an oversized carried set at the end of bootstrap can stop rotation. A committee that temporarily shrinks below eleven no longer tolerates any four additional losses.

## Storage recovery

Storage readiness is an optional peer notification. It contributes no proven storage. When checks exceed the budget, the scheduler uses finalized failures to space extra assignments and chooses a checker deterministically. Ordinary VRF checks remain available. Different finalized snapshots can lead to different assignments. Local scheduling does not impose a new consensus validity rule on attestations.

## Verification

Build `extrachain-two-fault-rotation` and `extrachain-storage-checks` in the experimental test build and run CTest with `-R '^(two-fault-rotation|storage-checks)$'`. The rotation suite checks signed Prepare and Timeout decisions for every four-loss subset of ten and eleven voters, quorum intersection, staged loss and standby promotion. Use the normal build for the general small-committee test fixtures. Some use fewer than seven members or stake amounts below one ExC.

Use the combined DAG and DFS validation procedure in [STAND.md](STAND.md). For overlapping outages, record both current and scheduled sets, the active votes still reachable, the finality height at each node, and the time to regain voting weight. Check stopped finality proofs at matching heights and compare epoch histories before declaring convergence. A matching chain height alone does not establish restored voting weight.

These experiments do not constitute release acceptance. Follow [TESTING.md](TESTING.md) for the full release criteria.
