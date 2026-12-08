# Built-in start documents

`test-network/start.msgpack` and `main-network/start.msgpack` are the start documents that Core
carries (`cmake/ExtraChainConsensusDocuments.cmake`). A debug build or a build with
`EXTRACHAIN_TEST_NETWORK` carries the test network document; a release build carries the main
network document. A node of that network then needs no `consensus/start.msgpack` in its profile,
and a document in the profile cannot replace the built-in one.

Neither file exists yet. The test network needs a new start document of protocol 9 at its next
boundary section (`docs/SHADOW_ACTIVATION.md`). The main network document needs the values of the
owner (`docs/OPEN_CONSENSUS.md`).
