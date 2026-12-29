# Reserve rotation experiments

The normal build keeps its existing quorum rule. Optional committee rules below are for isolated test networks. Build every voting node and verifier on a given test network with the same options. Never change quorum modes on a running network.

## CMake build profiles

From the repository root, pass the desired profile to CMake with `-C cmake/profiles/<profile>.cmake`. Each profile explicitly sets the five `EXTRACHAIN_EXPERIMENTAL_` options below. A fresh configure without a profile or experimental options uses the standard defaults.

| Profile | `SAFE_ROTATION` | `RESERVE_ROTATION` | `PREAPPROVED` | `FLEX_QUORUM` | `TWO_FAULT_ROTATION` |
| --- | --- | --- | --- | --- | --- |
| `standard` | OFF | OFF | OFF | OFF | OFF |
| `safe` | ON | OFF | OFF | OFF | OFF |
| `reserve` | ON | ON | OFF | OFF | OFF |
| `preapproved` | ON | ON | ON | OFF | OFF |
| `flex` | ON | ON | ON | ON | OFF |
| `two-fault` | ON | ON | OFF | OFF | ON |

The same profiles work for the library and standalone tests. Example commands use `VCPKG_ROOT` pointing to the vcpkg checkout.

```bash
cmake -S . -B build/core-standard -C cmake/profiles/standard.cmake \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
cmake --build build/core-standard

cmake -S tests -B build/tests-two-fault -C cmake/profiles/two-fault.cmake \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
cmake --build build/tests-two-fault --target extrachain-two-fault-rotation extrachain-storage-checks
ctest --test-dir build/tests-two-fault --output-on-failure -R '^(two-fault-rotation|storage-checks)$'
```

Use a dedicated build directory, network ID and node data directories for each independent experiment. Use the same profile when configuring validators and verifiers for that network. The six-of-ten rule in `flex` assumes at most one Byzantine voter.

## Public clients with a pinned start hash

Use the approved start document once to obtain the canonical commitment with
`extrachain-shadowctl verify-start /path/to/start.msgpack`. Independently compare
`start_document_hash`, network ID, initial committee and activation boundary before
choosing the release pin. A file checksum or a network ID cannot replace this value.

```bash
cmake -S . -B build/public -C cmake/profiles/two-fault.cmake \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DEXTRACHAIN_START_DOCUMENT_HASH="${APPROVED_START_HASH:?missing approved hash}"
```

The pin consists of 64 lowercase hexadecimal characters. Pinned builds leave both
embedded arrays empty. Setting an explicit experimental document simultaneously
is an error. Without either option, existing profiles keep their original defaults.

Seed several independent Full nodes with the approved document. They must activate
consensus and advertise `shadow_start_v1`. A new client still needs reachable peer
addresses. It requests the document directly from one eligible peer at a time,
rotating after an unanswered request. If all copies disappear, new clients wait.
The handshake alone cannot select the public network.

Full and Light clients validate the response, network identity, canonical start
hash and initial validator sets before caching `consensus/start.msgpack` locally.
The document limit is 24 MiB. Keep the local copy for offline restarts. A conflicting
local profile requires investigation and is never automatically replaced.
Full nodes check the legacy DAG boundary during initial activation. Normal epoch
transitions keep the same pin. A new continuation changes the commitment even if
the network ID stays the same. Rehearse that migration separately on stopped copies.

For a pinned tests build, set `EXTRACHAIN_PINNED_START_FIXTURE` to an absolute path
to the matching test document, place the expected hash in a sibling file with
the same stem and the extension `.hash`, and run `ctest -R '^pinned-start$' --output-on-failure`
in the build directory.

## Embed an experimental test network

A SAFE_ROTATION build without a pin or explicit document still needs a start document in the profile.
To build for a specific test network, use the same options and file for the application and tests.
Use an absolute path. Clear the cached path with `-DEXTRACHAIN_EXPERIMENTAL_START_DOCUMENT=`
when returning to profile-only discovery.

```bash
cmake -S tests -B build/testnet -C cmake/profiles/two-fault.cmake \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DEXTRACHAIN_TEST_NETWORK=ON \
  -DEXTRACHAIN_EXPERIMENTAL_START_DOCUMENT=/absolute/path/to/start.msgpack
cmake --build build/testnet --target extrachain-experimental-start
ctest --test-dir build/testnet -R '^experimental-start$' --output-on-failure
```

CMake checks the path and file size. Run the test before distributing the binary to check
decoding, consensus rules, network discovery and the initial validator sets. The embedded
document takes precedence for its network ID. A changed document requires a rebuild.

To keep the same network ID, rehearse a coordinated [continuation](SHADOW_ACTIVATION.md)
on isolated copies first. Stop the old voters at a common final state. Compare the old start
hash, last final header and state, seal the same DAG boundary and verify the continuation
on every node. The new chain starts at height 1. Its continuation carries mining and stake
state. Keep the DAG and identities and compare balances before and after the switch.
Never run both committees on the same live network. The old document supplies the rules,
including bootstrap duration and seat parameters. Each named actor must already have an
eligible stake in the final state. A missing, exiting or penalized stake blocks the switch.

## Two-fault configuration

With twelve equal starting stakes, bootstrap requires eight of twelve votes. After selection,
eleven voters require seven votes and leave one eligible standby if all twelve still qualify.
Exactly eleven eligible participants leave no spare for a planned swap.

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

## Exit and restart in two-fault builds

A voluntary exit excludes the validator from ordinary selection. If at least seven
candidates remain but the committee would shrink, fill vacant seats from still
qualified exiting members in scheduled committee order, up to the previous size
and the applicable committee cap. Missing activity, insufficient storage and
penalties cannot qualify a member for this step. With fewer than seven candidates
the previous committee can continue under the carry rules. An exit alone therefore
does not reduce an eleven-voter committee to ten. The validator must continue to vote while
assigned. Its stake and original keys stay bound. Deposits cannot replace a binding.
The evidence period starts on the first replayed section after the validator has left
both the current and scheduled committees. The account receives the remaining stake
only after that period. A penalty excludes the record from carry. Rotation fails if a
safe committee cannot form without the penalized record.

Replay uses the two committees of the historical epoch. Entries without an exit keep
their previous encoding. Do not mix builds across this rule change. A network that
already finalized exits or penalties under the former rules needs a coordinated
transition and a replay check before deployment.

The vacancy rule changes committee derivation even for earlier two-fault builds
with delayed release. Use an isolated network until coordinated activation and
mixed-version rejection are verified. See [release checks](TWO_FAULT_RELEASE.md).

In SAFE_ROTATION builds a changed start must match the local start hash and the last
saved final state through its continuation. On a mismatch, keep the old voting files
and compare the start hash, final header and state on a stopped copy. Never remove the
safety database to bypass this check. A new node still needs an authenticated start
document. Network ID alone cannot authenticate a replacement committee.

## Storage recovery

Storage readiness is an optional peer notification. It contributes no proven storage. When checks exceed the budget, the scheduler uses finalized failures to space extra assignments and chooses a checker deterministically. Ordinary VRF checks remain available. Different finalized snapshots can lead to different assignments. Local scheduling does not impose a new consensus validity rule on attestations.

## Verification

The two-fault rotation suite checks signed Prepare and Timeout decisions for every four-loss subset of ten and eleven voters, quorum intersection, staged loss and standby promotion. Use the normal build for the general small-committee test fixtures. Some use fewer than seven members or stake amounts below one ExC.

Use the combined DAG and DFS validation procedure in [STAND.md](STAND.md). For overlapping outages, record both current and scheduled sets, the active votes still reachable, the finality height at each node, and the time to regain voting weight. Check stopped finality proofs at matching heights and compare epoch histories before declaring convergence. A matching chain height alone does not establish restored voting weight.

These experiments do not constitute release acceptance. Follow [TESTING.md](TESTING.md) for the full release criteria.

## Peer bootstrap integration test on Linux

Use a synthetic start generated from a funded stand seed. The seed must have the
same boundary as the document. The test prepares a private copy and runs in a
loopback-only network namespace. The Full client must activate before it exits.
Both clients must fetch identical bytes and reopen their own copy offline.

```bash
export PIN_TEST_OUTPUT=/absolute/path/to/existing/logs
export PIN_TEST_NODE=/absolute/path/to/pinned/extrachain-node-run
export PIN_TEST_BUNDLE=/absolute/path/to/fixture-build/extrachain-shadow-bundle
export PIN_TEST_SEED=/absolute/path/to/funded-25000
export EXTRACHAIN_PINNED_START_FIXTURE=/absolute/path/to/test-start.msgpack
bash scripts/test_pinned_start.sh
```
