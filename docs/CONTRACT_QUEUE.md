# Ordered contract calls in a Shadow batch

## Purpose

Many users can call one contract at the same time. The committee puts the calls in an order
and runs each call on the result of the previous one. A call does not become stale because
another user called the contract first.

## Request

A user signs the contract, the method, the arguments, the kind, the language, the module hash,
the version and the instruction limit of the call (`instructions`). The leader writes the rest:
`revision`, `previous_state_hash`, the result, the effects, the checkpoint, the nested calls and
`sequence`. The signed module hash and version prevent a run of other code after an upgrade.

The runtime uses `instructions` as the limit of each execution of the transaction. The interpreter
does not report the instructions that it used, so a batch budget can use only signed limits. The
sender node selects the limit: the smallest step whose half is enough for a local run.

## Order

- `sequence` is the position of a contract transaction in its batch: 0, 1, 2 and so on, in
  section order. A validator rejects another numbering.
- A section stores its transactions in hash order. Each reader that depends on the contract order
  uses one helper that sorts by `sequence`: batch validation, batch application, the state
  commitment, the contract catalog, and the checkpoint scan and tail replay of a contract.
- A transaction without an intent has `sequence` 0 and keeps its present order.

## Execution

- `ContractOverlay` keeps the records that the calls changed. `ContractManager` reads the overlay
  first and the storage second, also for nested calls. A failed call does not change the overlay.
- The overlay of a batch starts from the overlay of its certified parent, or from the applied
  state. The node keeps the overlays of the certified but unapplied batches by header hash. If an
  overlay is missing, the node runs the ancestor calls again in order.
- A request that fails on each node (an execution error, a low balance, a limit, or an upgraded
  contract) stays in the batch as a `ContractRejected` transaction. It has only the signed
  request and its `sequence`. It changes no contract and uses the nonce, so the next requests
  of the sender do not wait. Its final receipt is `Rejected` with a height. The next calls
  continue from the last successful call.
- A validator runs the request of a rejection on the same state. It accepts the rejection only
  if the request fails there too, so a leader cannot refuse a valid request.
- A request that needs data that a node does not have waits for 2 s, as before.
- A validator runs the calls in order and compares each result. This replaces the rule that a
  batch must not touch a contract of an unapplied ancestor.
- The leader uses the result of its build when it checks its own batch. The parent header hash
  and the batch manifest identify this result.
- After the sections are stored, the node writes only the last state of each changed contract
  and one database transaction for the contract catalog. After a stop between the two writes,
  the node replays the calls of each late contract from its last checkpoint in the DAG. It
  compares the revision and the state hash of each contract of the batch, also of the nested
  contracts.

## Limits

- Each execution adds its signed instruction limit, and the bytes of its module, its old state
  and its new state, to the use of the transaction. A failed call has a use too. A transaction
  stops when it exceeds the budget: 50,000,000 instructions and 128 MiB.
- A batch takes contract requests until the sum reaches the same budget, so it uses less than two
  budgets. A validator rejects a batch with one more request. At the smallest limit (250,000) a
  batch has 200 calls.
- The leader starts no new contract request after 0.5 s. The first request always runs. The first
  round of the activation documents is 2 s.
- One sender has at most 16 contract requests in a batch.

## Measurements

`extrachain-contract-queue <holders>` sends one token from all holders to one holder at the same
time. The test compares the contract, the balance view, the total supply and a replay from the
history. The results are on storage1 (Release, Rust token) before the rejections. The times are
the maximum for one batch.

| Holders | Calls / batches | Largest batch | Build | Validation | Application |
| --- | --- | --- | --- | --- | --- |
| 1,000 | 999 / 5 | 200 | 121 ms | 104 ms | 97 ms |
| 7,345 | 7,344 / 37 | 200 | 196 ms | 146 ms | 168 ms |

Before the catalog used one database transaction, the application of 200 calls took 3.1 s.

## Open items

- A Light client has only an inclusion proof of the request. It shows `Finalized` for a rejected
  request too. A proof of the result needs a change of the transaction commitment.
- A request for a contract that does not exist waits until it expires, and the next requests of
  its sender wait too.

## Acceptance

- Many senders and one receiver, many contracts, nested calls, a failed call in the middle,
  deploy then call, upgrade then call, a checkpoint inside a batch.
- Two unapplied ancestors that change one contract.
- A wrong sequence, a skipped call, a reordered call and a wrong result are rejected.
- Leader change, restart after the section write, catch-up sync and a fresh replay give the same
  state hash on each node.
- A failed call uses its nonce, and a false rejection, a rejection at another position and a
  rejection with other data are refused.
- Mutation checks for each rule. A stand run with balances and the total supply compared on each
  node, and a 6-hour run with load.
