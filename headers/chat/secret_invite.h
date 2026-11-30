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

#include "chat/secret_session.h"

#include <functional>
#include <map>
#include <string>

// An invitation to an online secret chat, addressed to the chat_main actor of a person.
//
// The inviter makes a signed prekey for this one invitation and sends its bundle, signed by its
// own chat_main key and sealed to the chat_main key of the invited person. Nothing outside the
// seal names either side: a device that receives one tries to open it and keeps it only when it
// opens. The invited person answers by starting a session on that prekey, which nobody else has
// seen, so the answer can only come from the holder of the invited chat_main key.
namespace SecretChat {

// Size of every sealed invitation on the wire
// Holds two actor ids, the time, the bundle (about 1.4 KB with its ML-KEM prekey) and a signature
inline constexpr std::size_t InvitePlainSize = 2048;
inline constexpr std::size_t InviteSealedSize = InvitePlainSize + 48; // crypto_box_SEALBYTES
// Longest actor id an invitation carries
inline constexpr std::size_t MaxInviteActorId = 96;

struct Invite {
    std::string   from;    // chat_main id of the inviter
    std::string   to;      // chat_main id of the invited person
    std::uint64_t time_ms = 0;
    PreKeyBundle  bundle;
};

// Ed25519 keys of a chat_main actor as libsodium stores them
using ActorSecretKey = std::array<std::uint8_t, 64>;
using ActorPublicKey = std::array<std::uint8_t, 32>;

std::expected<Bytes, Error> seal_invite(const Invite &invite, const ActorSecretKey &from_secret,
                                        const ActorPublicKey &to_public);

// The prekey of an invitation is meant for the invited chat_main only, but nothing in the session
// itself shows who answered on it. So the invited side signs, with its chat_main key, its secret
// chat identity key, the prekey of the invitation and both chat_main ids, and the first message of
// the session carries that signature (Payload::Type::Answer). The inviter checks it with the key
// of the chat_main it invited before it takes the chat, and drops the chat otherwise.
std::expected<Signature, Error> sign_invite_answer(const Key32 &identity, const Key32 &prekey, const std::string &inviter,
                                                   const std::string &invitee, const ActorSecretKey &invitee_secret);
bool verify_invite_answer(const Signature &proof, const Key32 &identity, const Key32 &prekey, const std::string &inviter,
                          const std::string &invitee, const ActorPublicKey &invitee_public);

// Opens an invitation sealed to this chat_main key. `sender_key` looks up the public key of the
// claimed inviter; an unknown inviter, a wrong signature, an invitation for someone else or one
// whose time is further than `max_skew_ms` from `now` is refused.
std::expected<Invite, Error> open_invite(std::span<const std::uint8_t> sealed, const std::string &my_id,
                                         const ActorSecretKey &my_secret, const ActorPublicKey &my_public,
                                         const std::function<std::optional<ActorPublicKey>(const std::string &)> &sender_key,
                                         std::uint64_t now, std::uint64_t max_skew_ms = 10 * 60'000);

// The id of an invitation: the public key of its prekey in hex
std::string invite_id(const Key32 &signed_prekey);

// An invitation from a person whose answered chat is open here under the same identity key: that
// side lost its session and starts again. Only when the invitation is dated after everything read
// from that side in the chat (`last_heard`, Engine::last_heard; both are that side's clock): a copy
// recorded before the other side last spoke there cannot replace the live session.
bool invite_restarts_chat(const Invite &invite, std::uint64_t last_heard);

// Invitations from others waiting for an answer: at most one per inviter and this many in all
inline constexpr std::size_t MaxIncomingInvites = 20;
// An invitation looked at is remembered this long: it is resent for 15 minutes, and a copy opens up
// to 10 minutes from the time it carries
inline constexpr std::uint64_t SeenInviteMs   = 30 * 60'000;
inline constexpr std::size_t   MaxSeenInvites = 4096;

// One of our invitations, waiting for an answer
struct OutgoingInvite {
    std::string   peer;   // chat_main id of the invited person
    SignedPreKey  prekey; // made for this invitation: the answer is sealed to it
    std::uint64_t created   = 0;
    // When it first went out (0: not yet). Its life is counted from then: made while the device is
    // offline, it would otherwise expire before anyone could see it
    std::uint64_t first_sent = 0;
    std::uint64_t next_send  = 0;
    std::uint32_t sends      = 0;
};

// An invitation from someone else, waiting for the person to answer
struct IncomingInvite {
    Invite        invite;
    std::uint64_t received = 0;
};

// Invitations of one device, by id: ours, others' waiting for the person, and those looked at
// already. No network, clock or storage of its own: the device keeps what save_outgoing gives in
// its store and restores it after a restart.
//
// Ours are kept across a restart: an answer opens only with the prekey of the invitation (its X25519
// and ML-KEM secrets included), and what waits for the invited person goes into the chat only once
// the invitation is taken. Prekeys are wiped when an invitation is forgotten and with the book.
struct InviteBook {
    enum class Kept {
        Yes,      // kept for the person to answer
        Replaced, // kept instead of an older one from the same inviter
        Seen,     // looked at before: waiting, declined or taken
        Older,    // the inviter has a newer one waiting
        Full,     // MaxIncomingInvites inviters wait already
    };

    std::map<std::string, OutgoingInvite> outgoing;
    std::map<std::string, IncomingInvite> incoming;
    // Invitations looked at, until when each is remembered
    std::map<std::string, std::uint64_t>  seen;

    InviteBook() = default;
    ~InviteBook();
    InviteBook(const InviteBook &)            = delete;
    InviteBook &operator=(const InviteBook &) = delete;

    // Ours to a person, or theirs waiting for an answer: its id, empty when there is none
    std::string outgoing_to(const std::string &peer) const;
    std::string incoming_from(const std::string &peer) const;
    // An invitation from someone else that opened here, kept for the person to answer and
    // remembered as seen. At most one waits per inviter: a newer one (by the time it carries)
    // replaces the older, whose id goes to `replaced`, so one person cannot take the room of all.
    Kept        keep_incoming(const std::string &id, const Invite &invite, std::uint64_t now,
                              std::string *replaced = nullptr);
    // Remembered for SeenInviteMs; beyond MaxSeenInvites the one forgotten soonest goes first
    void        mark_seen(const std::string &id, std::uint64_t now);
    void        expire_seen(std::uint64_t now);
    // Forgets one of ours; its prekey is wiped
    void        forget_outgoing(const std::string &id);
    // Forgets everything
    void        clear();

    // Ours, secrets included (to be kept only in the encrypted store, and wiped after use)
    Bytes save_outgoing() const;
    // Adds ours as save_outgoing gave them; one made under another identity is left out. Restored
    // invitations are sent again at once. False, and nothing added, when the record is damaged.
    bool  restore_outgoing(std::span<const std::uint8_t> blob, const Key32 &identity);
    // Those looked at, with until when each is remembered, so a restart does not let one be taken
    // twice. Not those still waiting for an answer: after a restart they are asked about again.
    Bytes save_seen() const;
    // Adds what save_seen gave; those due by `now` are left out, and none is kept longer than
    // SeenInviteMs from `now` (the clock may have gone back). False, and nothing added, when damaged.
    bool  restore_seen(std::span<const std::uint8_t> blob, std::uint64_t now);
};

} // namespace SecretChat
