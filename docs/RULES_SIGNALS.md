# Activate the rules signals commitment

The mining root includes the rules signals from the active block end section onward.
The default section is 0, as in the state start experiment. An empty map adds no
entries to the root. The activation section does not change the calculation of voting
weight or the epoch in which a rules version takes effect.

## Choose a section for a running network

1. Replay the finalized chain with the deployed build. Check the first and last
   section with an accepted signal above version 1. Check the mining root and
   rotation at each finalized height.
2. Select a future block end section. The section must be a multiple of 20.
   Build every validator and verifying node with the same section.

   ```sh
   cmake -S . -B build -DEXTRACHAIN_RULES_SIGNALS_COMMITMENT_SECTION="$FIRST_COMMITTED_SECTION"
   ```

3. On a stopped copy of the complete chain, replay with the release build.
   Check that the signed roots below the selected section match. Run through
   the transition on the stand, including a nonempty signal map, a restart,
   and a new node starting from the signed state.
4. Upgrade the validators and verifying nodes before the selected section.
   Keep the software rules version at 1 during this upgrade. Enable the
   submission of signals for newer rules after all nodes use the same release.

An accepted signal before activation remains in the replayed state. The first
block at or after the section includes any signals still present. The default
setting is suitable for a new network whose initial rules commit the signals.
Use a release with a selected section if the deployed chain already has signals
in blocks that omitted them from the mining root.

## Keep the history until activation

A root below the selected section cannot authenticate the signal map. The release
replays local mining snapshots below that section from the installed history.
It can use a snapshot at or after the section after checking its signed root.

A new node can still replay the full history. It can start from a signed state
when the epoch end reaches the selected section. Keep the full history while
the network crosses the section. A node cannot prune up to a state below the
section. Copying an old snapshot alone cannot recover history that was already
removed.
