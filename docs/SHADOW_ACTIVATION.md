# Activate Shadow on an existing test network

This procedure moves a running legacy network to Shadow finality on the same data
directories. It uses `extrachain-shadow-bundle`, which generates every committee and
governance key in one process. That is acceptable for a test network. A production
network needs independent offline key custody and `extrachain-shadowctl` authorization
shares instead.

## Plan the committee

- A committee has 4 to 64 validators. It tolerates `(n - 1) / 3` silent or faulty
  validators and needs `2n / 3 + 1` votes per height. 4 tolerates one; 7 and 8
  tolerate two.
- Each validator is a separate node process with its own data directory, port, and
  node identifier. Two validators can share a server; that server then counts as two
  faults when it stops. With 8 validators on 4 servers, one server can stop.
- Validators run the DAG in full mode (`--dag-mode full` in the console client).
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

## 3. Generate the documents

Run the ceremony on one machine. It needs:

- a copy of the stopped data directory of the node whose profile created the network:
  that profile holds the network actor, which signs the validator set;
- one directory per validator that contains only that validator's `.settings` file.

```sh
export EXC_SHADOW_SEED_LOGIN_HASH=<login hash of the network creator profile>
export EXC_SHADOW_KEYS_DIR=/secure/new-directory
extrachain-shadow-bundle /path/to/seed-copy homes/v0 homes/v1 ... homes/v7
```

The tool writes `consensus/` into each validator directory and keeps every generated
private key in `EXC_SHADOW_KEYS_DIR` with owner-only permissions:

| File | Use |
| --- | --- |
| `governance-<i>.msgpack` | Five keys, three sign a committee change (`shadowctl sign`). |
| `recovery-<i>.msgpack` | Five keys, four sign a recovery. |
| `validator-<i>-actor.msgpack`, `validator-<i>-consensus.msgpack` | Validator account and vote key. |
| `ceremony.json` | Network, activation section, and the validator list. |

Store the keys directory offline. Losing it means the committee can never change.

## 4. Distribute and start

Copy `homes/v<i>/consensus/` to `consensus/` inside validator `i`'s data directory.
Each observer receives the same documents except `identity.msgpack`. Check each copy:

```sh
extrachain-shadowctl verify-config /path/to/data/consensus <network-id>
```

Start every validator, then the observers. Each logs
`Shadow certification enabled for epoch 1 with <n> validators` and then
`Finalized height <h> at Dag section <s>` while the committee has a quorum. An idle
committee only logs timeout certificates; heights advance when requests arrive.

## Voting

- Each vote has the weight of its validator. A certificate needs more than two thirds of the total
  weight. All weights are 1 until the network has stake.
- A view number increases for the whole epoch. Each view selects its leader at random, in
  proportion to the weights.
- A block and its ancestors are final after the block starts three directly linked, certified
  blocks with consecutive views.
- The view timer doubles for each failed view. It starts again at its first value only when three
  consecutive views make a block final.
- An epoch ends at the block with the epoch change. The next epoch starts at the next height, when
  that block is final. Later blocks of the old epoch are never final.
- `spec/consensus/weighted_voting.qnt` is the model of these rules. Run
  `scripts/check_shadow_model.sh` after each change.

Protocol 8 does not read the consensus documents or the `safety.sqlite` files of protocol 7. A
committee of protocol 7 needs a new ceremony and empty consensus directories.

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
