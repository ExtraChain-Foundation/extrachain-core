# Ordered contract calls in a Shadow batch

Status: in development on `feat/contract-call-queue-20261130`. Update this file with the code.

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
- The leader removes a failed request from the batch and stores a rejection receipt. The next
  calls continue from the last successful call.
- A validator runs the calls in order and compares each result. This replaces the rule that a
  batch must not touch a contract of an unapplied ancestor.
- After the sections are stored, the node writes only the last state of each changed contract.
  After a stop between the two writes, the node replays the missing calls from the DAG.

## Limits

- Batch budget: the sum of `instructions` multiplied by the number of executions of each
  transaction. The first contract transaction always fits. Select the value from measurements on
  storage1: the worst batch must stay well below the proposal timeout (4 s).
- One sender has a limited share of a batch when other senders wait.

## Acceptance

- Many senders and one receiver, many contracts, nested calls, a failed call in the middle,
  deploy then call, upgrade then call, a checkpoint inside a batch.
- Two unapplied ancestors that change one contract.
- A wrong sequence, a skipped call, a reordered call and a wrong result are rejected.
- Leader change, restart after the section write, catch-up sync and a fresh replay give the same
  state hash on each node.
- Mutation checks for each rule. A stand run with balances and the total supply compared on each
  node, and a 6-hour run with load.
