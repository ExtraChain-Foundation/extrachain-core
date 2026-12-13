# Start the test network on protocol 9

This procedure starts the test network on the open consensus (`OPEN_CONSENSUS.md`). The steps that
seal the legacy DAG and make the start document are in `SHADOW_ACTIVATION.md`. This file gives the
values of the test network, the checks before and after the start, and the attack tests.

## Values of the test network

`extrachain-shadow-bundle` writes these values into the start document:

| Value | Test network |
| --- | --- |
| Expected seats, quorum, proposal seats | 7,500, 5,049, 26 |
| First proposal timer, longest timer | 2 s, 16 s |
| Epoch | 1 hour |
| Evidence period | 21 epochs |
| Penalty for a double vote | 5 % of the stake |
| Minimum stake | 1 ExC |
| Stake of a first participant | `EXC_SHADOW_WEIGHTS` ExC (1 to 1,000 for each participant, 1 by default) |
| Bootstrap epochs | 24 (`EXC_SHADOW_BOOTSTRAP_EPOCHS`, 1 to 10,000) |
| `storage_factor` (`k`) | 1 |
| Packed unit | 32 lanes, 16,384 RandomX programs (64 MiB) |

The stake of the first participants is in the stake state from the start, as a deposit. It is part
of the ExC distribution: an exit gives it back as coins after the evidence period. Without this stake,
the first deposit after the start would replace all first participants.

The stake of a first participant belongs to the system account of its node. A start document of an
earlier tool gave the stakes to new accounts that no node can sign for: those participants cannot send
`StakeActive`, and the activity rule removes them after 3 epochs. Such a network needs a new start
document.

The stake, activity, and storage rules do not need a mining schedule: a node sends `StakeActive` and its
storage requests also when the start document has no `mining_policy`. A node sends them only after the first height of the
epoch. A new chain makes its first height only for a request: after the start, send one transfer. Each later epoch
makes its first height also without requests. The last block of an epoch becomes final also when it has no request:
the leader makes the empty heights after it until it is final.

In the bootstrap epochs the weight of a participant is its stake in whole ExC. After them it is
`min(proven packed units, k × stake)`. Each participant must pack and prove storage before the
bootstrap epochs end (`OPERATOR_GUIDE.md`).

## Start

1. Plan at least 4 first participants on different servers (a set of fewer than 4 equal participants
   tolerates no fault). Give each one its own data directory, port,
   node identifier, and system account.
2. Do steps 1 to 4 of `SHADOW_ACTIVATION.md`: reach a boundary section, seal the legacy DAG with
   `--prepare`, sign the record of each participant with `--participant`, make the start document with
   `extrachain-shadow-bundle`, and copy `start.msgpack` to each node.
3. Put `start.msgpack` into `resources/consensus/test-network/start.msgpack` of the Core build. Build the
   clients with `EXTRACHAIN_TEST_NETWORK` or as a debug build.
4. On each node, check the document:

   ```sh
   extrachain-shadowctl verify-start /path/to/data/consensus/start.msgpack
   extrachain-shadowctl verify-config /path/to/data/consensus <network-id>
   ```

   Each node must print the same `start_document_hash`.
5. Set `EXC_STORAGE_UNITS` on each first participant (`OPERATOR_GUIDE.md`). Start the first
   participants, then the other nodes.

## Checks after the start

| Time | Check |
| --- | --- |
| First minutes | Each participant logs `Shadow certification enabled for epoch 1 with <n> validators`, then `Finalized height <h>` while a transfer arrives |
| Epoch 3 | The set has the first participants and each later deposit. `stake_status()` of each first participant shows its stake |
| Before the bootstrap epochs end | Each first participant has `proven_units` in `stake_status()` (console: `stake status`). A participant without them loses its weight after the bootstrap epochs |
| Each day | The finalized height grows on all nodes, and no node logs evidence of a double vote |

If the stake state gives no participant, the participants of the previous set stay, so that the
network does not stop.

## Attack tests

The short CTest runs check the attacks in one process with virtual time. They do not replace a run of
the test network.

| Attack | Test | Expected result |
| --- | --- | --- |
| A third of the weight votes twice | `consensus-simulation`: "faulty weight of one third" (33 of 100) | No two blocks of one height become final. The correct weight, exactly a quorum, continues the chain |
| Two pairs of twins, splits, loss, restarts | `consensus-simulation`: "two pairs of twins of seven" | The same |
| Isolation | `consensus-simulation`: "one isolated validator" | The others continue. The isolated validator gets the finality proofs and reaches the same height |
| Censorship | `consensus-simulation`: "two censoring leaders" (never propose) | The views of the other leaders make blocks final |
| Mass failure | `consensus-simulation`: "mass failure of three of seven" | No block becomes final without a quorum. After the return, the chain continues |
| Entry | `consensus-simulation`: "two validators enter"; `stake-entry` | New nodes get the history by finality proofs and vote. A deposit needs no permission. A small deposit cannot replace the first participants |
| Exit | `consensus-simulation`: "one validator leaves"; `stake-entry` | The others continue. The stake goes back after the evidence period, and the account cannot add to it in that time |
| Stolen keys or record | `stake-entry` | A deposit with the keys, the node, or the record of another participant, or of another network, is refused |

Run more seeds of the simulation with `extrachain-consensus-simulation <seeds> <first seed>`.

## Not checked yet

- Runs of many hours with real network partitions (stage 9 has only short tests).
- Storage weight under attack: a participant that gets units from another node during a check.
- Client data with Reed-Solomon parts, slots, repair, and the 10 % limit.
