# Secret chats (Signal-like)

Status: the session library, the engine above it, invitations and online delivery by broadcast
are implemented and tested (`secret_session`, `secret_payload`, `secret_engine`, `secret_invite`,
`secret_flood`, `secret_store`, run by `tests/secret_session.py`),
and `SecretChatService` puts them on the network. The first app screen is an online conversation
started from a regular chat. Decisions of 2026-11-23, review fixes of 2026-11-24, online delivery,
invitations and probing of 2026-11-25, release review of 2026-11-27 (proven answers to invitations,
the inbox, the queue for a person, key changes, limits, expiry of skipped keys, the store) and its
second round (invitations and those looked at kept across a restart, restarts by invitation only
when newer than the chat, hellos sealed again, capped re-acknowledgements, the inbox before any
save, one waiting invitation per inviter and a budget charged only for one's own, logs without
people, ids given by the application and starting over with a person).

## Goal

End-to-end encrypted one-to-one chats where the EXC network only **carries** data. Everything
else (identity material, ratchet state, messages) lives on the device. Nothing goes through
DFS: a DFS write broadcasts `owner_id` and `actor_id` in plaintext, which would publish who
talks to whom even if the payload is encrypted.

## Scope of v1

- **Online only.** A message is delivered when the recipient is reachable at that moment.
  No store-and-forward on nodes (see "Later" for the mailbox).
- Text only, 4 KiB per message. Media and files come later and will not use DFS either.
- One device per secret chat (like Telegram secret chats). No fan-out, no linked devices.
- One-to-one only.

## Threat model

- Every relaying node sees the ciphertext in transit and a dishonest one can keep it forever.
  Deletion by a node is never part of the security argument.
- Security therefore rests on cryptography alone: Double Ratchet gives forward secrecy
  (message keys are deleted after use) and post-compromise recovery (each DH step heals).
  A recorded blob without the keys is useless, and a stolen key opens one message, not the
  history.
- What a recording node must not learn from a blob: the recipient, the sender, the link
  between two messages, the length. Those are format requirements below.
- Known weak spots, accepted for v1 and listed so they are not forgotten:
  - first message without one-time prekeys has weaker forward secrecy until the first reply;
  - recorded blobs are safe from a future quantum computer (PQXDH puts an ML-KEM-768 secret
    into the root of every session), but the ratchet itself heals after a compromise only
    against a classical attacker: each DH step is X25519. Signal closes this with SPQR, a
    post-quantum ratchet beside the Double Ratchet; not done here;
  - authentication is not post-quantum: a quantum attacker who is active at the start of a
    session can pose as the other side. That is so in PQXDH itself.

## Cryptography

All primitives are in libsodium (1.0.22 or later, which has ML-KEM-768); there is no libsignal
in the tree. The protocols are implemented from Signal's specifications, not from their code.

- Identity: the per-secret-chat identity key (Ed25519) is derived from the profile seed by BLAKE3
  in its key derivation mode with its own context, separate from `chat_main` and every per-chat
  actor, so it cannot be linked to the regular chat identity.
- Hashing: everything the secret chats derive or hash themselves is BLAKE3, the hash of the rest
  of the core (`secret_util.h`: key derivation mode with one hardcoded context per purpose, keyed
  mode, plain hash). BLAKE2b is left only inside libsodium's own constructions (the sealed box of an
  invitation). HKDF-SHA512 and HMAC-SHA256 stay where the Signal specifications name them.
- Session start: PQXDH (Signal's specification, revision 3) with curve X25519, hash SHA-512,
  pqkem ML-KEM-768 and info `SecretChat_CURVE25519_SHA-512_ML-KEM-768`. The bundle has the
  identity key, a signed X25519 prekey and a signed ML-KEM-768 prekey (the specification's
  last-resort PQSPK); there are no one-time prekeys. SK = HKDF(0xFF*32 || DH1 || DH2 || DH3 ||
  SS); the same expansion also gives the two header keys. The ML-KEM prekey is signed under its
  own label with a byte naming the KEM, so its signature cannot stand for the X25519 one.
  ML-KEM binds its public key into SS, so the key is not added to AD.
- Session: Double Ratchet. X25519 DH ratchet, HKDF-SHA512 root chain, HMAC-SHA256 message
  chains, XChaCha20-Poly1305 messages with a random nonce, encrypted headers. Bounded skipped-key
  window for out-of-order delivery: at most 100 keys skipped in one chain and 1000 kept in all, and
  the keys of a chain are dropped once the session has turned the DH ratchet five times more (as
  Signal keeps five old receiving chains; the step counter is part of the saved state). A skipped
  key is found by the mailbox id its message came under, so a forged envelope under a watched id
  costs one trial whatever the number of keys kept. The sender's side of the same rule: a message
  or a hello still waiting for its receipt after three DH steps is sealed again in the current chain
  with its id, before the other side can have dropped the key of the old bytes.
- Key material (DH outputs, root and chain steps, skipped keys, serialized states) is wiped after
  use on every path, and buffers that hold it are reserved in full first, so growing them leaves
  no copies in freed memory.
- Prekey bundle is public key material, published in the public `ChatProfile` dictionary that
  already exists. It reveals nothing beyond the profile.
- Verification: a safety number (BLAKE3 of both identity keys, in order) as 60 digits and as 16
  emoji (128 bits), and a QR code that carries the full identity key.
- Wire version 3. A first message carries the ML-KEM ciphertext (1088 bytes) beside the
  ephemeral key, inside the seal to the signed prekey.

## Local storage

`SecretStore` (`secret_store.h`): one file per record in a folder of the profile, each sealed with a
key of the device (XChaCha20-Poly1305). The key comes from the platform key store, never from the
seed, so restoring the seed elsewhere brings no secret chat back. Losing the device loses the chats.

- File names say nothing: a file is named by a keyed hash (BLAKE3 keyed mode, key derived from the
  device key) of the record name, and the name itself is sealed inside the file. The record name is the
  associated data of the contents and the file name that of the sealed name, so a file copied or
  renamed over another record does not open. Records are listed by name prefix, read from the
  sealed names.
- A write goes to a temporary file that is flushed to the disk (fsync) before it replaces the
  record in one rename, and the folder is flushed after the rename.
- Records of the service: `state` (first messages already opened), `peers` (chat to chat_main),
  `chat:<chat>` (one per chat: session, queue, receipts), `queue:<chat_main>` (messages for a person
  with no chat open), `invites` (our invitations waiting for an answer, with the secrets of their
  prekeys), `seen` (invitations looked at, until when each is remembered), `inbox` (messages
  received and not yet taken by the application),
  `hist:<chat_main>` (the conversation as the application shapes it, by person, so it outlives a chat
  that ends or is replaced after a key change).

Expired messages (disappearing timer) are deleted from disk by the application, not hidden.

## Sharing the network with other applications

`Custom` messages are the application channel of the network, and other applications use them
too. Without a namespace a node of one application hands the other's payloads to its own parser
and drops what it cannot read, which breaks relaying through it. `CustomMessage` therefore
carries an `app` tag:

- Empty tag: the legacy untagged form, handled exactly as before.
- Tagged message: `NetworkManager::register_custom_app(tag, relay)` claims a tag. A claimed
  tag is delivered to `customMessageReceived` (and relayed when `relay` is set); an unclaimed
  tag is relayed untouched and never reaches another application's handler.
- A tagged message larger than `MaxTaggedCustomBytes` (16 KiB) is dropped: neither delivered nor
  relayed. Tagged traffic is new and has no reason to be large.
- Secret chat claims `CustomAppSecretChat` (`"secret-chat/1"`) with relay off: its messages go
  to one connection at a time (see the transport below) and are never passed on.
- Wire compatibility: the field is the last element of the MessagePack array. An old node reads
  only `owner` and `data` and ignores the rest; a new node reading an old message sees an empty
  tag. Checked in both directions. An older node of another application still hands a tagged
  message to its own handler, which refuses it (next section).

### Older applications must not be disturbed

Applications released before secret chats stay on the network and must neither crash nor act on
secret traffic. The rule for the `data` of a secret chat `CustomMessage` is: it is exactly one
MessagePack binary value (`custom_payload`). Other applications read `data` as one of a few
array structs, a map or a boolean; a binary value is none of them, so each parser throws an
exception the reader already catches, and the reader logs the packet as not its own and returns.
A wrapper in the shape of an array is not safe: MessagePack accepts an array with fewer elements
than the struct, so short payloads were mistaken for a message of the other application in a
test. `tests/secret_custom_compat.cpp` runs 20 000 random envelopes through five parsers shaped
like those of such an application with the real MessagePack library and checks both directions
of the tagged frame. Route messages (below) follow the same rule.

## Transport in v1: through the node, nothing stored

The envelope is the same whatever carries it: `mailbox_id (16 bytes) || frame`.

- `mailbox_id` is derived **per message** from the ratchet state of the pair, so two messages of
  one person never share an id and a node cannot link them by it. The recipient keeps an index of
  the ids it expects (one lookup per envelope, whatever the number of chats).
- The first message of a session has no ratchet ids yet. Its id is random except for the first
  byte, which is derived from the recipient's signed prekey, and the recipient tries to open
  every first message of its bucket.
- Sealed sender: the sender identity is inside the ciphertext; the outer layer carries only an
  ephemeral key.
- The plaintext is padded to fixed steps and the whole envelope is framed to fixed sizes
  (`frame_envelope`), so the length of the text does not leak and ordinary messages of one step
  look the same. A first message has sizes of its own: it carries the ML-KEM ciphertext, and
  hiding it among ordinary ones would add about 1.2 KB to every message, while the invitation
  that comes before it already shows that a session starts.
- Replay: an ordinary message is rejected by the ratchet (its key is used up). A first message
  carries the sender's time inside the encryption; one older than 3 days or dated more than a
  day ahead is not opened, and first messages opened in that window are remembered
  (`save_state`), so a recorded one cannot bring back a deleted chat.

### Starting a chat: an invitation to chat_main

Nothing is published for secret chats. A chat starts with an invitation (`secret_invite.h`) to
the chat_main actor of the other person, whose key is already public:

- The inviter makes a signed prekey for this one invitation and sends its bundle, together with
  both chat_main ids and the time, signed by its own chat_main key and sealed to the invited
  chat_main key (`crypto_box_seal`), padded to one size. Nothing outside the seal names either side.
- A device tries to open every invitation it receives. It keeps one only when it opens, names
  this chat_main, is within 10 minutes of its clock and carries a valid signature of an inviter
  whose key the device has. An unknown inviter's key is asked for from the network at most once a
  minute, and the next resend of the invitation opens once it is here. The person is asked.
- Taking it starts a session on the prekey of the invitation. Its first message (an answer, no
  text) carries a signature by the invited chat_main key over the invitee's secret chat identity
  key, the prekey of the invitation, the inviter's chat_main id and the invitee's chat_main id
  (`sign_invite_answer`, ids framed with their lengths). The prekey alone proves nothing: it is
  public key material, and whoever got hold of it could answer. The inviter's engine asks before it
  takes the chat (`EngineConfig::admit_chat`): the answer must arrive on the prekey of one of our
  invitations and its signature must hold with the key of the chat_main that invitation was sealed
  to. Otherwise the first message is neither answered nor remembered and the invitation stays open.
  A taken invitation's prekey is forgotten. The safety number is there to compare anyway.
- An invitation from a person with whom an answered chat is open under the same identity key means
  that side lost its session (a new phone with the same profile, a reinstall: the identity key
  comes from the seed). It is taken at once and what waits for that person moves into the new
  session. A replay cannot pose as one: invitations are signed by chat_main, dated within ten
  minutes, each is taken once (invitations looked at are remembered across a restart, see below),
  and it counts only when it is dated after the latest time that side put on anything read from it
  in the chat (`Engine::last_heard`, `invite_restarts_chat`; both are its clock). A copy recorded
  before the other side last spoke is ignored, without asking and without being remembered (a later
  copy of a real restart carries a later time). Under another identity key the person is asked.
- Invitations looked at are remembered for 30 minutes (a copy opens within 10 minutes of the time
  it carries), across a restart too (`seen`, with until
  when each is remembered), so one taken before is not taken again after the application starts
  again. Those still waiting for an answer are not kept: after a restart they are asked about
  again. Invitations from others that are not answered are dropped after 15 minutes. At most 20 wait for an answer, and at most one per inviter:
  a newer one (by the time it carries) replaces the older, which is reported expired, and an older
  one is dropped without being remembered. So one person, however many invitations they make,
  takes one place and cannot keep others out (`InviteBook::keep_incoming`).
- An invitation is sent again, sealed with the current time, at 5, 15, 30, 60, 120 and then every
  300 seconds. Unanswered 15 minutes after it first went out, the messages waiting for the person
  are reported not delivered yet ("waiting"), and the invitation keeps going out every 300 seconds
  for as long as anything waits for that person (a day at most), so a person who comes back any
  time within the day is reached without the sender doing anything; with nothing waiting it
  expires then. One made while the device is offline waits for the connection (unsent, it goes
  when the queue it was made for gives up, after a day). Writing to the person again, "try again",
  a fresh message of theirs in an ordinary dialogue (see Presence below) and connecting again send
  it at once and at the short pauses again.
  One whose other side's key is not here yet is kept and sent as soon as the key is. A declined one is simply not answered, so the inviter does not learn
  whether the other side is online. When both invite each other, the side with the smaller chat_main
  id takes the other's invitation.
- Every device tries to open every invitation it hears (one X25519 operation each), as it cannot
  tell which are for it before. Two limits per minute (`secret_flood.h`), beyond which an invitation
  is dropped unopened and gets through when it is resent:
  - attempts to open, whatever comes of them: at most 600. It only caps the work and is generous on
    purpose: every invitation on the network is heard, 4 times in its first minute and 8 times in
    its 15 minutes, so the cap holds invitations back only when some 150 start within a minute or
    some 1100 run at once;
  - invitations that open here (sealed to this chat_main): at most 10 from one sending profile
    (`CustomMessage::owner`, random when the sender goes out anonymously as now, so in practice the
    total applies) and 120 in all. Only these are charged: invitations for others, or junk, cannot
    use up what is left for one's own. Someone who seals junk to this chat_main can use it up, for
    this device only.
- No per-chat actor is made: nothing is written to the DFS.

### Transport now: broadcast

The network's nodes do not route secret chats yet, so for now envelopes and invitations go to the
whole network (`secret_flood.h`): a tagged `Custom` message (`secret-chat/flood-1`) sent
`Broadcast`, one MessagePack binary value with a version, a kind (envelope: mailbox id and framed
envelope; invitation: the sealed invitation) and nothing else. Older nodes do not know the tag and
pass it on; newer ones register it as relayed. Each device keeps what it can open: an envelope
under a mailbox id its engine watches, an invitation that opens with its chat_main key.

The price, accepted for now: every device gets every envelope (framed to a few fixed sizes). The
network message does not name the profile: each goes out under a throwaway sender id, node
identifier and signing key (`NetworkManager::send_anonymous_broadcast`; relays do not check the
sender of what they pass on), and the `owner` of the Custom message is random. The first node a
device is connected to still sees the connection a message came on and its time, and can pair two
devices connected to it by timing; nothing is readable.
The volume stays small because nothing is resent message by message (see probing below).

### Transport later: through the node

Flooding envelopes to everyone does not scale: every envelope would reach every phone, and a burst
at start would hit all of them. Once nodes route, a device talks to the node it is connected to
(a first version, `secret_route.h`, was written and tested and then taken out while no device
used it; it is in the history before the commit that removed it). Every route message is one MessagePack binary value in a tagged `Custom`
message sent `Focused` to one connection; its body is a version byte, a kind and fixed fields:

| Kind | Direction | Fields |
|---|---|---|
| KeyRequest | device to node | none |
| Key | node to device | the node's routing key (X25519) |
| Subscribe | device to node | node key, identity key, time, Ed25519 signature by the identity |
| Subscribed | node to device | identity key, status: ok, bad signature, stale, wrong node, limit |
| Send | device to node | node key (zero: the receiving node), sealed address, envelope |
| Deliver | node to device | envelope |

- **One mailbox per person**: `person_mailbox(identity key)`. Whoever knows the identity key, which
  is in the bundle and is the id of the chat, computes it, so an answer needs no extra address and
  the first message carries none. One subscription per connection covers every chat, and the node
  does not see which chat an envelope belongs to.
- **Subscribe**: when a connection opens the device asks for the node's routing key and
  subscribes with a signature over that key, its identity and the time. The node accepts it only
  for its own key and within 5 minutes of its clock, so a subscription cannot be replayed on
  another node, and only the owner of an identity can receive for it.
- **Send**: the device seals the recipient's mailbox to the routing key of the node that delivers
  (`crypto_box_seal`) and sends to one node only. That node opens the address, hands the envelope
  to every connection subscribed to the mailbox (a person may be connected twice for a moment)
  and keeps nothing. Nobody subscribed: the envelope is dropped, and the sender's engine reports
  "not delivered".
- **Two hops later**: with one node the sender's node and the recipient's node are the same. The
  node key in a send names the node that should deliver; once there are several, the sender's
  node hands the send over to it and, the address being sealed to the other node, never learns
  the recipient. The format does not change for that; routing between nodes is not written yet,
  and a send for another node is refused.
- **What a node knows**: every network message is signed by the main actor of the profile and
  carries its id, so the node a device is connected to knows who sends. With one node it also
  opens the address: it learns who writes to whom and when, never the content. Splitting the two
  takes at least two independent nodes (see above).
- **The node of a device**: a device subscribes at every node it is connected to and sends through
  one, preferring the one marked preferred. A full node also routes for its own device
  (`LocalConnection`), receiving only.

Limits on the node, per connection: 4 mailboxes, a mailbox at most on 4 connections, 200 000
mailboxes in all; sends in bursts of 40 and then 2 a second; key requests and subscriptions in
bursts of 8 and then one per 5 seconds; a route message of at most 4608 bytes (the largest
envelope fits). Anything over a limit is dropped and the connection is logged once a minute.

The device runs the engine in an online setting (`online_engine_config`): sessions, queues and
the engine state are kept in the store when the device has a key for it (see Local storage) and
come back after a restart; without one they live in memory only. A message is tried at once and after
2 and 6 seconds. If it is still not acknowledged the other side counts as **away**:

- everything waiting for it is reported as not delivered yet ("waiting") and is not sent again
  message by message;
- one **probe** goes out instead, at 5, 15, 30, 60, 120 and then every 300 seconds: in an answered
  session it is a hello, sent byte for byte again until it is acknowledged (so probing never moves
  the session past the ids the other side watches) and sealed again only once the session has taken
  three DH steps since (see the hello below); before an answer it is the first message;
- anything read from the other side, the acknowledgement of a probe included, means it is back,
  and so does the hello read before that it says again on connecting (see the hello below):
  the queue goes out 4 at a time, the next batch two seconds later, each message with its own
  short retries again;
- a message written while the other side is away waits without being sent and brings the next
  probe forward to 5 seconds; "try again" sends a probe at once and starts the pauses over;
- a chat saved while the other side was away (messages marked failed) comes back away after a
  restart and is probed at once, so delivery resumes without the other side announcing itself;
- waiting messages are dropped after a day.

Times are the wall clock: the same `now` dates every payload, which the other side compares with
its own clock, and the plans saved with a chat must mean something after a reboot, which a
monotonic clock does not. The engine does not let a clock that goes back hold anything up instead:
nothing is ever planned further ahead than the longest pause, so a plan beyond that is taken as due,
and the limits on answering count from the new reading.

An acknowledgement comes from the other device itself while both are online, so "delivered" means
the person's device has the message. The identity key is derived from the profile seed with its
own label, so it, the person mailbox and the safety number survive a restart. A device without a
store loses its chats with a restart; the other side keeps probing until it is invited again. A
reinstall that keeps the seed keeps the identity key too; its invitation restarts the chat on the
other side (see above).

Presence and delivery state:

- There is no presence registry and no "is X online" query: a query would tell nodes who looks
  for whom. Online is proven only by an acknowledgement that arrives.
- Message states: sending, delivered (acknowledgement received), optionally read. Without an
  acknowledgement the sender resends with growing pauses (seconds online, minutes with the engine
  defaults) up to a limit, then shows "not delivered".
- Hello: when a device connects to the network it sends each secret contact a short ratchet
  message "I am here". A contact that receives it flushes its queue to that person at once, so
  delivery only needs the two online windows to overlap, whichever side connects second. Relays
  see an opaque envelope like any other. The contact learns that the sender is online, so this
  is a setting; with it off no hello is sent and the queue goes out on the timer alone.
  A hello has an id and is acknowledged. Until then every connection sends the same hello
  again, not a new one: new hellos lost while the contact is away would each use up one of the
  ids it watches, and after enough of them the chat could not be read any more. A hello still not
  acknowledged when the session has taken three DH steps since it was sealed is sealed again in the
  current chain under the same message id (the step is saved with it): the contact drops the key of
  the old bytes after five steps, and a hello sent byte for byte after that would never be read nor
  acknowledged. Hellos go only
  to chats that are accepted and answered, not to strangers, and only to chats where something was
  sent or read in the last 30 days. The same hello arriving again (its receipt was lost, or it is
  replayed) sends the queue again at most once every 5 minutes, counted from the last time a
  repeated hello did; a new hello always does. It is the usual case after a short visit: the
  contact opens the app, its hello is read here, it closes before our receipt arrives, and the next
  time it connects it says the same hello. A contact away by then is taken as back.
- What goes out the moment a device connects is often lost while the connection is still being set
  up (seen on the live network). Four and fifteen seconds after connecting the device says again
  what is still unacknowledged: hellos byte for byte, probes of contacts away, our invitations.
- A fresh message (two minutes old at most, by its own clock) of the other side in an ordinary
  dialogue means it is online now: a chat with it that waits (away or with messages out) is probed
  at once, and without a chat our invitation goes at once. At most once every 10 seconds per person
  (`SecretChatService::peer_active`). Nothing is sent for it when nothing waits.
- Messages that cannot be delivered before the windows overlap wait on the sender's device, at
  most a day. Removing that limit is what the later mailbox is for.

Abuse control in v1: nothing is stored on nodes, so storage cannot be filled; tagged messages are
capped at 16 KiB and the node limits each connection as listed above. On the device the engine
bounds what it keeps: messages waiting per chat (100 online, 500 with the engine defaults), at
most 20 chats started by strangers that are not accepted yet (more first messages are dropped),
at most 20 invitations waiting for an answer (one per inviter), invitations tried per minute (600) and opened here per
minute (10 per sending profile, 120 in all), 100 messages waiting per person with no chat, 1000
messages in the inbox,
and when the contact shows up the queue goes out 4 at a time online (32 with the engine defaults).

## Messages above the session: receipts and reactions

`secret_payload.h` defines what the encrypted body carries. Everything the person does is a
typed payload with a fixed layout and strict decoding (valid UTF-8, bounded sizes, no trailing
bytes):

- **Text**: message id, optional reply-to id, sender timestamp, text up to 3900 bytes.
- **Reaction**: its own id, the id of the message reacted to, an emoji of at most 32 bytes or a
  removal flag. Setting and taking back are both messages.
- **Receipt**: delivered or read, up to 32 message ids. Delivered is one tick, read is two.
- **Hello**: "I am here", with an id so it can be acknowledged.

- **Answer**: the first message of a session that takes an invitation: an id and the proof of the
  invited chat_main (see above), no text.

Every payload carries the sender's time (payload version 3). `Payload::encode` refuses what the
decoder refuses (sizes over the limits, invalid UTF-8, a zero id, an empty receipt) instead of
cutting a length to fit its one-byte field.

Text and reactions are tracked: they have an id and stay in the sender's queue until a delivery
receipt names them. The id can come from the caller (`Engine::send_text(..., mid)`), so the
application knows a message by one id from the moment it is written; an id the chat sent or
queued already is refused. Receipts are sent once. Every delivery receipt also names the latest 15
messages received, so a lost receipt is made up for by the next one. The same message arriving
again is acknowledged again, because the first acknowledgement may have been lost, with the very
receipt sent for it at first (the same bytes, so a replay costs the ratchet nothing), but at most
8 times per message with growing pauses (at once, after 1 minute, 10 minutes, an hour, then every
hour): a relay that replays envelopes could otherwise make the recipient answer whenever it likes
and so find out who it is. That copy is not saved; after a restart a new receipt is made instead,
at most once per 10 minutes in a chat, as it takes one of the ids the other side watches. The
repeated message is not shown twice. A read receipt is accepted only for a message this side
sent.

`secret_engine.h` is that logic without a network, clock or storage: envelopes come in as calls,
time as an argument, and everything else goes out through callbacks (transport, events, saving a
chat and the engine state). Resends send the same bytes, never a re-encrypted copy, until the
session has taken three DH steps since they were sealed (see Cryptography). A message that
used up its attempts is reported once as failed and is still tried every 15 minutes, so delivery
does not depend on the peer announcing itself; after 7 days it is taken out of the queue and
reported as given up.

Nothing made with a new ratchet state is sent before that state is saved (`save_chat` returns
false: the message waits in memory and goes out with the first save that works). The body nonce
is random, not derived from the message key, so even a state restored from an older copy, which
uses a message key again, never repeats a keystream.

Both sides may start the chat at the same moment. The start made by the side with the smaller
identity key wins on both devices; the other side moves its waiting messages into that session,
sealing them again with their original ids, and the first texts of both sides are shown once.
The losing side's own first message may arrive after that side has moved into the winner's session
and acknowledged there; it must not replace the live session. Each chat therefore keeps the latest
time the other side put on anything read in the current session (saved with the chat), and a first
message dated no later than that is not a restart. A peer that starts again after the chat was
answered (a reinstall) is dated later and replaces the old session the same way, keeping the queue.
Starting a chat with someone who already has one here does the same on our side: what still waited
goes on in the new session after the first message, with the same ids. A start dropped because too
many requests wait is not remembered as seen, so it opens when it is sent again.

A lost message whose successors arrived is still accepted when it is sent again: the mailbox
ids of passed-over messages stay in the list the recipient watches. The tests with 30% loss and
reordering found this; without it a message lost once was ignored forever.

## The service and the application

`SecretChatService` puts the engine on the network for a signed-in profile and talks to the
application in hex ids, every notice about a person carrying its chat_main id (`peer`).

- **A person, not a chat**: `send_to_peer(peer, text, ttl_s, topic, mid)` returns the message id at
  once. `mid` is the id the application gave the message (16 hex digits; a new one when empty) and
  is used in the queue and in the chat alike. An id already queued for that person or used in the
  open chat is refused with `DuplicateId` and nothing is sent, so the application may hand a message
  over again (after a restart) without it going out twice. With a chat open the text goes into it
  under that id. Otherwise it waits in that person's queue (at most 100, saved as `queue:<peer>`), an
  invitation goes out unless one is pending (an invitation from that person waiting for an answer
  is taken instead), and once the chat opens the queue follows in order with the same ids. An
  invitation that expires (connected or not) reports the queued messages as Failed; they stay
  queued, and `send_to_peer` or `retry_peer` invites again. Queued messages are given up after a
  day. `cancel_message`, `waiting_for_peer`, `retry_peer` and `chat_of` work on both queues by
  person; `mark_read` needs an open chat (`UnknownChat` otherwise).
- **Our invitations survive a restart**: each is saved (`invites`) before it goes out, with the
  X25519 and ML-KEM secrets of its prekey, and comes back in `start_client` with its prekey given
  to the engine again, so an answer that arrives after a restart still opens and the queue moves.
  It is sent again at once and expires on its original schedule. A person with queued messages not
  reported as failed yet, no chat open and no invitation of ours pending (it could not be made, say
  before the chat_main key was here) is invited again, looked for every 5 seconds; messages already
  reported failed wait for `send_to_peer` or `retry_peer`, so an expired invitation is not made
  again and again. The one exception is the device connecting again (once per connection, the start
  included): the invitation may have expired while it was offline, so whoever has failed messages
  waiting, no chat and no invitation pending is invited once more.
- **Starting over**: `restart_peer(peer)` is for a person who asked to start again. The open chat
  with them ends (its session and saved record; their history and the inbox stay), what still
  waited in it goes back to their queue as it was written, with the same ids and before what waited
  outside the chat, and they are invited again with a new invitation (one of theirs waiting is taken
  instead). On their side the invitation restarts the chat under the same identity key (see
  "Starting a chat"), and the queue follows in the new session. Without an open chat it only
  invites again.
- **Inbox**: a message that arrives is written to the inbox (saved) before the engine acknowledges
  it, so "delivered" on the other side never comes before the message is stored here. It is also
  written before anything else is saved or sent for the envelope it came in (the session past its
  key, the state that remembers a first message, the queue that goes out because the other side is
  back): saved the other way round, a crash in between would lose it. The application moves
  `inbox()` entries into its history and then calls `clear_inbox(mids)`.
- **Key change**: a chat that opens with a person who has a chat here under another identity key
  ends the old chat (its session, saved record and peer entry) and carries nothing of its crypto
  along; what still waited in it is sealed again in the new chat with the same ids
  (`Engine::move_queue`). The notice `KeyChanged` names the new chat in `chat` and the old one in
  `text`, so the application can ask the person to compare the safety number again.
- **History by person**: `put_peer_history`, `peer_histories`, `remove_peer_history` keep the
  application's conversation as `hist:<peer>`, untouched by a chat that ends or changes key.
- **Logs** do not tell who talks to whom: no chat_main id, peer or identity key is written, at most
  the first 8 hex digits of an invitation or a chat id.

## Later: mailbox for offline recipients

Not part of v1. Decisions taken in discussion, to be revisited:

- Full nodes keep envelopes for at most a TTL (7 days) and serve them by `mailbox_id` to a
  recipient who proves ownership of the mailbox key. Delivery goes to **all** full nodes, so one
  online node is enough.
- Every node expires envelopes by `created_at + TTL` on its own, with no coordination, and a
  node that was offline expires old entries when it returns. An acknowledgement gossiped to the
  network lets nodes delete earlier; this is an optimisation only.
- Because a dishonest node can keep blobs, the per-message ids, padding and the post-quantum
  start above are required before this is enabled, not optional.
- Cost: storage and traffic multiply by the number of full nodes, so a mailbox is a shared
  space in the sense of `POW_ANTISPAM.md`. Candidates: envelope size cap, quota per mailbox id
  and per sender window, a light memory-hard proof of work per envelope (under about 0.5 s on a
  phone). Not decided.
- Alternative with fewer copies: only K nodes chosen by hash of the id or by where the
  recipient is connected. It lowers the exposure but not to zero and adds trust in those nodes'
  availability.
- Open: how the mailbox key is rotated; whether the backend can enforce quotas without being
  able to link envelopes to senders.

## Phases

0. This document.
1. Library: PQXDH, Double Ratchet, per-message ids, padding, local store, safety number.
   Unit tests, no network. Done except fixed test vectors and the local store.
2. Transport: invitations to chat_main and online delivery by broadcast, probing an away contact
   (in use); delivery through the node a device is subscribed at (done and run on the stand: a hub
   and two devices, first message and answer, a burst, safety numbers, an offline recipient, a
   device and the hub restarting; not used by devices yet). Left: handing over between nodes, a
   sender key that does not name the profile.
3. App: an online conversation started from a regular chat, with delivery states, retry and the
   safety number (first screen). Left: a list of secret chats, disappearing timer, notifications.
4. Media.
5. Mailbox for offline recipients, post-quantum hybrid.
