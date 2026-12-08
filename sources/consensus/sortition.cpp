/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/sortition.h"

#include <array>
#include <cstring>

#include <boost/multiprecision/cpp_bin_float.hpp>
#include <sodium.h>

namespace ExtraChain::Consensus::Sortition {
    namespace {
        using Float = boost::multiprecision::cpp_bin_float_50;

        void append_number(std::string& out, std::uint64_t value) {
            for (int shift = 56; shift >= 0; shift -= 8)
                out.push_back(static_cast<char>((value >> shift) & 0xff));
        }

        // The first 32 bytes of the output as a fraction in [0, 1).
        Float fraction(std::string_view output) {
            Float value  = 0;
            Float factor = 1;
            for (std::size_t index = 0; index < 32 && index < output.size(); ++index) {
                factor /= 256;
                value += factor * static_cast<unsigned char>(output[index]);
            }
            return value;
        }
    } // namespace

    std::string input(const ActorId&   network_id,
                      std::uint64_t    epoch,
                      std::string_view seed,
                      std::uint64_t    view,
                      Step             step) {
        std::string out = "ExtraChain sortition v1";
        const auto  network = network_id.to_string();
        append_number(out, network.size());
        out.append(network);
        append_number(out, epoch);
        append_number(out, seed.size());
        out.append(seed);
        append_number(out, view);
        out.push_back(static_cast<char>(step));
        return out;
    }

    std::uint64_t seats(std::string_view output,
                        std::uint64_t    weight,
                        std::uint64_t    total_weight,
                        std::uint64_t    expected_seats) {
        if (weight == 0 || total_weight == 0 || expected_seats == 0 || weight > total_weight)
            return 0;
        if (expected_seats >= total_weight)
            return weight;

        const Float p       = Float(expected_seats) / Float(total_weight);
        const Float target  = fraction(output);
        const Float ratio   = p / (Float(1) - p);
        // P(0 seats) = (1 - p)^weight
        Float       term    = exp(Float(weight) * log(Float(1) - p));
        Float       sum     = term;
        std::uint64_t count = 0;
        while (sum <= target && count < weight) {
            term *= Float(weight - count) / Float(count + 1) * ratio;
            ++count;
            sum += term;
            // The remaining probability is below the precision of the output: stop at the last seat.
            if (term == 0)
                break;
        }
        return count;
    }

    std::string priority(std::string_view output, std::uint64_t seats) {
        std::string best;
        for (std::uint64_t seat = 1; seat <= seats; ++seat) {
            std::string message(output);
            append_number(message, seat);
            std::array<unsigned char, crypto_hash_sha256_BYTES> digest {};
            crypto_hash_sha256(digest.data(), reinterpret_cast<const unsigned char*>(message.data()), message.size());
            std::string candidate(reinterpret_cast<const char*>(digest.data()), digest.size());
            if (best.empty() || candidate < best)
                best = std::move(candidate);
        }
        return best;
    }
} // namespace ExtraChain::Consensus::Sortition
