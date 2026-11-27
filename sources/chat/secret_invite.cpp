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

#include "chat/secret_invite.h"
#include "secret_util.h"

#include <sodium.h>

#include <algorithm>

namespace SecretChat {

using namespace detail;

namespace {

// 2: the bundle carries an ML-KEM-768 prekey (PQXDH) and its length is four bytes
constexpr std::array<std::uint8_t, 4> InviteMagic { 'S', 'C', 'I', 2 };

void put_string(Bytes &out, const std::string &s) {
    out.push_back(static_cast<std::uint8_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

bool take_string(Reader &r, std::string &s) {
    std::uint8_t len = 0;
    if (!r.u8(len) || len == 0 || len > MaxInviteActorId || len > r.remaining())
        return false;
    s.resize(len);
    return r.take(reinterpret_cast<std::uint8_t *>(s.data()), len);
}

constexpr std::string_view AnswerLabel = "sc/invite-answer/v1";

Bytes answer_message(const Key32 &identity, const Key32 &prekey, const std::string &inviter, const std::string &invitee) {
    Bytes msg(AnswerLabel.begin(), AnswerLabel.end());
    put_bytes(msg, identity);
    put_bytes(msg, prekey);
    put_string(msg, inviter);
    put_string(msg, invitee);
    return msg;
}

bool valid_actor_id(const std::string &id) {
    return !id.empty() && id.size() <= MaxInviteActorId;
}

struct CurveKeys {
    std::array<std::uint8_t, crypto_box_PUBLICKEYBYTES> public_key {};
    std::array<std::uint8_t, crypto_box_SECRETKEYBYTES> secret_key {};

    ~CurveKeys() { sodium_memzero(secret_key.data(), secret_key.size()); }
};

} // namespace

std::expected<Bytes, Error> seal_invite(const Invite &invite, const ActorSecretKey &from_secret,
                                        const ActorPublicKey &to_public) {
    if (sodium_init() < 0)
        return std::unexpected(Error::CryptoFailure);
    if (invite.from.empty() || invite.from.size() > MaxInviteActorId || invite.to.empty()
        || invite.to.size() > MaxInviteActorId || !invite.bundle.verify())
        return std::unexpected(Error::InvalidArgument);

    Bytes plain;
    put_bytes(plain, InviteMagic);
    put_string(plain, invite.from);
    put_string(plain, invite.to);
    put_u64(plain, invite.time_ms);
    const Bytes bundle = invite.bundle.serialize();
    put_u32(plain, static_cast<std::uint32_t>(bundle.size()));
    put_bytes(plain, bundle);

    Signature signature {};
    if (crypto_sign_detached(signature.data(), nullptr, plain.data(), plain.size(), from_secret.data()) != 0)
        return std::unexpected(Error::CryptoFailure);
    put_bytes(plain, signature);
    if (plain.size() > InvitePlainSize)
        return std::unexpected(Error::TooLarge);
    plain.resize(InvitePlainSize, 0);

    std::array<std::uint8_t, crypto_box_PUBLICKEYBYTES> to_curve {};
    if (crypto_sign_ed25519_pk_to_curve25519(to_curve.data(), to_public.data()) != 0)
        return std::unexpected(Error::InvalidArgument);
    Bytes sealed(InviteSealedSize);
    if (crypto_box_seal(sealed.data(), plain.data(), plain.size(), to_curve.data()) != 0)
        return std::unexpected(Error::CryptoFailure);
    return sealed;
}

std::expected<Signature, Error> sign_invite_answer(const Key32 &identity, const Key32 &prekey, const std::string &inviter,
                                                   const std::string &invitee, const ActorSecretKey &invitee_secret) {
    if (sodium_init() < 0)
        return std::unexpected(Error::CryptoFailure);
    if (!valid_actor_id(inviter) || !valid_actor_id(invitee))
        return std::unexpected(Error::InvalidArgument);
    const Bytes msg = answer_message(identity, prekey, inviter, invitee);
    Signature   proof {};
    if (crypto_sign_detached(proof.data(), nullptr, msg.data(), msg.size(), invitee_secret.data()) != 0)
        return std::unexpected(Error::CryptoFailure);
    return proof;
}

bool verify_invite_answer(const Signature &proof, const Key32 &identity, const Key32 &prekey, const std::string &inviter,
                          const std::string &invitee, const ActorPublicKey &invitee_public) {
    if (sodium_init() < 0 || !valid_actor_id(inviter) || !valid_actor_id(invitee))
        return false;
    const Bytes msg = answer_message(identity, prekey, inviter, invitee);
    return crypto_sign_verify_detached(proof.data(), msg.data(), msg.size(), invitee_public.data()) == 0;
}

std::expected<Invite, Error> open_invite(std::span<const std::uint8_t> sealed, const std::string &my_id,
                                         const ActorSecretKey &my_secret, const ActorPublicKey &my_public,
                                         const std::function<std::optional<ActorPublicKey>(const std::string &)> &sender_key,
                                         std::uint64_t now, std::uint64_t max_skew_ms) {
    if (sodium_init() < 0)
        return std::unexpected(Error::CryptoFailure);
    if (sealed.size() != InviteSealedSize)
        return std::unexpected(Error::BadFormat);

    CurveKeys mine;
    if (crypto_sign_ed25519_pk_to_curve25519(mine.public_key.data(), my_public.data()) != 0
        || crypto_sign_ed25519_sk_to_curve25519(mine.secret_key.data(), my_secret.data()) != 0)
        return std::unexpected(Error::CryptoFailure);
    Bytes plain(InvitePlainSize);
    if (crypto_box_seal_open(plain.data(), sealed.data(), sealed.size(), mine.public_key.data(), mine.secret_key.data())
        != 0)
        return std::unexpected(Error::AuthFailed);

    Reader                      r(plain);
    std::array<std::uint8_t, 4> magic {};
    Invite                      invite;
    std::uint32_t               bundle_size = 0;
    if (!r.take(magic) || magic != InviteMagic || !take_string(r, invite.from) || !take_string(r, invite.to)
        || !r.u64(invite.time_ms) || !r.u32(bundle_size) || bundle_size > r.remaining())
        return std::unexpected(Error::BadFormat);
    Bytes bundle(bundle_size);
    if (!r.take(bundle.data(), bundle.size()))
        return std::unexpected(Error::BadFormat);
    const std::size_t signed_size = InvitePlainSize - r.remaining();
    Signature         signature {};
    if (!r.take(signature))
        return std::unexpected(Error::BadFormat);
    const auto padding = r.rest();
    if (!std::all_of(padding.begin(), padding.end(), [](std::uint8_t b) { return b == 0; }))
        return std::unexpected(Error::BadFormat);

    auto parsed = PreKeyBundle::parse(bundle);
    if (!parsed.has_value() || !parsed->verify())
        return std::unexpected(Error::InvalidBundle);
    invite.bundle = *parsed;

    if (invite.to != my_id)
        return std::unexpected(Error::InvalidArgument);
    if (invite.time_ms + max_skew_ms < now || invite.time_ms > now + max_skew_ms)
        return std::unexpected(Error::InvalidArgument);
    const auto key = sender_key ? sender_key(invite.from) : std::nullopt;
    if (!key.has_value()
        || crypto_sign_verify_detached(signature.data(), plain.data(), signed_size, key->data()) != 0)
        return std::unexpected(Error::BadSignature);
    return invite;
}

} // namespace SecretChat
