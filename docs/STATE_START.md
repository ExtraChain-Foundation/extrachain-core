# Start from a signed state

Experimental, branch `experiment/state-start-20261231`. Off by default.

A new full node replayed every block of the chain: 37 minutes for the first 43 hours of the test network, and as much
again for each two days more. With `EXC_STATE_START=1` it takes the state that the participants signed at the end of the
last epoch and goes on from there. On the stand the state is in after 1.2 to 1.8 s, and the node follows the network a
few seconds later.

| Variable | Effect |
| --- | --- |
| `EXC_STATE_START=1` | An empty full node, and one that is six or more epochs behind, begins with the signed state |
| `EXC_KEEP_EPOCHS=N` | A full node keeps the blocks of the last N epochs (7 at least) and deletes the older ones |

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
3. stores it. The epoch history is the last file: a stop before it begins the state start again;
4. follows the network with the usual finality proofs.

## Who can lie, and what happens

| Attack | Answer |
| --- | --- |
| Another balance, nonce, stake, reward or last block | Each is under a root in the signed state commitment. The test changes every field and 4000 random places |
| Zero balances or another spelling of the same state | Refused: one state has one spelling |
| Other participants of the next epoch | Nobody signed them in the last start, so they are derived from the stakes in the state. The sender of a false start is left for good |
| Another first section | One transaction with the signature of the network account, and nothing else is taken |
| A true but old state | It has to belong to the last epoch of the history, and the history of a second peer has to end there too. A node that gets an old one only has more blocks to fetch |
| A huge, endless or malformed answer | 128 MB at most, whole parts in order, structure bounds before anything is built |
| Many identities with false states | Participants of the epoch are asked first, the others in random order; a false state is recognised by its hash the second time |
| Silence | Five seconds, then the next peer |
| A second vote by a participant that lost its folder | It votes only in epochs that begin after its state start. A voting record outside of the folder still keeps it silent, as before |

On the stand eight nodes of nine lied, one kind after another: a changed balance, chosen participants, junk, a history
without its end, an endless state, silence. Every new node reached the right state. `tests/base_state_test.cpp` and
`tests/shadow_epoch_test.cpp` hold these and the other kinds.

## What it trusts

A replay from the first block checks that every transfer, reward and rotation followed the rules. The state start checks
that a quorum of each epoch signed the result. If a quorum of some past epoch worked together, or its keys leaked, it
could sign a state that the rules do not allow. Running nodes would not follow it, and a new node would. A release can
carry the hash of a recent epoch start to close this: then only epochs after the release rest on signatures alone. This
is not done yet and is a decision about the rules of the network.

## Limits

- A state with contracts or tokens is not written: their modules, states and checkpoints would have to come too. Such a
  network has no state start, and a node must not delete its old blocks there.
- A legacy token of the chain before consensus is not in the state: such a node refuses its import.
- The identifier of a peer is its own word until the consensus runs, so "participants first" is an order and no proof.
- The epoch history is 22 KB for each epoch, about 190 MB a year with epochs of an hour, and the file is written whole
  each time.
