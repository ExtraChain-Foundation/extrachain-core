/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

// End-to-end session of a secret chat: PQXDH start (Signal's specification, revision 3, with
// X25519, SHA-512 and ML-KEM-768) and a Double Ratchet with encrypted headers. Depends on
// libsodium only (1.0.22 or later, for ML-KEM-768). Specification: docs/SECRET_CHATS.md.
//
// Wire messages reveal nothing a relaying node could link: the ratchet header (public key,
// counters) is encrypted, the plaintext is padded to fixed steps, and the mailbox id of every
// message is derived from a secret, so no two messages share an id.
namespace SecretChat {

using Bytes     = std::vector<std::uint8_t>;
using Key32     = std::array<std::uint8_t, 32>;
using SignKey   = std::array<std::uint8_t, 64>;
using Signature = std::array<std::uint8_t, 64>;
using MailboxId = std::array<std::uint8_t, 16>;
// ML-KEM-768 (FIPS 203) keys and ciphertext, as libsodium's crypto_kem_mlkem768 has them
using KemPublicKey  = std::array<std::uint8_t, 1184>;
using KemSecretKey  = std::array<std::uint8_t, 2400>;
using KemCiphertext = std::array<std::uint8_t, 1088>;

enum class Error {
    InvalidBundle,
    BadSignature,
    BadFormat,
    AuthFailed,
    TooManySkipped,
    TooLarge,
    CryptoFailure,
    // The side that answers cannot send before it has received the first message
    NotReady,
    UnknownChat,
    InvalidArgument,
    // Too many messages wait for the other side already
    QueueFull,
    // The message id is taken in this chat already
    DuplicateId,
};

// Largest plaintext of one message. The padded plaintext is one of a few fixed sizes.
inline constexpr std::size_t MaxPlaintextSize = 4095;
// Messages that may be lost or reordered inside one chain before the session gives up.
inline constexpr std::size_t MaxSkip = 100;
// Skipped message keys kept for late messages; the oldest go first.
inline constexpr std::size_t MaxStoredSkipped = 1000;
// Skipped keys of a chain are dropped once the session has turned the DH ratchet this many times
// more (as Signal keeps five old receiving chains). A sender that still waits for a receipt seals
// the message again in its current chain before the other side can have dropped the key.
inline constexpr std::uint32_t MaxSkippedSteps = 5;
// Ids of each kind a recipient watches ahead of the next expected message: as far as a chain may
// be skipped, so every message the session could still read has an id that is watched.
inline constexpr std::size_t MailboxWindow = MaxSkip;

// Long-term Ed25519 identity. The X25519 key used for key agreement is derived from it.
struct IdentityKeys {
    Key32   public_key {};
    SignKey secret_key {};

    static std::expected<IdentityKeys, Error> from_seed(const std::array<std::uint8_t, 32> &seed);
};

// What a person publishes so others can start a session: identity key, a signed X25519 prekey
// and a signed ML-KEM-768 prekey (PQXDH's last-resort PQSPK; there are no one-time prekeys).
struct PreKeyBundle {
    Key32         identity_key {};
    Key32         signed_prekey {};
    std::uint32_t signed_prekey_id = 0;
    Signature     signature {};
    KemPublicKey  pq_prekey {};
    std::uint32_t pq_prekey_id = 0;
    Signature     pq_signature {};

    bool                                      verify() const;
    Bytes                                     serialize() const;
    static std::expected<PreKeyBundle, Error> parse(std::span<const std::uint8_t> data);
};

// The private half of a published signed prekey. Kept on the device until it is rotated out.
struct SignedPreKey {
    std::uint32_t id = 0;
    Key32         public_key {};
    Key32         secret_key {};
    KemSecretKey  pq_secret_key {};
    PreKeyBundle  bundle;

    static std::expected<SignedPreKey, Error> generate(const IdentityKeys &identity, std::uint32_t id);
};

// Envelope bytes as they travel in `CustomMessage::data`: exactly one MessagePack binary value.
// Other applications on the network read that field as an array, a map or a boolean; a binary
// value is none of these, so their parsers reject it instead of mistaking it for their own
// payload. Opening is strict: the type, the declared length and the end of data must agree.
Bytes                       custom_payload(std::span<const std::uint8_t> envelope);
std::expected<Bytes, Error> open_custom_payload(std::span<const std::uint8_t> data);

// Id under which the first message of a new session is delivered to the owner of a signed prekey.
// Only its first byte depends on the prekey, the rest is random: a relay learns one of 256 buckets,
// not who is being written to, and the owner tries to open every first message of its bucket.
MailboxId initial_mailbox_id(const Key32 &signed_prekey);
bool      is_initial_mailbox_id(const MailboxId &id, const Key32 &signed_prekey);

// An envelope as it goes to the network: the wire bytes with their length, filled up with random
// bytes to one of a few fixed sizes. Ordinary messages of one padding step all look the same.
// A first message carries an ML-KEM ciphertext and has sizes of its own: hiding it among
// ordinary ones would add about 1.2 KB to every message, and the invitation that comes before it
// already shows that a session starts.
Bytes                       frame_envelope(std::span<const std::uint8_t> wire);
std::expected<Bytes, Error> unframe_envelope(std::span<const std::uint8_t> frame);

// 60 digits in groups of five, equal for both sides, to compare out of band.
std::string safety_number(const Key32 &identity_a, const Key32 &identity_b);
// The same comparison as 16 emoji (128 bits) from a fixed set of 256 that look alike on Android, iOS
// and desktop: easier to compare at a glance or read out than 60 digits, as strong for this use.
inline constexpr std::size_t SafetyEmojiCount = 16;
std::vector<std::string> safety_emoji(const Key32 &identity_a, const Key32 &identity_b);
// The fixed set, in order; an emoji's index is the byte it stands for
const std::array<const char *, 256> &safety_emoji_set();

struct SessionState;

class Session {
public:
    struct Started;
    struct Accepted;

    // Starts a session towards the owner of a bundle and seals the first message to its signed prekey.
    static std::expected<Started, Error> initiate(const IdentityKeys              &self,
                                                  const PreKeyBundle              &peer,
                                                  std::span<const std::uint8_t>    first_plaintext);
    // Opens the first message of a session addressed to one of our signed prekeys.
    static std::expected<Accepted, Error> accept(const IdentityKeys           &self,
                                                 const SignedPreKey           &prekey,
                                                 std::span<const std::uint8_t> wire);

    std::expected<Bytes, Error> encrypt(std::span<const std::uint8_t> plaintext);
    std::expected<Bytes, Error> decrypt(std::span<const std::uint8_t> wire);
    // The same for a message that came under a mailbox id: a key kept for a message passed over is
    // looked up by that id, so a forged envelope under a watched id costs one trial, not one per key
    std::expected<Bytes, Error> decrypt(std::span<const std::uint8_t> wire, const MailboxId &id);

    // DH ratchet steps this session has taken; it grows by one each time the other side's new
    // chain arrives
    std::uint32_t ratchet_steps() const;

    // Id the next message we send must be delivered under; empty until the session can send.
    std::optional<MailboxId> next_send_mailbox_id() const;
    // Ids under which messages of the peer may arrive; any other id is not ours to read.
    std::vector<MailboxId> expected_receive_mailbox_ids() const;

    const Key32 &peer_identity() const;
    std::string  safety_number() const;
    std::vector<std::string> safety_emoji() const;

    Bytes                                serialize() const;
    static std::expected<Session, Error> deserialize(std::span<const std::uint8_t> data);

    Session(const Session &);
    Session &operator=(const Session &);
    Session(Session &&) noexcept;
    Session &operator=(Session &&) noexcept;
    ~Session();

private:
    explicit Session(std::unique_ptr<SessionState> state);
    std::unique_ptr<SessionState> state_;
};

struct Session::Started {
    Session session;
    Bytes   wire;
    // Delivery id of `wire`
    MailboxId mailbox_id {};
};

struct Session::Accepted {
    Session session;
    Bytes   plaintext;
};

} // namespace SecretChat
