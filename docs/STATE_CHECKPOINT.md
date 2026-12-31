# Release checkpoint for state start

A release can fix the history through a completed epoch. The checkpoint uses the
active start document hash and the header hash of the last finalized block of
that epoch. The start of the next epoch carries the finality proof for this
block. Core verifies that proof with the established committee and checks the
checkpoint before it downloads and installs the state.

Get the values from a fully verified archive. Compare them with an independent
archive before building the release. Publish the exact values with the release
and record the network, epoch, height, and source archives.

Set these CMake cache variables together.

| Variable | Value |
| --- | --- |
| `EXTRACHAIN_STATE_CHECKPOINT_START_HASH` | `hash_start_document` for the network that uses state start |
| `EXTRACHAIN_STATE_CHECKPOINT_EPOCH` | The number of the completed epoch |
| `EXTRACHAIN_STATE_CHECKPOINT_HEADER_HASH` | `hash_header` of the last finalized block of that epoch |

Use 64 lowercase hexadecimal characters for each hash. If the build sets
`EXTRACHAIN_START_DOCUMENT_HASH`, use that same value for the checkpoint start
hash. Leave all three checkpoint variables empty for a build without a release
checkpoint.

With a checkpoint set, state start requires history through the start of the
following epoch and the correct finalized header. Core can continue ordinary
replay when it cannot take a signed state. The setting is part of the build.
Updating a checkpoint requires a new release. Recovery keeps the usual proof
checks, and the epochs after the checkpoint still depend on their committees.

The `extrachain-thin-history check` command applies the same checkpoint when
it reads an archive. It verifies the epoch that selects each sample before it
checks that record. It requires a contiguous record sequence starting at
epoch 1 and prints the final section and number of checked epochs. The final
`checkpoint` line applies to the last epoch whose thinned record the check
accepted. A later signed transition can select a sample without extending
that checked range.

To compare archives, choose the same completed epoch in each independently
verified history. If the thinned records end at different epochs, use
`extrachain-thin-history cut <consensus folder> <new folder> <epoch>` to copy
each history through the selected epoch into a separate directory. Run
`extrachain-thin-history check` on each resulting directory. Verify the expected
final section and compare all three checkpoint values.

| CLI field | Release build value |
| --- | --- |
| `start_document_hash` | `EXTRACHAIN_STATE_CHECKPOINT_START_HASH` |
| `epoch` | `EXTRACHAIN_STATE_CHECKPOINT_EPOCH` |
| `finalized_header_hash` | `EXTRACHAIN_STATE_CHECKPOINT_HEADER_HASH` |
