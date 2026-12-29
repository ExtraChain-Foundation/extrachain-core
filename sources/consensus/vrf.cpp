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
#include <cstdint>
#include <cstring>

#ifdef _MSC_VER
    #include <intrin.h>
#endif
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
        // General long division took half of the processor time of a node, so the limbs are of 51 bits: the part
        // above 2^255 comes back multiplied by 19.
        namespace Field {
            constexpr std::uint64_t Mask = (std::uint64_t { 1 } << 51) - 1;

#ifdef __SIZEOF_INT128__
            __extension__ using Wide = unsigned __int128;
            Wide product(std::uint64_t left, std::uint64_t right) {
                return static_cast<Wide>(left) * right;
            }
            std::uint64_t low_limb(const Wide& value) {
                return static_cast<std::uint64_t>(value) & Mask;
            }
            std::uint64_t above_limb(const Wide& value) {
                return static_cast<std::uint64_t>(value >> 51);
            }
#else
            struct Wide {
                std::uint64_t low  = 0;
                std::uint64_t high = 0;

                Wide operator+(const Wide& other) const {
                    const auto sum = low + other.low;
                    return Wide { sum, high + other.high + (sum < low) };
                }
            };
            Wide product(std::uint64_t left, std::uint64_t right) {
    #ifdef _MSC_VER
                return Wide { left * right, __umulh(left, right) };
    #else
                constexpr std::uint64_t half   = 0xffffffff;
                const auto              lowest = (left & half) * (right & half);
                const auto              cross  = (left >> 32) * (right & half) + (lowest >> 32);
                const auto              other  = (left & half) * (right >> 32) + (cross & half);
                return Wide { left * right, (left >> 32) * (right >> 32) + (cross >> 32) + (other >> 32) };
    #endif
            }
            std::uint64_t low_limb(const Wide& value) {
                return value.low & Mask;
            }
            std::uint64_t above_limb(const Wide& value) {
                return value.low >> 51 | value.high << 13;
            }
#endif
            // Each limb stays below 2^52, so a sum of two and a product need no reduction before them
            struct Element {
                std::array<std::uint64_t, 5> limbs {};
            };

            constexpr Element number(std::uint64_t value) {
                return Element { { value & Mask, value >> 51 } };
            }

            Element carried(Element value) {
                auto& limbs = value.limbs;
                for (std::size_t index = 0; index < 4; ++index) {
                    limbs[index + 1] += limbs[index] >> 51;
                    limbs[index] &= Mask;
                }
                limbs[0] += 19 * (limbs[4] >> 51);
                limbs[4] &= Mask;
                return value;
            }

            Element operator+(const Element& left, const Element& right) {
                Element sum;
                for (std::size_t index = 0; index < 5; ++index)
                    sum.limbs[index] = left.limbs[index] + right.limbs[index];
                return carried(sum);
            }

            // Adds 2p, so no limb goes below zero
            Element operator-(const Element& left, const Element& right) {
                Element difference;
                for (std::size_t index = 0; index < 5; ++index)
                    difference.limbs[index] =
                        left.limbs[index] + 2 * (index == 0 ? Mask - 18 : Mask) - right.limbs[index];
                return carried(difference);
            }

            Element operator-(const Element& value) {
                return Element {} - value;
            }

            Element operator*(const Element& left, const Element& right) {
                std::array<Wide, 5> sums {};
                for (std::size_t one = 0; one < 5; ++one) {
                    for (std::size_t two = 0; two < 5; ++two) {
                        const auto place = one + two;
                        const auto limb  = place < 5 ? right.limbs[two] : 19 * right.limbs[two];
                        sums[place % 5]  = sums[place % 5] + product(left.limbs[one], limb);
                    }
                }
                Element       result;
                std::uint64_t carry = 0;
                for (std::size_t index = 0; index < 5; ++index) {
                    const auto whole    = sums[index] + product(carry, 1);
                    result.limbs[index] = low_limb(whole);
                    carry               = above_limb(whole);
                }
                result.limbs[0] += 19 * carry;
                result.limbs[1] += result.limbs[0] >> 51;
                result.limbs[0] &= Mask;
                return result;
            }

            // value^(2^count)
            Element squared(Element value, int count = 1) {
                for (int index = 0; index < count; ++index)
                    value = value * value;
                return value;
            }

            // value^(2^250 - 1): the exponents below are all this one with a few more bits
            Element power_of_ones(const Element& value) {
                const auto ones_5 =
                    squared(value, 3) * value * squared(squared(value, 3) * value * squared(value));
                const auto ones_10  = squared(ones_5, 5) * ones_5;
                const auto ones_20  = squared(ones_10, 10) * ones_10;
                const auto ones_40  = squared(ones_20, 20) * ones_20;
                const auto ones_50  = squared(ones_40, 10) * ones_10;
                const auto ones_100 = squared(ones_50, 50) * ones_50;
                const auto ones_200 = squared(ones_100, 100) * ones_100;
                return squared(ones_200, 50) * ones_50;
            }

            // The one form below p, little-endian
            Point bytes(const Element& value) {
                auto  reduced = carried(carried(value));
                auto& limbs   = reduced.limbs;
                // One more p goes away exactly when the value plus 19 reaches 2^255
                auto over = (limbs[0] + 19) >> 51;
                for (std::size_t index = 1; index < 5; ++index)
                    over = (limbs[index] + over) >> 51;
                limbs[0] += 19 * over;
                for (std::size_t index = 0; index < 4; ++index) {
                    limbs[index + 1] += limbs[index] >> 51;
                    limbs[index] &= Mask;
                }
                limbs[4] &= Mask;
                Point result {};
                for (std::size_t bit = 0; bit < 255; ++bit)
                    result[bit / 8] |=
                        static_cast<unsigned char>((limbs[bit / 51] >> (bit % 51) & 1) << (bit % 8));
                return result;
            }

            bool is_zero(const Element& value) {
                return bytes(value) == Point {};
            }

            bool sign(const Element& value) {
                return (bytes(value)[0] & 1) != 0;
            }

            // value^(p - 2)
            Element inverse(const Element& value) {
                return squared(power_of_ones(value), 5) * squared(value, 3) * squared(value) * value;
            }

            bool is_square(const Element& value) {
                // value^((p - 1) / 2) is 0, 1 or -1
                const auto legendre = squared(power_of_ones(value), 4) * squared(value, 2) * squared(value);
                return is_zero(legendre) || is_zero(legendre - number(1));
            }

            // A root of a square: p = 5 (mod 8), so a^((p+3)/8) is a root of a or of -a.
            Element square_root(const Element& value) {
                static const Element root_of_minus_one =
                    squared(power_of_ones(number(2)), 3) * number(8); // 2^((p - 1) / 4)
                const auto root = squared(power_of_ones(value), 2) * squared(value);
                return is_zero(root * root - value) ? root : root * root_of_minus_one;
            }

            Element root_with_sign(const Element& value, bool odd) {
                const auto root = square_root(value);
                return sign(root) == odd ? root : -root;
            }

            Element from_big_endian(std::string_view data) {
                Element value;
                for (const auto byte : data)
                    value = value * number(256) + number(static_cast<unsigned char>(byte));
                return value;
            }
        } // namespace Field

        // map_to_curve_elligator2 of RFC 9380 (section 6.7.1) for curve25519, the rational map to edwards25519
        // (section 6.8.2) and clear_cofactor with h_eff = 8.
        Point map_to_curve(const Field::Element& u) {
            using Field::number;
            constexpr auto J   = number(486662);
            constexpr auto one = number(1);
            auto           x1  = -(J * Field::inverse(one + number(2) * u * u));
            if (Field::is_zero(x1))
                x1 = -J;
            const auto curve = [&](const Field::Element& x) {
                return x * (x * (x + J) + one);
            };
            const auto gx1    = curve(x1);
            const bool square = Field::is_square(gx1);
            const auto s      = square ? x1 : -x1 - J;
            const auto t      = Field::root_with_sign(square ? gx1 : curve(s), square);

            // The identity when a denominator is zero, as in the exceptional case of RFC 9380.
            Field::Element x;
            Field::Element y = one;
            if (!Field::is_zero(t) && !Field::is_zero(s + one)) {
                static const auto c1      = Field::root_with_sign(-number(486664), false);
                const auto        inverse = Field::inverse(t * (s + one));
                x                         = c1 * s * (s + one) * inverse;
                y                         = (s - one) * t * inverse;
            }
            // The point is on the curve, so the complete addition of libsodium doubles it three times.
            Point point = Field::bytes(y);
            if (Field::sign(x))
                point[31] |= 0x80;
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
