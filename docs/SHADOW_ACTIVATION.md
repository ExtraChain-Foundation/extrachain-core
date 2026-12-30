# Activate Shadow on an existing test network

This procedure moves a running legacy network to Shadow finality on the same data
directories. It uses `extrachain-shadow-bundle`, which makes the start document and the keys of
the first participants in one process. That is acceptable for a test network only. On the main
network each participant makes its own keys, and the start document is part of Core. The design is
in `OPEN_CONSENSUS.md`.

No key has a special right after the start. The start document names the participants of the first
two epochs. The participants of each later epoch come from the stake state at the end of the epoch
two epochs before it.

## Plan the first participants

- A participant set has 1 to 4,096 participants. Each vote step selects seats by VRF sortition from
  the weights; the test values expect 7,500 seats and need 5,049 seats for a quorum. Plan at least 4
  participants: a set of fewer than 4 equal participants tolerates no fault. The smaller sets are
  allowed because the sets of the stake state keep only the active participants.
- Each participant is a separate node process with its own data directory, port, and node
  identifier. Two participants can share a server; that server then stops both.
- Participants run the DAG in full mode (`--dag-mode full` in the console client).
- Every other node of the network becomes an observer. Older binaries keep restricted
  data access and do not take part in Shadow.

## 1. Reach a section boundary on the running network

Shadow starts at a DAG section that is a multiple of 20. A legacy transaction is
stamped with the sender's current section plus one, so sections advance only as
transactions are accepted. Do this while the network still runs its current binary:
stop writes from users, then submit one transaction at a time, waiting for each to be
accepted, until every node reports the same current section and that section is a
multiple of 20. Stop every node.

Builds before the short-tail sync correction can stall in legacy mode after bootstrap.
They request matching closed controls instead of the missing next section and then
refuse further transfers. Use the previous binary for those builds. With the correction,
a two-node REST check accepts 42 transfers across two control boundaries and three
more after restart. All 45 transactions are present and equal on both stopped nodes;
DAG, control, and balance audits pass. Check the build revision before using that path.

## 2. Install the new binary and seal the legacy DAG

Replace the binary on every node. Do not start the nodes yet.

On every validator, with the node stopped:

```sh
printf '%s\n%s\n' "$LOGIN" "$PASSWORD" | extrachain-shadow-bundle --login-hash
extrachain-shadow-bundle --prepare /path/to/data <login-hash>
```

`--prepare` seals the legacy DAG at the boundary and prints
`prepared network=<id> boundary=<section>`. Every node must print the same pair. If
the current section is not a boundary, it fails and prints how many more transactions
reach the next one; start the network on the previous binary, submit them, and repeat
steps 1 and 2. The transition seal and the corrected legacy transfer path have separate
checks; a transfer check does not replace the seal checks below.

## 3. Make the start document

Each first participant signs its own record. On every validator, with the node stopped and after
`--prepare`:

```sh
extrachain-shadow-bundle --participant /path/to/data <login-hash>
```

The command makes the vote key and the VRF key in `consensus/identity.msgpack` (an existing identity
stays), and signs `consensus/participant.msgpack` with the system account of the node. The stake of the
participant belongs to this account, so the node itself sends its `StakeActive`, storage, and exit
requests. The account of the node that created the network is the network actor, so its stake belongs to
the network actor. An existing `identity.msgpack` stays, because the stake records name its keys: the
command fails when that file is unreadable or does not match its validator identifier. It prints `participant network=<id> actor=<account> validator=<id>`. Only
`participant.msgpack` leaves the node: the keys stay in `identity.msgpack`.

Then, on one machine, collect the records. The tool needs:

- a copy of the stopped data directory of the node whose profile created the network: its DAG
  gives the boundary section and the root of that section;
- one directory per first participant with that participant's `consensus/participant.msgpack`.

```sh
export EXC_SHADOW_SEED_LOGIN_HASH=<login hash of the network creator profile>
extrachain-shadow-bundle /path/to/seed-copy homes/v0 homes/v1 ... homes/v7
```

The tool checks the signatures of each record and that no account, vote key, or node identifier
repeats. It refuses a directory that already has `start.msgpack`; other files in `consensus/` stay.
Then it writes `consensus/start.msgpack` into each participant directory.

## 4. Distribute and start

Copy `homes/v<i>/consensus/start.msgpack` to `consensus/` inside participant `i`'s data directory.
For [public clients with a pinned hash](RESERVE_ROTATION.md#public-clients-with-a-pinned-start-hash),
seed independent Full nodes and let observers fetch the verified document.
For manual distribution, each observer receives only `start.msgpack`. To make clients that need no document, put the same
file into `resources/consensus/test-network/start.msgpack` of the Core build. Check each copy:

```sh
extrachain-shadowctl verify-start /path/to/data/consensus/start.msgpack
extrachain-shadowctl verify-config /path/to/data/consensus <network-id>
```

Every node must print the same `start_document_hash`. Start every participant, then the observers.
Each logs `Shadow certification enabled for epoch 1 with <n> validators` and then
`Finalized height <h> at Dag section <s>` while the participants have a quorum. An idle
network only logs timeout certificates; heights advance when requests arrive. The first height of each later
epoch comes also without requests: the nodes send `StakeActive` only after it. The heights after the last block of an
epoch also come without requests, until the last block is final.

## Voting

- Each vote step selects seats by VRF sortition in proportion to the weights. A certificate needs
  `quorum_seats` seats of the step, or the same share of the total weight when the total weight is
  below the expected seats. The weight is the declared stake in the first two epochs; later
  it is `min(storage, k × stake)` from the stake state.
- Each participant with a proposal seat can propose. A node votes for the proposal with the lowest
  rank that it received in the proposal wait time.
- A block and its ancestors are final after the block starts three directly linked, certified
  blocks with consecutive views.
- The view timer doubles for each failed view. It starts again at its first value only when three
  consecutive views make a block final.
- An epoch ends at the first block with a block time after the end of the epoch. The next epoch
  starts at the next height, when that block is final. Later blocks of the old epoch are never
  final. Each node keeps the start of each epoch, so that a light client can follow the full
  history from the start document.
- `spec/consensus/weighted_voting.qnt` is the model of the lock and finality rules. Run
  `scripts/check_shadow_model.sh` after each change.

Protocol 9 does not read the consensus documents, the `safety.sqlite` files, or the mining state of
protocol 8. A network of protocol 8 needs a new start document. When a node starts and finds a safety
state or an identity of another protocol or network in `consensus/`, it moves the files of the
folder into `consensus/set-aside-protocol-<version>-<time>/` and starts with an empty state. It
deletes nothing. The files of this network stay, because the safety state keeps a validator from
signing twice.

## After activation

- A regular transfer sent through `ExtraChainNode::send_transaction` becomes a signed
  intent with the next account nonce and a 10,000-height window. Its hash is logged as
  `Transfer ... submitted as intent <hash>`; the committee writes the final transaction,
  which has a different hash. Other legacy transaction types are refused with
  `IntentRequired`.
- `ExtraChainNode::submit_transfer` returns the intent hash with the transaction. Use it
  to follow the transfer: `ConsensusService::intent_receipt` reports the status
  (`Accepted`, `Certified`, `Finalized`, `Rejected` or `Expired`). The console REST API
  returns this hash from `/transaction/send` and the status from `/transaction/intent`.
- Console clients that include the Crow REST API must build with `CROW_USE_BOOST`.
  Core headers include Boost.Asio, and standalone Asio conflicts with it.
  extrachain-console-client sets it in its CMake target.
- An observer is often connected to one validator only. It asks only connected
  validators for a missing batch, and it keeps a batch that arrives before its parent
  until the parent is staged. Before this, an observer three heights behind needed
  5.5 minutes to see a transfer finalized (stand run of 2026-11-29); now about 3 s.
- A finalized batch publishes the `TokensRegistry` row of a token the node created, as
  the legacy admission path does.
- The committee orders contract requests. Each call continues the result of the previous
  call, also when the previous batch is certified but not applied. A request that fails
  uses its nonce and gets the final status `Rejected`. See `CONTRACT_QUEUE.md`.
  `ctest -R 'contract-(storage|queue)'` checks the rules.

## Continue after a stop

The chain stops when the participants that are online have less than the quorum, for example when more
than 1/3 of the weight goes offline at the same time. The activity rule removes offline participants
only from the sets after the next final blocks, so it cannot help when no block is final. Then the
operators start a new chain of the same network from the last final state:

1. Stop each participant normally. At the stop, the node writes `consensus/final-state.msgpack`: the
   hash of its start document, the hash of the last final block, and the stake and mining state of
   that block, plus the committed account nonces at the same applied header.
   Before a continuation, restart stopped copies with the exporting build on the old
   start in isolation. Let each one reconcile and stop it cleanly. Check that the
   exported header still agrees with the intended final block. A legacy three-field
   export has no account nonces. The bundle tool refuses it if the local intent
   store has any. Keep the old start, final state and intent store together for rollback.
2. Compare the files of the participants. Use the file with the highest final height; all participants
   that have this height have the same file.
3. On one node with a full DAG, make the continuation document:

   ```bash
   EXC_SHADOW_SEED_LOGIN_HASH=<login hash of the node> extrachain-shadow-bundle --continue \
       <node-home> <old start.msgpack> <final-state.msgpack> <new start.msgpack> <actor id>...
   ```

   Give the actor IDs of the participants that are online. Each must have an active stake in the final
   state; its weight is its stake. The document keeps the rules of the old document, starts at the next
   section boundary of the DAG, has a new seed, and carries the final state.
   A nonempty account nonce map adds a fourth field to the continuation and changes
   the start hash. Coordinate the new version on every verifier. The start decoder
   currently limits each container to 4,096 entries. If there are more senders,
   stop the transition. Never truncate the map.
   Give the system accounts of the nodes (field `actor` of `--participant`).
4. Each operator checks the document with the final state of its own node:
   `extrachain-shadowctl verify-continuation <new start.msgpack> consensus/final-state.msgpack`.
   Then, with the node stopped, the operator seals the DAG of the node at the new boundary:
   `extrachain-shadow-bundle --prepare <data> <login-hash>`. It must print the boundary
   `activation_dag_section - 20` of the new document. Without the seal, a participant does not start
   and logs error 31 (`BootstrapIncomplete`).
   After the start, send one transfer: the new chain makes its first height only for a request, and the
   nodes send `StakeActive` only after it.
5. Release Core with the new document in `resources/consensus/<network>/start.msgpack` and start the
   nodes. A node that finds another start document in its `consensus/` folder moves the files of the old
   chain into `set-aside-start-<old hash>-<time>`. It keeps `identity.msgpack`, because the stake
   records name its keys.

The new intent store starts at the carried account nonces. Historical receipts
and per-height nonce proofs belong to the previous chain and stay in its archive.
Check the complete account nonce map again after activation and restart.

The new chain keeps all stakes, also the deposits of accounts that are not participants. The
participants of the document are active from its start time; the other stakes keep their last activity
and leave the sets after 3 epochs if their nodes stay offline. Requests that were not final in the old
chain are not in the state: send them again. Votes sign the hash of their validator set, so a vote of
the old chain is not evidence against a vote of the new chain with the same epoch and view.

## Users who upgrade later

A user node does not run `--prepare`. It needs the new binary and the observer documents
(the `consensus/` folder without `identity.msgpack`) in its data directory.

- On the first start the node converts a legacy DAG folder to packs and the hot store
  (`Legacy DAG layout detected — migrating`, then `DAG migration complete`). A stopped
  conversion resumes on the next start. `--prepare` does the same conversion on a
  prepared node.
- A node at the boundary seals its legacy prefix and logs
  `Sealed legacy DAG transition at section <boundary>`, then
  `Shadow certification enabled`.
- A node that stopped before the boundary logs
  `Shadow activation waits for the legacy history up to section <boundary>`. Until
  activation it synchronizes legacy sections only up to the boundary, takes no later
  section or pack without a finality proof, and refuses legacy transfers with
  `IntentRequired`. It retries the activation every watchdog tick (15 s) and activates
  when its DAG reaches the boundary.
- A Light node activates from the trust anchor and a verified balance snapshot; it keeps
  no legacy prefix.
- `tests/shadow_late_activation.cpp` (`ctest -R shadow-late-activation`) checks this path
  on one Full observer node with a connected validator peer: the pending activation, the
  `IntentRequired` refusal, the activation at the boundary, the challenge of the peer that
  was connected before the activation, and the resend of local intents only.

## Move a legacy token into a contract

ROCC and the other legacy tokens keep their balances in the DAG after activation; a
transfer of them is a Transfer intent. The issuer can move a token into a standard
fungible contract that keeps the token id. On a Full node with the issuer key and a ready
`TokensRegistry` (`--create-token-cache` on the network creator):

1. `POST /token/migration/publish-target` with `token_id` and `language` publishes an empty
   target contract (a ContractDeploy intent). Both `rust` and `assemblyscript` targets hold
   up to 100,000 balances.
2. `POST /token/migration/link` with `token_id` and `target_contract_id` sends the plan as a
   TokenMigration intent. The node first runs the first import part of the current balances
   and refuses the link if the contract cannot execute it. The cutoff is a multiple of 20 at
   least 200 sections ahead; the window ends 33,280 sections after the cutoff (2,000
   sections and four heights for each of the at most 391 import parts).
3. After the plan, minting, burning and conversion of the token stop. Until the cutoff a
   transfer may not use more decimal places than the target. After the cutoff transfers
   stop.
4. 15 sections after the cutoff the issuer node sends `import_legacy` with the positive
   balances at the cutoff, sorted by actor, in ordered parts of 256 balances. It sends a
   part when the previous part is in the contract state; the status names the part. Every
   validator computes the same snapshot from the DAG at the import section and rejects a
   part that differs from its slice of the snapshot.
5. `GET /token/migration/status` reports `Completed` when the last part is in the DAG. The
   registry row keeps the old token id and names the contract in `smart`.

After the import a regular send of the token becomes a contract `transfer` call. The
balance view keeps the old token id and whole-token amounts; the contract counts base
units. Validators find contract tokens and imports in the DAG, not in the registry.
`tests/legacy_token_import.cpp` (`ctest -R legacy-token-import`) checks the index, the
freeze of finer amounts, the booking of contract effects under the token id, that only the
last part moves the token, and the request limit of an import. `ctest -R contract-runtime`
imports and transfers 50,000 balances in both languages.
