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
  view timeout of the activation documents is 2 s.
- One sender has at most 16 contract requests in a batch.

## Measurements

`extrachain-contract-queue <holders>` sends one token from all holders to one holder at the same
time. The test compares the contract, the balance view, the total supply and a replay from the
history. The results are on storage1 (Release, Rust token). The times are the maximum for one
batch.

| Holders | Calls / batches | Largest batch | Build | Validation | Application |
| --- | --- | --- | --- | --- | --- |
| 1,000 | 999 / 5 | 200 | 118 ms | 108 ms | 108 ms |
| 7,345 | 7,344 / 37 | 200 | 206 ms | 144 ms | 183 ms |

Before the catalog used one database transaction, the application of 200 calls took 3.1 s.

## Network runs

Four validators and two observers moved ROCC to a Rust contract. Each of the six nodes then sent
transfers at the same time. Every second wave had a transfer without a sufficient balance, and
every third wave restarted a validator with SIGTERM or SIGKILL. After each wave, the balances of
all nodes were compared with the expected balances.

| Measurement | 15 minutes | 6 hours |
| --- | --- | --- |
| Waves | 215 | 4,488 |
| Requests, including expected rejections | 14,517 | 302,940 |
| Expected rejections | 107 | 2,244 |
| Validator restarts | 71 | 1,496 |
| Wait for the final statuses, median / maximum | 2.3 s / 4.4 s | 2.3 s / 10.4 s |
| Maximum memory of a node | 91 MiB | 119 MiB |

No balance was wrong, the API refused no request, and the logs have no message that voting paused.
Without a restart, the longest wait was 4.5 s. All longer waits were after a SIGKILL. In
the five of these waves that were examined, the other validators continued to finalize batches,
but they also waited for the missing leader.

## Open items

- After a hard stop, a node builds `ChainIndex` again from the full history. The finality
  application waits for it, so the node returns later as the history grows: 0.1 s at 7,040
  sections and 6.5 s at 498,620 sections (306,403 transactions). On average, the wait after a
  SIGKILL grew from 0.9 s in the first two hours to 5.4 s in the last two. After a SIGTERM it was
  less than 0.1 s. This is the code before the queue (`454f065c`).
- In one run, a validator waited for the module of a new contract that its peers did not send, and
  was five heights behind. A run before the queue has the same type of errors. The cause in the
  file delivery is not known.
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
