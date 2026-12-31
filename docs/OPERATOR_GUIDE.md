# Operate a participant node (protocol 9)

A participant votes in the open consensus with the weight of its stake (`OPEN_CONSENSUS.md`). Each
account can enter and leave by its own signed requests. No other account, key, or server gives a
permission: each node checks the requests by the stake rules.

## Requirements

- A node that runs the DAG in full mode, with its own data directory, port, and node identifier.
- ExC on the system account of the node. The system account signs the deposit, the storage requests,
  and the exit.
- For the weight after the bootstrap epochs: disk space for the packed units (64 MiB for each unit)
  and memory for the RandomX dataset (288 MiB in fast mode). The node takes this memory for the checks of a
  round and gives it back a minute after the last one.
- 1 GB of free memory: the test network needs about 120 MB between the checks and up to 550 MB during one.
- A disk with room for the chain. The test network, 35 blocks a minute and almost no transfers, writes 1.1 GB
  of blocks and 0.25 GB of epoch archives a day, about 41 GB a month. The logs stop at 2 GB. A participant
  with a full disk stops voting.
- A clock that follows a time server, for example `chrony`. A validator refuses a block with a time more than
  5 seconds from its own clock, and an answer to its peers fails when the clocks differ by 15 seconds.
  `chronyc tracking` shows the difference.
- Its own computer. Several participants on one disk slow down together: a build that wrote 24 GB beside eight
  of eleven participants of the test network stopped the finality for 9 seconds.

## Enter

A node of a build without RandomX (the mobile applications) cannot enter: `submit_stake_deposit` returns
`StoragePackingUnavailable`. Such a node cannot pack storage units, so its stake would have weight only in
the bootstrap epochs, and a phone that sleeps as a participant puts the finality at risk. A phone takes part
in mining with its datasets.

The application calls `ConsensusService::submit_stake_deposit(amount)`. In the console, use the command
`stake deposit <amount>` or `POST /stake/deposit` of the console API. The amount is in ExC with at most
8 decimals. The node then:

1. makes its vote key and VRF key in `consensus/identity.msgpack` (owner-only permissions), if the
   file does not exist;
2. signs a record of the participant with the system account: the vote key, the VRF key, and the node
   identifier;
3. sends a `StakeDeposit` intent, which burns the amount into the stake state.

The call returns the intent hash. `ConsensusService::intent_receipt` gives its status.

- The node refuses a deposit before it can sign one: when the stake is in its evidence period, or when
  another account uses the same keys or node identifier.
- A later deposit adds to the stake. It also replaces the record, for example after new keys. A build of the
  two-fault profile, as the test network runs, refuses a deposit with other keys (`RESERVE_ROTATION.md`).
- The stake counts when it is at least the minimum stake (1 ExC on the test network).
- The set of epoch `e + 2` comes from the final stake state at the end of epoch `e`. A deposit gives
  weight two or three epochs later.

## Storage weight

In the bootstrap epochs the weight is the stake in whole ExC. After them it is
`min(proven packed units, k × stake)`, so each participant must pack and prove storage in time.

| Setting | Use |
| --- | --- |
| `EXC_STORAGE_UNITS` | The count of units to pack and declare (0 by default) |
| `EXC_STORAGE_PACKING_MODE=light` | Only the 32 MiB RandomX cache: less memory, much slower |

The node packs the units into `consensus/storage/unit-<index>.bin` and declares them. Each 30-minute
round, checkers that the sortition selects ask for blocks of one unit. The node must answer within
2 seconds. The units count while at least 66.67 % of the checker seats accept the answers. The node
also checks other participants when the sortition selects it.

A check makes the whole unit again, so it costs as much as the packing of one unit. The log line
`[Storage] Unit <n> of <m> is packed in <t> ms` gives this time. In a round, the node does only the
checks that fit a quarter of one core, for example 75 checks with 6 s for each unit. When the fast
mode has no memory, the node uses the light mode. A build without RandomX, as the mobile applications
are, neither packs nor checks: after the bootstrap epochs its stake has no weight.

## Status

`ConsensusService::stake_status()` gives the stake of the system account in the final state. In the
console, use `stake status` or `GET /stake/status`.

| Field | Meaning |
| --- | --- |
| `entry.units` | The stake in base units (10^-8 ExC) |
| `entry.release_time` | Zero while the stake is active. After an exit or a penalty, the block time when the stake goes back |
| `entry.penalized` | A penalty for a double vote removed a part of the stake |
| `entry.storage_units`, `entry.storage_checks` | The declared units and the checks of the last rounds |
| `coins` | The whole ExC that take part. Zero after an exit or a penalty, or below the minimum stake |
| `proven_units` | The declared units that the checks accept |
| `weight`, `epoch` | The weight in the next set that the final state gives. Zero means that the node does not vote in that epoch |

Logs to monitor:

- `Shadow certification enabled for epoch <e> with <n> validators` at each start and epoch.
- `Finalized height <h> at Dag section <s>` while blocks become final.
- `[Storage] ...` warnings: packing, declarations, and checks that failed.
- `[Stake] StakeActive was not sent`: the node could not say that it is online. A stake without a
  request for 3 epochs has no weight until the node sends one again.

## Leave

Keep a separate backup of the account key. If you lose the validator key, use the account
key to request exit. Without the account key you cannot sign the exit request. Waiting alone
does not initiate exit.

The application calls `ConsensusService::submit_stake_exit()`. In the console, use `stake exit` or
`POST /stake/exit`. The stake has no weight in the sets
that the state computes after the exit. It goes back to the account after the evidence period
(21 epochs on the test network). Count this period after the participant leaves both the current
and next committees. In that time evidence of a double vote can still remove a part of
it, and the account cannot add to it.

## The voting record outside of the data folder

The node keeps a small record beside its last votes, outside of the data folder: in
`~/.extrachain/voting-guards`, on Windows in `%LOCALAPPDATA%`, or in the folder that
`EXTRACHAIN_VOTING_GUARD_DIR` names. A data folder from a backup does not know the newest votes, and with the
record the node sees it and does not vote twice.

In a container the home folder is new after each update. Mount a volume for the record, not inside the data
folder, and set `EXTRACHAIN_VOTING_GUARD_DIR` to it. Without it a participant does not vote after the first
update of its container.

The log line `The voting record does not let this node vote: <reason>` gives the reason. The node follows the
network and signs nothing.

| Reason | Meaning |
| --- | --- |
| `it is missing, and the data folder has its part` | The home folder or the volume is new. Mount the old one |
| `it is newer than this data folder` | The data folder came from an older copy. Bring back the newest one |
| `the data folder has no part of it` | Another data folder of this participant voted here. Use that folder |
| `another process of this validator holds it` | Two nodes run with the same keys. Stop one of them |

Do not delete the record to make the node vote: this is the protection from a double vote and its penalty. When
the newest data folder is lost for good, the participant needs new keys. In the two-fault profile that means
`stake exit`, the evidence period, and a new deposit after it.

## Rules that keep the stake safe

- Run one node with one `identity.msgpack`. Two nodes with the same keys vote twice. Each node can
  send the evidence: the penalty removes 5 % of the stake and starts the exit.
- Never delete, roll back, or copy the `safety*.sqlite` files of a participant. They keep the last
  votes, so that the node does not vote twice after a restart.
- Keep a protected copy of `identity.msgpack`. If it is lost, the node makes new keys at the next
  deposit, and that deposit replaces the record. The two-fault profile refuses such a deposit: without the copy
  the participant can only leave.
- To upgrade, stop the node, replace the binary, and start it. Keep the `consensus/` folder.
- Keep the node online. The node sends `StakeActive` each half epoch. After 3 epochs without a request
  the stake has no weight in the next sets; it gets the weight again after the next request.
- Stop the node normally (not with `kill -9`) and give it 30 seconds before a forced end: the default of Docker
  is 10 (`docker stop -t 30`). A normal stop takes 1 to 3 seconds, and the node votes again 5 to 10 seconds after
  it began. At the stop it writes `consensus/final-state.msgpack`.
  If the network stops, the operators need this file to continue the chain (`SHADOW_ACTIVATION.md`,
  "Continue after a stop").

## Other node settings

| Setting | Use |
| --- | --- |
| `EXC_ACCEPTED_TOOLCHAINS` | Comma-separated package hashes of contract toolchains that the node accepts, in addition to the hashes of the release |
| `EXC_THOTH_SERVICE` | The actor of the push service of the application. Device records are encrypted for the account and this actor |
