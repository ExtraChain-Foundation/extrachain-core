# Built-in start documents

`test-network/start.msgpack` and `main-network/start.msgpack` are the start documents that Core
carries (`cmake/ExtraChainConsensusDocuments.cmake`). A debug build or a build with
`EXTRACHAIN_TEST_NETWORK` carries the test network document; a release build carries the main
network document. A node of that network then needs no `consensus/start.msgpack` in its profile,
and a document in the profile cannot replace the built-in one.

The test network document starts protocol 9 at section 2604580 after the boundary 2604560: four
first participants of 1 ExC, epochs of one hour, and weight by stake alone for the first 24 epochs.
The main network document needs the values of the owner (`docs/OPEN_CONSENSUS.md`).
