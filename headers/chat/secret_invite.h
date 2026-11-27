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

} // namespace SecretChat
