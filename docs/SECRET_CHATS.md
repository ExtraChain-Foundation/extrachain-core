# Secret chats (Signal-like)

Status: the session library and the engine above it are implemented and tested
(`secret_session`, `secret_payload`, `secret_engine`, run by `tests/secret_session.py`). They are
not connected to the network or the app yet. Decisions of 2026-11-23, review fixes of 2026-11-24.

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
  - X25519 is not post-quantum, so blobs recorded today can be opened by a future quantum
    computer. Signal added a post-quantum key agreement (PQXDH) for this reason.

## Cryptography

All primitives are in libsodium; there is no libsignal in the tree.

- Identity: the per-secret-chat identity key is derived from the profile seed with its own
  label, separate from `chat_main` and every per-chat actor, so it cannot be linked to the
  regular chat identity.
- Session start: X3DH with identity key, signed prekey and (later) one-time prekeys. v1
  publishes identity key + signed prekey only, and the signed prekey is rotated.
- Session: Double Ratchet. X25519 DH ratchet, HKDF-SHA512 root chain, HMAC-SHA256 message
  chains, XChaCha20-Poly1305 messages with a random nonce, encrypted headers. Bounded skipped-key window for out-of-order delivery.
- Prekey bundle is public key material, published in the public `ChatProfile` dictionary that
  already exists. It reveals nothing beyond the profile.
- Verification: a safety number (fingerprint of both identity keys) as digits and QR.
- The wire format reserves a slot for a second, post-quantum key encapsulation so it can be
  added without a format break. libsodium has no such primitive; a separate library is needed.

## Local storage

Encrypted SQLite on the device: sessions, skipped keys, messages, per-chat settings. The key
is wrapped by the device keystore and by the app passcode when one is set. Losing the device
loses the chats. Expired messages (disappearing timer) are deleted from disk, not hidden.

## Sharing the network with other applications

`Custom` messages are the application channel of the network and the VPN application uses
them too. Without a namespace a node of one application hands the other's payloads to its
own parser and drops what it cannot read, which breaks relaying through it. `CustomMessage`
therefore carries an `app` tag:

- Empty tag: the legacy untagged form, handled exactly as before (the VPN keeps working with
  no change).
- Tagged message: `NetworkManager::register_custom_app(tag, relay)` claims a tag. A claimed
  tag is delivered to `customMessageReceived` (and relayed when `relay` is set); an unclaimed
  tag is relayed untouched and never reaches another application's handler.
- Secret chat claims `CustomAppSecretChat` (`"secret-chat/1"`) with relay on.
- Wire compatibility: the field is the last element of the MessagePack array. An old node reads
  only `owner` and `data` and ignores the rest; a new node reading an old message sees an empty
  tag. Checked in both directions. An old VPN node still hands a tagged message to its own
  handler and may not relay it, so secret envelopes should not rely on a path made only of such
  nodes until the VPN side skips tags it does not know.

### Older applications must not be disturbed

Applications released before secret chats stay on the network and must neither crash nor act on
secret traffic. The rule for the `data` of a secret chat `CustomMessage` is: it is exactly one
MessagePack binary value (`custom_payload`). The VPN application, for example, reads `data` as
one of a few array structs, a map or a boolean; a binary value is none of them, so each parser
throws an exception the reader already catches, and the reader logs the packet as not its own
and returns. A wrapper in the shape of an array is not safe: MessagePack accepts an array with
fewer elements than the struct, so short payloads were mistaken for a message of the other
application in a test. `tests/secret_custom_compat.cpp` runs 20 000 random envelopes through
five parsers shaped like those of the VPN with the real MessagePack library and checks both
directions of the tagged frame. An older node that does not relay what it cannot parse is a
loss of one path, not a fault.

## Transport in v1: sealed envelope, relay only

There is no separate message type: an envelope travels as a tagged `Custom` message (see above)
whose `data` is `custom_payload(mailbox_id (16 bytes) || frame)`.

- `mailbox_id` is derived **per message** from the ratchet state of the pair, so two messages of
  one person never share an id and a node cannot link them or learn the recipient. The recipient
  keeps an index of the ids it expects (one lookup per envelope, whatever the number of chats).
- The first message of a session has no ratchet ids yet. Its id is random except for the first
  byte, which is derived from the recipient's signed prekey: a relay learns one of 256 buckets,
  not the recipient, and the recipient tries to open every first message of its bucket.
- Sealed sender: the sender identity is inside the ciphertext; the outer layer carries only an
  ephemeral key.
- The plaintext is padded to fixed steps and the whole envelope is framed to fixed sizes
  (`frame_envelope`), so a first message and an ordinary one of the same step have the same
  length and the length of the text does not leak.
- Replay: an ordinary message is rejected by the ratchet (its key is used up). A first message
  carries the sender's time inside the encryption; one older than 3 days or dated more than a
  day ahead is not opened, and first messages opened in that window are remembered
  (`save_state`), so a recorded one cannot bring back a deleted chat.

Delivery:

1. The sender floods the envelope to the connected nodes. Nodes forward it like any broadcast
   and **do not store it**.
2. The recipient's app checks incoming envelopes against the ids it expects, decrypts, and
   sends an acknowledgement envelope the same way.
3. No acknowledgement: the sender keeps the message in a local encrypted queue and resends with
   backoff, up to a limit shown to the user as "not delivered".

Presence and delivery state:

- There is no presence registry and no "is X online" query: a query would tell nodes who looks
  for whom. Online is proven only by an acknowledgement that arrives.
- Message states: sending, delivered (acknowledgement received), optionally read. Without an
  acknowledgement the sender resends with growing pauses (for example 10 s, 1 min, 5 min) up to a
  limit, then shows "not delivered".
- Hello: when a device connects to the network it sends each secret contact a short ratchet
  message "I am here". A contact that receives it flushes its queue to that person at once, so
  delivery only needs the two online windows to overlap, whichever side connects second. Relays
  see an opaque envelope like any other. The contact learns that the sender is online, so this
  is a setting; with it off no hello is sent and the queue goes out on the timer alone.
  A hello has an id and is acknowledged. Until then every connection sends the same hello
  again, not a new one: new hellos lost while the contact is away would each use up one of the
  ids it watches, and after enough of them the chat could not be read any more. Hellos go only
  to chats that are accepted and answered, not to strangers.
- Messages that cannot be delivered before the windows overlap wait in the sender's local
  queue. Removing that limit is what the later mailbox is for.

Abuse control in v1: nothing is stored on nodes, so storage cannot be filled. The network has no
rate limit of its own for `Custom` messages (only the receive queue bound of 1024 messages /
64 MB), and a size cap for tagged messages is still needed before secret chats are switched on.
On the device the engine bounds what it keeps: at most 500 messages waiting per chat, at most 20
chats started by strangers that are not accepted yet (more first messages are dropped), and when
the contact shows up the queue goes out 32 at a time.

## Messages above the session: receipts and reactions

`secret_payload.h` defines what the encrypted body carries. Everything the person does is a
typed payload with a fixed layout and strict decoding (valid UTF-8, bounded sizes, no trailing
bytes):

- **Text**: message id, optional reply-to id, sender timestamp, text up to 3900 bytes.
- **Reaction**: its own id, the id of the message reacted to, an emoji of at most 32 bytes or a
  removal flag. Setting and taking back are both messages.
- **Receipt**: delivered or read, up to 32 message ids. Delivered is one tick, read is two.
- **Hello**: "I am here", with an id so it can be acknowledged.

Text and reactions are tracked: they have an id and stay in the sender's queue until a delivery
receipt names them. Receipts are sent once. Every delivery receipt also names the latest 15
messages received, so a lost receipt is made up for by the next one. The same envelope arriving
again is acknowledged again, because the first acknowledgement may have been lost, but at most
three times with growing pauses (at once, after 1 minute, after 15 minutes): a relay that replays
envelopes could otherwise make the recipient answer whenever it likes and so find out who it is.
The repeated message is not shown twice. A read receipt is accepted only for a message this side
sent.

`secret_engine.h` is that logic without a network, clock or storage: envelopes come in as calls,
time as an argument, and everything else goes out through callbacks (transport, events, saving a
chat and the engine state). Resends send the same bytes, never a re-encrypted copy. A message that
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
A peer that starts again after the chat was answered (a reinstall) replaces the old session the
same way, keeping the queue.

A lost message whose successors arrived is still accepted when it is sent again: the mailbox
ids of passed-over messages stay in the list the recipient watches. The tests with 30% loss and
reordering found this; without it a message lost once was ignored forever.

## Later: mailbox for offline recipients

Not part of v1. Decisions taken in discussion, to be revisited:

- Full nodes keep envelopes for at most a TTL (7 days) and serve them by `mailbox_id` to a
  recipient who proves ownership of the mailbox key. Delivery goes to **all** full nodes, so one
  online node is enough.
- Every node expires envelopes by `created_at + TTL` on its own, with no coordination, and a
  node that was offline expires old entries when it returns. An acknowledgement gossiped to the
  network lets nodes delete earlier; this is an optimisation only.
- Because a dishonest node can keep blobs, the per-message ids, padding and the post-quantum
  slot above are required before this is enabled, not optional.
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
1. Library: X3DH, Double Ratchet, per-message ids, padding, local store, safety number.
   Unit tests, no network. Done except fixed test vectors and the local store.
2. Transport: `SecretEnvelope` message type, relay without storage, acknowledgement and the
   sender queue. First between two nodes, then on the stand.
3. App: secret chat list and screens, disappearing timer, verification screen, notifications.
4. Media.
5. Mailbox for offline recipients, post-quantum hybrid.
