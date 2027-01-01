# Start from a signed state

Experimental, branch `experiment/state-start-20261231`. Off by default.

A new full node replayed every block of the chain: 37 minutes for the first 43 hours of the test network, and as much
again for each two days more. With `EXC_STATE_START=1` it takes the state that the participants signed at the end of the
last epoch and goes on from there. On the stand the state is in after 1.2 to 1.8 s, and the node follows the network a
few seconds later.

| Variable | Effect |
| --- | --- |
| `EXC_STATE_START=1` | An empty full node begins with the signed state. So does one that is six or more epochs behind, after a peer has shown it those epochs |
| `EXC_KEEP_EPOCHS=N` | A full node keeps the blocks of the last N epochs (7 at least). Of the older ones it keeps the thinned records, see below |

## What is needed from the old blocks

Measured with a counter of reads on nine nodes with 20 transfers a second: a running node reads the first section and
nothing else older than an hour. Nodes without old packs and epoch archives voted for every block like the others and
came back from a restart in 4 to 10 s. The old blocks are needed for:

- a new full node without this start;
- a lost or damaged balance cache: without the older sections the node never voted again. Now the node keeps the balances
  that its chain begins with (`dag/base.msgpack`) and sums from them;
- a contract whose last checkpoint is old, see the limits below;
- old operations in the history of a wallet, and an audit from the first section.

## The state

At the start of each epoch every full node writes `consensus/base-state-<epoch>.msgpack` with the state after the last
block of the epoch before it: balances, nonces, the mining state, that block, and the first section. All nodes write the
same bytes. The three newest are kept and served in parts of 256 KB (`ConsensusBaseStateRequest`,
`ConsensusBaseStateChunk`). 100,000 accounts take 2.8 MB and 0.26 s to check, a million 28 MB and 4 s; the work is done
beside the consensus lock.

A new node:

1. takes the start document from the build and the starts of all epochs from a peer. Each start is proven by the
   participants of the epoch before it. A second peer has to know no later epoch;
2. takes the state of the last epoch from a peer and checks each part (`verify_base_state`);
3. stores it. A marker is there from the first file to the last: a stop in between begins the state start again;
4. follows the network with the usual finality proofs.

A node with a chain of its own keeps its consensus running until a peer has proven six later epochs. By the clock alone
a network that stands still looks the same as a node that was away, and validators that all left their consensus for a
state would never start such a network again. When no state holds, the node goes on block by block and looks again after
an hour.

## Who can lie, and what happens

| Attack | Answer |
| --- | --- |
| Another balance, nonce, stake, reward or last block | Each is under a root in the signed state commitment. The test changes every field and 4000 random places |
| Zero balances or another spelling of the same state | Refused: one state has one spelling |
| Other participants of the next epoch | Nobody signed them in the last start of a page. Each page therefore begins with the last start once more, a later start proves which version is true, and for the very last one they are derived from the stakes in the state. The sender of the false one is left for good |
| Another first section | One transaction with the signature of the network account, and nothing else is taken. The old hash joins the time and the note, so the time has to have 13 digits |
| A true but old state | It has to belong to the last epoch of the history, and the history of a second peer has to end there too. A node that gets an old one only has more blocks to fetch |
| A huge, endless or malformed answer | 128 MB at most, whole parts in order, structure bounds before anything is built. A new node first asks eight peers for the size and the hash of their state and begins with the smallest one, so a false state larger than the true one is not downloaded |
| Many identities with false states | Participants of the epoch are asked first, the others in random order; a false state is recognised by its hash the second time. A liar that names the hash of the true state spoils only itself |
| Silence, or a few bytes at a time | Eight seconds for an answer and 32 KB a second at least, then the next peer |
| A second vote by a participant that lost its folder | It is silent in the epoch of the state and in every epoch that begins before the node follows the live network, whatever its clock says. A voting record outside of the folder still keeps it silent, as before |

`tests/base_state_test.cpp` and `tests/shadow_epoch_test.cpp` hold these and the other kinds.

## Checked on the stand

Nine nodes, 20 transfers a second, epochs of two minutes, blocks of seven epochs kept.

| Check | Result |
| --- | --- |
| Eight nodes of nine lie, eleven kinds one after another, three new nodes for each | Each reached the right state. False state data takes 2 to 5 s, slow peers 4 to 7 s, silent ones 50 s |
| An endless state | Two new nodes of three were not ready after four minutes. With the comparison of offers 2 to 5 s |
| A new node killed twice in the middle of its state start | 18 of 18 were ready after the third start, the state in after 1.5 to 2.6 s |
| A participant that lost its folder and its voting record | State after 1.1 s, silent in that epoch, votes from the first block of the next one |
| A participant that lost its folder, the voting record outside stays | Follows the network and never votes; the log names the reason |
| A node with a short history that lost its balance cache | Votes 14 s after the start |
| A node frozen for 15 minutes, seven epochs behind | State 23 s after it woke up, votes again |
| The state of every epoch on all nine nodes | The same bytes |
| The audit of all nine nodes after three hours: sections, signatures, controls, and the balances and rewards from the kept state to the tip | No failure |

## The thinned history

Deleting old blocks alone would leave nobody who can check the network from its start. A node with state start or pruning enabled writes a
record of each epoch after the following epoch ends (`consensus/thin/epoch-<N>.thin`, `headers/consensus/thin_history.h`). With
`EXC_KEEP_EPOCHS` the blocks go later, and only when the record holds.

| Kept | Why |
| --- | --- |
| Each transfer, refused transfer, stake request and registration, whole, with the key of its account | An id is the hash of its key, so every signature can be checked. The wallet shows these operations |
| The sum of the rewards of each account, and the number of its last request | With them the balances and numbers meet the signed root at the end of the epoch |
| In how many mining periods each account proved its files | A summary of the honesty of a day: one account proved 6295 of 6309 periods |
| Sampled storage proofs with their settlements and, after activation, inclusion paths | They are checked again. A block of the next epoch chooses the period and the account, so nobody knows them while the proofs are made |
| Two blocks in a row around each pause of the network | A period without a settlement needs a reason. Without the two signed blocks a record could call an unpleasant period missing |
| The count of what is only summed up, and a hash of its hashes | Two nodes have the same bytes |

Storage proofs, settlements, presence messages, answers of the storage checks and refused mining requests are only in the
sums. The end of each epoch is in the epoch history already, with the signatures of its participants and the root of all
balances.

The verifier checks the committee of each epoch, signatures on the requests kept in full,
balances and request numbers at each epoch end, and the total reward against the emission limit.
It counts periods with a settlement and periods covered by signed pauses. For `slots` elapsed
periods it permits up to `4 + floor(slots / 100)` periods without either explanation. It reports
selected periods without a proof or a pause separately. Their count must fit within that gap.
A successful check can therefore have incomplete sample coverage. Review the counts before
pruning. Keep the archive for a full replay.

On a new network the first mining period can start with an empty storage registry.
Core freezes the provider set before applying registrations in the first eligible section.
When the sample includes that period, a node with the original finality proof can save
`consensus/thin/startup-finality.msgpack`. The checker verifies the activation block and
the time of its first child before classifying a sampled period as empty. This rule excludes
continuations. A missing file leaves the sample unconfirmed. An invalid file fails the check.
The file is local. A node that received only the thin records can lack this evidence.
The limits on unexplained periods still apply.

A path proves that a sampled proof was included. It cannot establish the validity of every reward
or the availability of the unsampled data.

With the original two samples and no paths, 53 epochs of the test network took 4.7 MB in place
of 3 GB. The check from the start document took 1.3 s. The previous estimate of 1 GB per year
plus 0.28 KB per transfer excludes the new paths and signed tree data.

- A full node with only `EXC_STATE_START=1` makes the records and keeps all blocks. A node with both settings unset keeps the blocks and can generate records offline.
- A new node takes the state first and works. Then it takes the state at the start of the network and the records one by
  one, and goes with them to its own state. A peer that sends a false one is left. A stop goes on where it ended.
- The history of operations that users see is read from the records once the blocks are gone. A node that does not have
  all records yet does not answer for the history, and the wallet asks another one.
- The rows of the index of operations, of the control index and the answers of old requests go with the blocks. They
  grew by 9 GB a year beside them.
- An epoch with contracts, tokens or legacy transactions has no record yet and keeps its blocks.
- No record tells of the blocks before the consensus: pruning leaves them where they are. A node with a state start
  does not have them, so it does not know the operations of that time.

On the stand half of the nodes thinned their history under 20 transfers a second and were killed meanwhile. Against a node
with all blocks they and a new node had the same 65,345 operations and the same rows of the index, none lost.

`extrachain-thin-history check <consensus folder>` does this check on any node, `attack <folder>` tries 38 lies against
its records, `compare <public-data> <public-data>` compares a full node with a thinned one, and
`make <public-data> <start document> <folder>` makes the records of a stopped node with all blocks.

Use `extrachain-thin-history check-proof-paths <consensus folder>` to verify the records and
test that the verifier rejects a missing path and a changed path. The command needs a sampled
proof with at least one sibling. It changes copies in memory only.
The per-epoch counts distinguish requested, selected and verified samples. The last three
mining periods are excluded because their payments can arrive later. For eight samples
with 30-second mining periods, allow at least eleven periods in each consensus epoch.

## Check a pruned node

Stop the nodes before comparing their data. Run
`extrachain-thin-history compare <archive data> <pruned data>`. Both directories must belong
to the same network. The comparison uses the signed epoch end at the section recorded in
`dag/base.msgpack`. It reads the thin records through that section, even if a local pack or
the hot store still has a copy of the old blocks. Check the subsequent sections for gaps.
Keep the original pre-consensus blocks on nodes that received them.

The local base records where pruning can begin. Core retains genesis, the boundary section
and all sections after it. It can retry an interrupted deletion after opening the base.
SQLite can reuse released pages without reducing the file size. Measure the remaining
rows and their payload bytes separately from file size.

## What it trusts

A replay from the first block checks that every transfer, reward and rotation followed the rules. The state start checks
that a quorum of each epoch signed the result. If a quorum of some past epoch worked together, or its keys leaked, it
could sign a state that the rules do not allow. Running nodes would not follow it, and a new node could accept it.
For state start, configure a [release checkpoint](STATE_CHECKPOINT.md) from two independent archives.
Later epochs still depend on their committees. Leave `EXC_STATE_START` and `EXC_KEEP_EPOCHS` unset on independent archive nodes.
Keep independent archives that can replay the network from the first block. Check an archive before
enabling pruning on other nodes.

## Activate the new commitments

Follow [the signal activation procedure](RULES_SIGNALS.md). The mining root changes when a nonempty
signal map first enters the commitment. Coordinate the section across the network.

The proof history changes consensus and the signed state format. It is off by default.
Build all validators and verifying nodes with the same CMake values before the selected epoch.

| Setting | Meaning |
| --- | --- |
| `EXTRACHAIN_EXPERIMENTAL_PROOF_ROOT=ON` | Include the proof history in the state commitment |
| `EXTRACHAIN_FIRST_PROOF_ROOT_EPOCH=1` | Start in the first epoch of a new chain. Select a future epoch for an existing chain |
| `EXTRACHAIN_PROOF_SAMPLES=8` | Request up to eight sampled periods per epoch. The default is two. The range is 1 to 64 |

Each block extends the tree of storage proof transactions in section order. Each leaf binds the
section and transaction hash. The tree resets at the epoch boundary. The last finalized state
commits the count, root, tree peaks and sample setting. The verifier uses the root of the epoch
that contains the proof. A settlement can refer to a proof from the preceding epoch. Proofs from
before activation have no inclusion path.

For independent uniform draws with a 1% invalid share, the chance of at least one hit in
`n` draws is `1 - 0.99^n`. At 48 draws it is 38.3%. It takes 299 draws to reach 95%.
Actual sampling selects periods and accounts. Pauses, short epochs and correlated errors
can change the result. Do not promise detection within a day.

## Limits

- A node that lost only its consensus folder and has the whole chain does not take a state.
- A state with contracts or tokens is not written: their modules, states and checkpoints would have to come too. Such a
  network has no state start, and a node must not delete its old blocks there.
- A legacy token of the chain before consensus is not in the state: such a node refuses its import.
- The identifier of a peer is its own word until the consensus runs, so "participants first" is an order and no proof.
- The epoch history is 22 KB for each epoch, about 190 MB a year with epochs of an hour, and the file is written whole
  each time.
