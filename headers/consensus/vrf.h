/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#pragma once

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>

#include "consensus/consensus_types.h"

// ECVRF-EDWARDS25519-SHA512-ELL2 of RFC 9381. Keys, proofs and outputs are raw byte strings.
namespace ExtraChain::Consensus::Vrf {
    inline constexpr std::size_t SeedBytes      = 32;
    inline constexpr std::size_t PublicKeyBytes = 32;
    inline constexpr std::size_t ProofBytes     = 80;
    inline constexpr std::size_t OutputBytes    = 64;

    struct KeyPair {
        std::string seed;
        std::string public_key;
    };

    EXTRACHAIN_EXPORT std::expected<KeyPair, ConsensusError> key_from_seed(std::string_view seed);
    EXTRACHAIN_EXPORT KeyPair                                generate_key();
    EXTRACHAIN_EXPORT std::expected<std::string, ConsensusError> prove(const KeyPair& key, std::string_view alpha);
    // The output of a proof that verify accepted.
    EXTRACHAIN_EXPORT std::expected<std::string, ConsensusError> proof_to_hash(std::string_view proof);
    // Returns the output only for a valid proof of this key and input. The key must be a point of the
    // prime-order subgroup: a key of small order could prove many outputs for one input.
    EXTRACHAIN_EXPORT std::expected<std::string, ConsensusError> verify(std::string_view public_key,
                                                                        std::string_view alpha,
                                                                        std::string_view proof);
    // The 48 bytes that encode_to_curve maps to a point, for the test vectors of RFC 9381.
    EXTRACHAIN_EXPORT std::string encode_to_curve_bytes(std::string_view message);
} // namespace ExtraChain::Consensus::Vrf
