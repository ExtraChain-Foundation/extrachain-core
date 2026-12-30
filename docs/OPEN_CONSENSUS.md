# Open consensus (protocol 9)

This file is the implementation plan of the open consensus in Core. It replaces the committee
procedure of `SHADOW_ACTIVATION.md`. The design and the owner decisions are in the documentation
vault: `ExtraChain/stake-storage-consensus.md`.

## Owner decisions that the code follows

- No node, address, or key has a special right. There is no committee document and no ceremony.
- A participant locks ExC stake. Its weight is `min(packed storage, k × stake)`.
- The network starts only with the storage weight in the code. During the first
  `bootstrap_epochs` of a new network no storage proof can exist yet, so the weight is `k × stake`.
- The new protocol keeps the full history. It continues the current chain from a boundary
  section. The start document contains the control hash of that section, so a node checks the
  history before the boundary by its hash chain and needs no Shadow document.
- Sortition: 7,500 expected seats for each vote step, a quorum of 5,049 seats, up to 20% faulty
  and 10% offline weight.
- The start document holds all parameters. The test network uses test values. The owner sets the
  values of the main network and the ExC distribution before the launch.
- The first participants have the stake that the start document declares, in the stake state from the
  start. It is part of the ExC distribution. Without it, the first deposit would replace all of them.
  The stake belongs to the system account of the node of the participant, which signs its record
  (`extrachain-shadow-bundle --participant`), so the node sends its own activity and storage requests.
- Each account enters and leaves by its own signed requests. No permission is necessary.
- The ROCC mint right moves into the ROCC contract with the same formula for now. ROCC is never
  stake.

## Parts

| Part | Content | State |
| --- | --- | --- |
| VRF | ECVRF-EDWARDS25519-SHA512-ELL2 (RFC 9381), `consensus/vrf.h` | Done, RFC vectors pass |
| Seats | Binomial seats from a VRF output, proposal rank, `consensus/sortition.h` | Done |
| Votes by seats | VRF proof and seats in votes, timeout votes, proposals and certificates; quorum by seats; proposal with the lowest rank after a short window | Done |
| Start document | Network, boundary section and its root, start time, sortition, stake rules, first participants, mining schedule; `extrachain-shadowctl verify-start` | Done |
| Stake state | Deposit, exit request, release after the evidence period, penalty by evidence; part of the mining state root | Done |
| Epochs | An epoch ends at the first block after its end time. The set of epoch `e + 2` comes from the final stake state of epoch `e`; `R(e+2) = H(R(e+1) ‖ y)` of the last block A node starts from its saved mining state when that state has the root in the last final block, and it replays only the blocks after it. With reserve rotation it also needs its own signed mark that it derived every recorded rotation from its own states (`epoch-rotations.checked`): a proof of an epoch end names the hash of a set and not the stake behind it. Without the mark it replays the chain from the start | Done |
| Activity | Each stake entry keeps the block time of the last request of its account (`active_time`): a deposit, `StakeActive`, or a storage request. A stake without a request for `InactiveEpochs` (3) epochs before the last block of epoch `e` has no weight in the set of `e + 2`, also in the bootstrap epochs. The node sends `StakeActive` each half epoch. Thus offline participants leave the set while the online ones still have a quorum, and the network does not stop when they leave one by one. A set that nobody qualifies for keeps its participants | Done |
| Continuation | When the online weight is less than the quorum, no block is final and the chain stops. A continuation start document (`StartDocumentV1::continuation`) names the previous start document, the last final block, and the final stake and mining state; its participants must have an active stake there, with their stake as weight. The new chain keeps all stakes. The node writes the final state at its stop (`final-state.msgpack`), `extrachain-shadow-bundle --continue` makes the document, and `extrachain-shadowctl verify-continuation` checks it with the file of a node. Votes sign the hash of their validator set, so votes of two chains are not evidence of a double vote | Done in Core. Not used on the test network yet |
| Removal | Governance, Recovery, `EpochChange`, trust anchor, activation manifest, committee documents, committee ceremony | Done. `extrachain-shadow-bundle` makes only the start document of a stand |
| Light client | Starts from the start document and follows the epoch history by pages. A phone (`LightHistory::Recent`) keeps the active epoch and the 2 epochs before it (`LightKeptEpochs`), and at a start it reads its saved state without a new check of the history. A node that replays the mining state keeps all epochs. A finality proof needs the certificates of the descendants of the final block only (3 certificates), and the client does not check one proof two times (a snapshot, its receipts, `advance`) | Done. See "Light client cost" |
| Requests between nodes | A request above 4 KB, such as a storage proof, goes by its hash (`ConsensusIntentOffer`), and a node that lacks it asks one of the peers that offered it (`sources/consensus/intent_offers.cpp`); a smaller one goes whole. The author of a proposal or a certificate above 2 KB sends it whole to its peers, and the others pass on the identifier of the signed envelope (`ConsensusRelayOffer`); a node without the copy of the author asks a peer that offered it, then two more, then four (`sources/consensus/relay_fetches.cpp`). Two different proposals of one view have two identifiers, so a node sees both. A request for a block names the requests of the block that the asker holds, and the answer leaves out their metadata (`sources/consensus/batch_body.cpp`): a block with 12 proofs takes some 15 KB between two nodes, not 570 KB. A light client says in its handshake that it keeps no chain and gets no consensus traffic; `ChainMode` tells the peers when that changes | Done |
| Storage weight | Packed filler units, checks by checkers that the sortition selects, weight for each epoch | Done in the first version (see "Storage weight"). Client data with Reed-Solomon parts, slots, repair, and the 10% limit are open |
| Registries | Token allocations from the history, ROCC mint in its contract, toolchains by package hash, Thoth in the account namespace, owner-only vectors | Done (see "Network actor") |
| Clients | Console and RaccoonLine install no documents: Core carries the start document of its network (`resources/consensus`) | Done in Core. The test network carries its document since its restart on protocol 9; the main network document waits for the owner values |
| Entry and exit | `ConsensusService::submit_stake_deposit`, `submit_stake_exit`, `stake_status`; the node makes its own keys at the first deposit. A build without RandomX (the mobile applications) refuses a deposit with `StoragePackingUnavailable` | Done in Core (`stake-entry`). The console calls it (`stake` commands and `/stake/*` API). The applications do not call it yet. See `OPERATOR_GUIDE.md` |
| Test network | Attacks: 1/3 faulty weight, isolation, censorship, mass failure, entry, exit; start values and checks | Short tests done (`consensus-simulation`, `stake-entry`, `TEST_NETWORK.md`). Long runs and real partitions are open |

The test values: epochs of 1 hour, an evidence period of 21 epochs, a penalty of 5%, and a minimum
stake and `k` for stands. Protocol 9 needs `shadow_consensus_v9` in the handshake. It does not read
the consensus documents, the safety stores, or the mining state of protocol 8.

## Light client cost

Measured on 2026-12-12 with `extrachain-light-client-cost` and a separate build of `vrf.cpp` for Android.
Each signer of a certificate costs one signature check and one VRF check. With the test sortition, all
participants with seats vote: up to about 1,000 participants each one is a signer, and 3,436 of 4,096.

| Device | Signature check | VRF check |
| --- | --- | --- |
| i9-13900KF | 44 µs | 815 µs before, 683 µs after |
| Galaxy Tab A9+ (Snapdragon 695) | 72 µs | 1,587 µs before, 1,287 µs after |

The VRF check gives the same outputs as before (RFC 9381 vectors). It uses integers of a fixed width for the field
arithmetic, checks only that the hashed point is not the identity (the cofactor is already cleared), and clears
the cofactor of Gamma with three additions.

On the tablet, one epoch costs `3 × signers × 1.36 ms` for the finality proof of its last block, plus about
0.15 ms for each participant of the new set: about 0.27 s with 64 participants. Before, a proof had 4
certificates, a snapshot was checked two times, and each start of the application checked all epochs again
(about 1 hour after a year with 64 participants), and the saved state grew by about 0.9 GB each year.

## Network actor

The network actor of the genesis has no right in protocol 9. Owner decisions of 2026-12-08:

| Area | Rule |
| --- | --- |
| Token allocations | The frozen part of ROCC comes from the history: each mint at or after `FrozenMintSince` (2025-03-31 22:00 UTC) adds to a frozen balance key (`frozen_mint_token()`). A transfer, conversion, or burn of ROCC must leave the frozen part. The network actor no longer writes allocation records |
| ROCC mint | A native mint needs an intent, so protocol 9 refuses it. The legacy import gives the ROCC contract a mint right for its owner, and each import entry carries its locked part. Each new mint in the contract stays locked on the receiver |
| Toolchains | Any account publishes a toolchain manifest and package in its own namespace. A node uses only package hashes that its release (`ReleaseToolchainHashes`) or its operator (`EXC_ACCEPTED_TOOLCHAINS`, comma-separated) accepts. Of the accepted manifests, the node uses the highest release sequence |
| Thoth | Each account keeps its push registry (`ThothDevicesV3`) in its own namespace, encrypted for the account and for the push service actor of the application (`EXC_THOTH_SERVICE`). A node that sends pushes reads the registries of all owners |
| Vectors | Only the owner writes an `OwnerOnly` vector |
| Clients | A UI client accepts a transaction result from any peer as advisory and admits the transaction by its own checks. A UI client serves no light snapshots. The genesis namespace is synced first because it holds the shared templates, but it has no write right |

## Data model

- `ValidatorRecord` gets `vrf_public_key`. The weight is set by the network.
- `ValidatorSet` gets `seed`, `expected_seats`, `quorum_seats`, and `proposal_seats`. The set of an
  epoch is calculated from the final stake state, not signed by a key. It has no `governance_*` fields.
- `Vote` and `TimeoutVote` get `sortition_proof` and `seats`. The signature covers both.
- `QuorumCertificate` and `TimeoutCertificate` get one proof and one seat count for each signer.
  A certificate needs `quorum_seats` seats. When the total weight is below the expected seats, each unit
  of weight is a seat, and the quorum is the same share of the total weight.
- `Proposal` gets `sortition_proof`. Each participant with a proposal seat can propose. A node
  votes for the proposal with the lowest rank that it received in the proposal wait time.
- Each participant with weight checks each proposal and timeout of a view and keeps the lock on
  disk, also without a seat (stage 3, rule 1).

## Storage weight

Owner decisions of 2026-12-08 for the first version:

- A unit is filler data that only the participant can make: 32 RandomX 1.2.1 scratchpads of 2 MiB
  (64 MiB) after one sequential chain of 16,384 RandomX programs (`consensus/storage_packing.h`).
  The seeds come from the network, the stake account, and the unit index. These are the test
  values of stage 4. Client data with Reed-Solomon parts (1021/341) comes later.
- The answer time is enforced by checkers that the sortition selects. The risk that a participant
  downloads a unit during a check is accepted for the test network.
- RandomX 1.2.1 comes from `extrachain-3rdparty/RandomX`. Core uses VM methods outside its C API.
  Its cache is 32 MiB and its dataset 256 MiB instead of 256 MiB and 2 GiB, so that a checker fits
  a node with 4 GB: a unit then takes about 6 s on a fast desktop and 14 s on a 2-core server.

| Step | Rule |
| --- | --- |
| Declaration | A `StorageUnits` request of the stake account declares the count of units. A new count removes the earlier checks |
| Checker seats | In each round of `check_round_ms` (30 minutes), each other active participant calculates its VRF of the network, the participant, and the round. `Sortition::seats(output, coins, all coins, checker_seats)` gives its seats (`extrachain-shadow-bundle` writes 16 expected seats into new start documents; the test network document and older snapshots have 64) |
| Challenge | The VRF output selects one unit and `check_blocks` blocks of 1 KiB. The checker sends message 136 and expects message 137 within `check_answer_ms + check_network_ms` (1 s + 1 s) |
| Result | The checker makes the unit again (fast mode with the 288 MiB dataset by default) and compares the blocks. A `StorageAttest` request carries the round, the VRF proof, and the result |
| State | Each stake entry keeps the declared units and, for the last `storage_check_rounds()` rounds, the checked and the accepted seats: enough rounds for 256 expected seats, at least 4 (16 rounds with 16 seats, 4 rounds with 64 seats). A result counts in its round and in the next round, one time for each checker |
| Weight | The units count when the accepted seats are at least `check_pass_basis_points` (66.67%) of the checked seats. After `bootstrap_epochs`, the weight is `min(proven units, storage_factor × coins)` |

Node settings: `EXC_STORAGE_UNITS` is the count of units to pack and declare (0 by default).
`EXC_STORAGE_PACKING_MODE=light` uses only the 32 MiB RandomX cache, which is much slower. The units
are in `consensus/storage/unit-<index>.bin`. The participant that answers and checks is the system
account of the node, and its stake record must have the validator identifier of the node.

Limits of the first version:

- After the bootstrap epochs, a participant needs a checker: a network with only one participant
  with stake has no weight.
- A checker makes one unit again for each check, so a check costs as much as the packing of a unit:
  6 s in fast mode and 33 s in light mode on an i9-13900KF, more on a small server. A checker with
  much stake is selected for almost each participant. Thus each checker does in a round only the
  checks that fit a quarter of one core (`storage_check_budget`, from its measured unit time), the
  checks with the most seats first. The other seats of the round are not checked.
- New start documents have 16 checker seats instead of 64, so a checker does four times fewer checks: a
  checker with 5 % of the stake is selected for 55 % of the participants instead of 96 %. The pass
  rule then counts 16 rounds instead of 4, so that it counts the same 256 expected seats. With 16
  seats and 4 rounds, 20 % of lying checker weight would remove the weight of an honest participant
  in 0.7 % of the rounds; with 256 seats this is about 4e-7. A participant that loses its units loses
  its weight after about 6 failed rounds (3 hours) instead of 2 (1 hour).
- A node that cannot start RandomX (a build without it, as the mobile applications are, or no
  memory) neither packs nor checks: a check without the unit would fail an honest participant.
  A build without RandomX also refuses a stake deposit: its stake would have weight only in the
  bootstrap epochs, and phones that sleep at the same time with more than 1/3 of the weight stop the
  finality. A phone takes part in mining with its datasets. A
  node without the memory of the fast mode uses the light mode.
- Checks go before the packing on the worker thread, so that a long packing does not delay the
  results past the next round.
- The seats use the coins of the state when the request goes into a block. A request that the
  state does not accept is not included.
- The datasets of the mining state no longer give weight. They still give the mining rewards.

## Restore a validator profile

Keep the voting record on persistent local storage outside the node data directory.
Core uses `$HOME/.extrachain/voting-guards` on Unix and
`%LOCALAPPDATA%\.extrachain\voting-guards` on Windows. Set
`EXTRACHAIN_VOTING_GUARD_DIR` to an absolute path to select another directory.
Use the same directory and service account on each restart. In a container, mount
a separate persistent volume. Keep this volume out of node snapshot restores.

Before the first start with this version, stop all other instances for this key.
Verify that the node has the latest voting history. If neither record exists, Core
uses the current profile as the initial trusted state. The guard cannot detect a
rollback that occurred before that point. It also cannot detect a simultaneous
restore of both stores or prevent use of the key on a separate host with independent
storage. Retain one signing host per key.

One SQLite database per network and validator holds an exclusive lock and the
current token. The matching token pair is in the consensus directory. Core writes
the local pair first. It commits the external update before it releases a signed
message. A restart can complete an interrupted external update using the previous
token. The files do not change any network message or consensus rule.

A restart waits up to 10 seconds for the process that it replaces. A continuation of
the start document takes the record over, because the local part stays in the consensus
directory when the files of the old chain leave it. A new start without a continuation
does not. To move a node to another machine, stop it and move both the data directory
and its record.

If a record is missing, busy or inconsistent, the node withholds votes, timeout
votes and proposals. The line `[Shadow] The voting record does not let this node vote`
in the log gives the reason. Check the service account, mount, ownership and active
process. Stop the node before restoring a
consistent, current copy of the complete data directory. Do not mix individual
safety databases and markers from different backups. Do not remove both records
to resume voting. A mining replay alone cannot restore the last voting lock.
If the current signing history is unavailable, keep the validator offline until
the operator can verify the history or retire the key.
