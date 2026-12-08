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
- The ROCC mint right stays for now. ROCC is never stake.

## Parts

| Part | Content | State |
| --- | --- | --- |
| VRF | ECVRF-EDWARDS25519-SHA512-ELL2 (RFC 9381), `consensus/vrf.h` | Done, RFC vectors pass |
| Seats | Binomial seats from a VRF output, proposal rank, `consensus/sortition.h` | Done |
| Votes by seats | VRF proof and seats in votes, timeout votes, proposals and certificates; quorum by seats; proposal with the lowest rank after a short window | Done |
| Start document | Network, boundary section and its root, start time, sortition, stake rules, first participants, mining schedule; `extrachain-shadowctl verify-start` | Done |
| Stake state | Deposit, exit request, release after the evidence period, penalty by evidence; part of the mining state root | Done |
| Epochs | An epoch ends at the first block after its end time. The set of epoch `e + 2` comes from the final stake state of epoch `e`; `R(e+2) = H(R(e+1) ‖ y)` of the last block | Done |
| Removal | Governance, Recovery, `EpochChange`, trust anchor, activation manifest, committee documents, committee ceremony | Done. `extrachain-shadow-bundle` makes only the start document of a stand |
| Light client | Starts from the start document, follows the epoch history by pages, keeps the full history | Done |
| Storage weight | Slots, packing, checks, weight for each epoch, repair, 10% limit | Open. The weight after the bootstrap epochs uses the storage that mining proves now. The packing function and the answer time need the owner |
| Registries | Tokens, `token_allocations`, names, Thoth and toolchains in protocol state | Open |
| Clients | Console and RaccoonLine install no documents: Core carries the start document of its network (`resources/consensus`) | Done in Core. The test network document waits for the restart of the test network on protocol 9; the main network document waits for the owner values |
| Test network | Fault cycles, partitions, 1/3 faulty weight, long runs | Open. Core tests cover epoch changes, restarts and a light client |

The test values: epochs of 1 hour, an evidence period of 21 epochs, a penalty of 5%, and a minimum
stake and `k` for stands. Protocol 9 needs `shadow_consensus_v9` in the handshake. It does not read
the consensus documents, the safety stores, or the mining state of protocol 8.

## Data model

- `ValidatorRecord` gets `vrf_public_key`. The weight is set by the network.
- `ValidatorSet` gets `seed`, `expected_seats`, `quorum_seats`, and `proposal_seats`. The set of an
  epoch is calculated from the final stake state, not signed by a key. It has no `governance_*` fields.
- `Vote` and `TimeoutVote` get `sortition_proof` and `seats`. The signature covers both.
- `QuorumCertificate` and `TimeoutCertificate` get one proof and one seat count for each signer.
  A certificate needs `quorum_seats` seats.
- `Proposal` gets `sortition_proof`. Each participant with a proposal seat can propose. A node
  votes for the proposal with the lowest rank that it received in the proposal wait time.
- Each participant with weight checks each proposal and timeout of a view and keeps the lock on
  disk, also without a seat (stage 3, rule 1).
