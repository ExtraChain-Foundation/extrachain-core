/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/vrf.h"

#include <array>
#include <cstring>

#include <boost/multiprecision/cpp_int.hpp>
#include <sodium.h>

namespace ExtraChain::Consensus::Vrf {
    namespace {
        using Point  = std::array<unsigned char, crypto_core_ed25519_BYTES>;
        using Scalar = std::array<unsigned char, crypto_core_ed25519_SCALARBYTES>;
        using Digest = std::array<unsigned char, crypto_hash_sha512_BYTES>;

        constexpr unsigned char SuiteString    = 0x04;
        constexpr std::size_t   ChallengeBytes = 16;
        // "ECVRF_" || h2c_suite_ID_string || suite_string
        constexpr char EncodeToCurveTag[] = "ECVRF_edwards25519_XMD:SHA-512_ELL2_NU_\x04";

        const unsigned char* bytes(std::string_view value) {
            return reinterpret_cast<const unsigned char*>(value.data());
        }

        std::string to_string(const unsigned char* data, std::size_t size) {
            return std::string(reinterpret_cast<const char*>(data), size);
        }

        Digest sha512(std::initializer_list<std::string_view> parts) {
            crypto_hash_sha512_state state;
            crypto_hash_sha512_init(&state);
            for (const auto part : parts)
                crypto_hash_sha512_update(&state, bytes(part), part.size());
            Digest digest {};
            crypto_hash_sha512_final(&state, digest.data());
            return digest;
        }

        std::string_view view(const Point& point) {
            return { reinterpret_cast<const char*>(point.data()), point.size() };
        }

        // The secret scalar of RFC 8032: the clamped first half of SHA-512(seed), reduced modulo q.
        Scalar secret_scalar(const Digest& hashed_seed) {
            std::array<unsigned char, 64> wide {};
            std::memcpy(wide.data(), hashed_seed.data(), 32);
            wide[0] &= 248;
            wide[31] &= 127;
            wide[31] |= 64;
            Scalar scalar {};
            crypto_core_ed25519_scalar_reduce(scalar.data(), wide.data());
            return scalar;
        }

    } // namespace

    // expand_message_xmd of RFC 9380 with SHA-512 and 48 output bytes: one field element of hash_to_field.
    std::string encode_to_curve_bytes(std::string_view message) {
        constexpr std::string_view tag(EncodeToCurveTag, sizeof(EncodeToCurveTag) - 1);
        const std::string          tag_prime = std::string(tag) + static_cast<char>(tag.size());
        const std::string          zero_pad(128, '\0');
        constexpr char             length[] = { 0x00, 48, 0x00 };
        const auto b0 = sha512({ zero_pad, message, std::string_view(length, 3), tag_prime });
        constexpr char one[] = { 0x01 };
        const auto b1 = sha512({ std::string_view(reinterpret_cast<const char*>(b0.data()), b0.size()),
                                 std::string_view(one, 1),
                                 tag_prime });
        return to_string(b1.data(), 48);
    }

    namespace {
        // Field arithmetic modulo p = 2^255 - 19 for map_to_curve. The inputs are public, so the time of a
        // calculation reveals nothing. libsodium maps a hash to a point too, but it selects the sign of the
        // point by its own rule, not by the rule of RFC 9380, and the outputs of the two differ.
        namespace Field {
            // A fixed width allocates no memory. The largest product has four factors below p (1,020 bits).
            using Integer = boost::multiprecision::number<
                boost::multiprecision::cpp_int_backend<1088,
                                                       1088,
                                                       boost::multiprecision::signed_magnitude,
                                                       boost::multiprecision::unchecked,
                                                       void>>;

            const Integer& p() {
                static const Integer value = (Integer(1) << 255) - 19;
                return value;
            }

            Integer reduce(const Integer& value) {
                Integer result = value % p();
                return result < 0 ? result + p() : result;
            }

            Integer power(const Integer& base, const Integer& exponent) {
                return boost::multiprecision::powm(reduce(base), exponent, p());
            }

            Integer inverse(const Integer& value) {
                return power(value, p() - 2);
            }

            bool is_square(const Integer& value) {
                const auto legendre = power(value, (p() - 1) / 2);
                return legendre == 0 || legendre == 1;
            }

            bool sign(const Integer& value) {
                return static_cast<bool>(reduce(value) & 1);
            }

            // A root of a square: p = 5 (mod 8), so a^((p+3)/8) is a root of a or of -a.
            Integer square_root(const Integer& value) {
                static const Integer root_of_minus_one = power(2, (p() - 1) / 4);
                const auto           a                 = reduce(value);
                auto                 root              = power(a, (p() + 3) / 8);
                if (reduce(root * root) != a)
                    root = reduce(root * root_of_minus_one);
                return root;
            }

            Integer root_with_sign(const Integer& value, bool odd) {
                const auto root = square_root(value);
                return sign(root) == odd ? root : reduce(p() - root);
            }

            Integer from_big_endian(std::string_view data) {
                Integer value;
                for (const auto byte : data)
                    value = (value << 8) | static_cast<unsigned char>(byte);
                return reduce(value);
            }
        } // namespace Field

        Point encode(const Field::Integer& x, const Field::Integer& y) {
            Point bytes {};
            auto  value = y;
            for (auto& byte : bytes) {
                byte = static_cast<unsigned char>(value & 0xff);
                value >>= 8;
            }
            if (Field::sign(x))
                bytes[31] |= 0x80;
            return bytes;
        }

        // map_to_curve_elligator2 of RFC 9380 (section 6.7.1) for curve25519, the rational map to edwards25519
        // (section 6.8.2) and clear_cofactor with h_eff = 8.
        Point map_to_curve(const Field::Integer& u) {
            static constexpr int J = 486662;
            using Field::reduce;
            const auto denominator = reduce(1 + 2 * u * u);
            auto       x1          = reduce(-J * Field::inverse(denominator));
            if (x1 == 0)
                x1 = reduce(-J);
            const auto curve = [](const Field::Integer& x) {
                return reduce(x * x * x + J * x * x + x);
            };
            const auto gx1    = curve(x1);
            const bool square = Field::is_square(gx1);
            const auto s      = square ? x1 : reduce(-x1 - J);
            const auto t      = Field::root_with_sign(square ? gx1 : curve(s), square);

            // The identity when a denominator is zero, as in the exceptional case of RFC 9380.
            Field::Integer x = 0;
            Field::Integer y = 1;
            if (t != 0 && reduce(s + 1) != 0) {
                static const auto c1      = Field::root_with_sign(-486664, false);
                const auto        inverse = Field::inverse(reduce(t * (s + 1)));
                x                         = reduce(c1 * s * (s + 1) * inverse);
                y                         = reduce((s - 1) * t * inverse);
            }
            // The point is on the curve, so the complete addition of libsodium doubles it three times.
            Point point = encode(x, y);
            for (int doubling = 0; doubling < 3; ++doubling) {
                Point doubled {};
                if (crypto_core_ed25519_add(doubled.data(), point.data(), point.data()) != 0)
                    return Point {};
                point = doubled;
            }
            return point;
        }

        // encode_to_curve of the edwards25519_XMD:SHA-512_ELL2_NU_ suite.
        bool encode_to_curve(std::string_view public_key, std::string_view alpha, Point& point) {
            std::string message;
            message.reserve(public_key.size() + alpha.size());
            message.append(public_key).append(alpha);
            point = map_to_curve(Field::from_big_endian(encode_to_curve_bytes(message)));
            // The cofactor is cleared, so the point is in the prime-order subgroup: only the identity, or the zero
            // bytes of a failed addition, are not valid. A full check of the subgroup is a scalar multiplication.
            Point identity {};
            identity[0] = 1;
            return point != identity && point != Point {};
        }

        Scalar challenge(const Point& y, const Point& h, const Point& gamma, const Point& u, const Point& v) {
            constexpr char front[] = { static_cast<char>(SuiteString), 0x02 };
            constexpr char back[]  = { 0x00 };
            const auto     digest  = sha512({ std::string_view(front, 2), view(y), view(h), view(gamma), view(u),
                                              view(v), std::string_view(back, 1) });
            Scalar         value {};
            std::memcpy(value.data(), digest.data(), ChallengeBytes);
            return value;
        }

        bool multiply(const Scalar& scalar, const Point& point, Point& result) {
            return crypto_scalarmult_ed25519_noclamp(result.data(), scalar.data(), point.data()) == 0;
        }

        bool canonical_scalar(const unsigned char* value) {
            std::array<unsigned char, 64> wide {};
            std::memcpy(wide.data(), value, 32);
            Scalar reduced {};
            crypto_core_ed25519_scalar_reduce(reduced.data(), wide.data());
            return sodium_memcmp(reduced.data(), value, 32) == 0;
        }

        std::string hash_of_gamma(const Point& gamma) {
            // Gamma is in the prime-order subgroup, so 8 Gamma is never the identity. Three additions cost less
            // than a scalar multiplication.
            Point cleared = gamma;
            for (int doubling = 0; doubling < 3; ++doubling) {
                Point doubled {};
                if (crypto_core_ed25519_add(doubled.data(), cleared.data(), cleared.data()) != 0)
                    return {};
                cleared = doubled;
            }
            constexpr char front[] = { static_cast<char>(SuiteString), 0x03 };
            constexpr char back[]  = { 0x00 };
            const auto digest = sha512({ std::string_view(front, 2), view(cleared), std::string_view(back, 1) });
            return to_string(digest.data(), digest.size());
        }

        struct DecodedProof {
            Point  gamma {};
            Scalar c {};
            Scalar s {};
        };

        std::expected<DecodedProof, ConsensusError> decode_proof(std::string_view proof) {
            if (proof.size() != ProofBytes)
                return std::unexpected(ConsensusError::InvalidProof);
            DecodedProof decoded;
            std::memcpy(decoded.gamma.data(), proof.data(), PublicKeyBytes);
            std::memcpy(decoded.c.data(), proof.data() + PublicKeyBytes, ChallengeBytes);
            std::memcpy(decoded.s.data(), proof.data() + PublicKeyBytes + ChallengeBytes, 32);
            // Gamma outside the prime-order subgroup never comes from an honest prover, and a scalar s
            // above q would give a second encoding of one proof.
            if (crypto_core_ed25519_is_valid_point(decoded.gamma.data()) != 1 || !canonical_scalar(decoded.s.data()))
                return std::unexpected(ConsensusError::InvalidProof);
            return decoded;
        }
    } // namespace

    std::expected<KeyPair, ConsensusError> key_from_seed(std::string_view seed) {
        if (seed.size() != SeedBytes)
            return std::unexpected(ConsensusError::InvalidSignature);
        const auto hashed = sha512({ seed });
        const auto x      = secret_scalar(hashed);
        Point      y {};
        if (crypto_scalarmult_ed25519_base_noclamp(y.data(), x.data()) != 0)
            return std::unexpected(ConsensusError::InvalidSignature);
        return KeyPair { .seed = std::string(seed), .public_key = to_string(y.data(), y.size()) };
    }

    KeyPair generate_key() {
        std::array<unsigned char, SeedBytes> seed {};
        for (;;) {
            randombytes_buf(seed.data(), seed.size());
            auto key = key_from_seed(std::string_view(reinterpret_cast<const char*>(seed.data()), seed.size()));
            sodium_memzero(seed.data(), seed.size());
            if (key.has_value())
                return std::move(key.value());
        }
    }

    std::expected<std::string, ConsensusError> prove(const KeyPair& key, std::string_view alpha) {
        if (key.seed.size() != SeedBytes || key.public_key.size() != PublicKeyBytes)
            return std::unexpected(ConsensusError::InvalidSignature);
        const auto hashed = sha512({ key.seed });
        const auto x      = secret_scalar(hashed);
        Point      y {};
        std::memcpy(y.data(), key.public_key.data(), y.size());

        Point h {};
        if (!encode_to_curve(key.public_key, alpha, h))
            return std::unexpected(ConsensusError::InvalidProof);
        Point gamma {};
        if (!multiply(x, h, gamma))
            return std::unexpected(ConsensusError::InvalidProof);

        const auto k_string =
            sha512({ std::string_view(reinterpret_cast<const char*>(hashed.data()) + 32, 32), view(h) });
        Scalar k {};
        crypto_core_ed25519_scalar_reduce(k.data(), k_string.data());
        Point k_b {};
        Point k_h {};
        if (crypto_scalarmult_ed25519_base_noclamp(k_b.data(), k.data()) != 0 || !multiply(k, h, k_h))
            return std::unexpected(ConsensusError::InvalidProof);

        const auto c = challenge(y, h, gamma, k_b, k_h);
        Scalar     c_x {};
        Scalar     s {};
        crypto_core_ed25519_scalar_mul(c_x.data(), c.data(), x.data());
        crypto_core_ed25519_scalar_add(s.data(), k.data(), c_x.data());

        std::string proof;
        proof.reserve(ProofBytes);
        proof.append(view(gamma));
        proof.append(reinterpret_cast<const char*>(c.data()), ChallengeBytes);
        proof.append(reinterpret_cast<const char*>(s.data()), s.size());
        return proof;
    }

    std::expected<std::string, ConsensusError> proof_to_hash(std::string_view proof) {
        const auto decoded = decode_proof(proof);
        if (!decoded.has_value())
            return std::unexpected(decoded.error());
        auto output = hash_of_gamma(decoded.value().gamma);
        if (output.empty())
            return std::unexpected(ConsensusError::InvalidProof);
        return output;
    }

    std::expected<std::string, ConsensusError> verify(std::string_view public_key,
                                                      std::string_view alpha,
                                                      std::string_view proof) {
        if (public_key.size() != PublicKeyBytes || crypto_core_ed25519_is_valid_point(bytes(public_key)) != 1)
            return std::unexpected(ConsensusError::InvalidSignature);
        const auto decoded = decode_proof(proof);
        if (!decoded.has_value())
            return std::unexpected(decoded.error());
        const auto& [gamma, c, s] = decoded.value();

        Point y {};
        std::memcpy(y.data(), public_key.data(), y.size());
        Point h {};
        if (!encode_to_curve(public_key, alpha, h))
            return std::unexpected(ConsensusError::InvalidProof);

        // U = s*B - c*Y and V = s*H - c*Gamma. A zero scalar or an identity product only comes from a
        // forged proof: an honest s and c are never zero.
        Point s_b {};
        Point c_y {};
        Point s_h {};
        Point c_gamma {};
        if (crypto_scalarmult_ed25519_base_noclamp(s_b.data(), s.data()) != 0 || !multiply(c, y, c_y)
            || !multiply(s, h, s_h) || !multiply(c, gamma, c_gamma))
            return std::unexpected(ConsensusError::InvalidProof);
        Point u {};
        Point v {};
        if (crypto_core_ed25519_sub(u.data(), s_b.data(), c_y.data()) != 0
            || crypto_core_ed25519_sub(v.data(), s_h.data(), c_gamma.data()) != 0)
            return std::unexpected(ConsensusError::InvalidProof);

        const auto expected = challenge(y, h, gamma, u, v);
        if (sodium_memcmp(expected.data(), c.data(), ChallengeBytes) != 0)
            return std::unexpected(ConsensusError::InvalidProof);
        auto output = hash_of_gamma(gamma);
        if (output.empty())
            return std::unexpected(ConsensusError::InvalidProof);
        return output;
    }
} // namespace ExtraChain::Consensus::Vrf
