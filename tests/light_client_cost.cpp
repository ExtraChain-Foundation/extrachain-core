// The cost of the checks of a light client: one signature, one VRF proof, one certificate, one
// participant set, and the bytes that the client keeps for each epoch. The test values of the
// network: 7,500 expected seats, a quorum of 5,049 seats, 26 proposal seats.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

#include "consensus/voting_rules.h"
#include "open_consensus_support.h"
#include "utils/serialization.h"

namespace {
    using namespace ExtraChain::Consensus;
    using Clock = std::chrono::steady_clock;

    double microseconds(Clock::duration value) {
        return std::chrono::duration<double, std::micro>(value).count();
    }

    template <typename Function>
    double average_us(std::size_t count, Function&& function) {
        const auto start = Clock::now();
        for (std::size_t index = 0; index < count; ++index)
            function(index);
        return microseconds(Clock::now() - start) / static_cast<double>(count);
    }
} // namespace

int main(int argc, char** argv) {
    const std::vector<std::size_t> sizes = argc > 1 ? std::vector<std::size_t> { std::stoul(argv[1]) }
                                                    : std::vector<std::size_t> { 4, 64, 256, 1024, 4096 };
    Actor<KeyPrivate> network;
    network.create(ActorType::Service);

    // One signature and one VRF proof. Each signature has its own payload, so the cache of
    // verify_payload does not answer.
    {
        KeyPrivate key;
        key.generate_random();
        const auto               public_key = Utils::to_base64(key.public_key());
        std::vector<std::string> payloads, signatures;
        for (std::size_t index = 0; index < 2'000; ++index) {
            payloads.push_back("payload-" + std::to_string(index));
            signatures.push_back(sign_payload(key, payloads.back()).value());
        }
        const auto signature_us = average_us(payloads.size(), [&](std::size_t index) {
            if (!verify_payload(public_key, payloads[index], signatures[index]))
                throw std::runtime_error("signature");
        });
        const auto               vrf = Vrf::generate_key();
        std::vector<std::string> proofs;
        const auto               prove_us = average_us(500, [&](std::size_t index) {
            proofs.push_back(Vrf::prove(vrf, "alpha-" + std::to_string(index)).value());
        });
        const auto verify_us = average_us(500, [&](std::size_t index) {
            if (!Vrf::verify(vrf.public_key, "alpha-" + std::to_string(index), proofs[index]).has_value())
                throw std::runtime_error("vrf");
        });
        std::printf("signature_verify_us=%.1f vrf_prove_us=%.1f vrf_verify_us=%.1f\n", signature_us, prove_us, verify_us);
    }

    for (const auto size : sizes) {
        std::vector<OpenConsensus::Participant> participants;
        for (std::size_t index = 0; index < size; ++index)
            participants.push_back(
                OpenConsensus::random_participant(network.id(), "node-" + std::to_string(index), 1'000'000));
        const auto set          = make_validator_set(network.id(),
                                            1,
                                            OpenConsensus::records_of(participants),
                                            Utils::calculate_hash("seed"),
                                            SortitionParameters { 7'500, 5'049, 26 },
                                            3'600'000);
        const auto create_start = Clock::now();
        const auto view         = ValidatorSetView::create(set);
        const auto create_us    = microseconds(Clock::now() - create_start);
        if (!view.has_value())
            throw std::runtime_error("set");

        // All participants with seats vote. The certificate keeps them in the order of the set.
        constexpr std::size_t Certificates      = 4;
        double                verify_us         = 0;
        std::size_t           signers           = 0;
        std::size_t           certificate_bytes = 0;
        for (std::size_t round = 0; round < Certificates; ++round) {
            const std::uint64_t view_number = 10 + round;
            QuorumCertificate   certificate {
                  .network_id  = network.id(),
                  .epoch       = 1,
                  .height      = 5,
                  .view        = view_number,
                  .phase       = Phase::Prepare,
                  .header_hash = Utils::calculate_hash("header-" + std::to_string(round)),
            };
            const auto& active = view.value().active();
            certificate.signer_bitmap.assign((active.size() + 7) / 8, 0);
            for (std::size_t index = 0; index < active.size(); ++index) {
                const auto participant = std::ranges::find_if(participants, [&](const auto& candidate) {
                    return candidate.validator_id() == active[index].validator_id;
                });
                const auto ticket =
                    draw_seats(view.value(), active[index], participant->vrf, view_number, Sortition::Step::Vote);
                if (!ticket.has_value() || ticket.value().seats == 0)
                    continue;
                Vote vote { .network_id      = network.id(),
                            .epoch           = 1,
                            .height          = 5,
                            .view            = view_number,
                            .phase           = Phase::Prepare,
                            .header_hash     = certificate.header_hash,
                            .validator_id    = active[index].validator_id,
                            .sortition_proof = ticket.value().proof,
                            .seats           = ticket.value().seats };
                vote.signature =
                    sign_payload(participant->key, vote_signing_payload(vote, view.value().hash())).value();
                certificate.signer_bitmap[index / 8] |= static_cast<std::uint8_t>(1U << (index % 8));
                certificate.signatures.push_back(vote.signature);
                certificate.sortition_proofs.push_back(vote.sortition_proof);
                certificate.seats.push_back(vote.seats);
            }
            // A new view of the same set has an empty seat cache, as a client after its start.
            const auto cold  = ValidatorSetView::create(set).value();
            const auto start = Clock::now();
            if (!verify_certificate(certificate, cold, nullptr))
                throw std::runtime_error("certificate");
            verify_us += microseconds(Clock::now() - start);
            signers += certificate.signatures.size();
            certificate_bytes += MessagePack::serialize(certificate).size();
        }
        std::printf("participants=%zu set_create_ms=%.2f set_bytes=%zu signers=%.0f certificate_ms=%.2f "
                    "certificate_bytes=%zu\n",
                    size,
                    create_us / 1000,
                    MessagePack::serialize(set).size(),
                    static_cast<double>(signers) / Certificates,
                    verify_us / Certificates / 1000,
                    certificate_bytes / Certificates);
    }
    return 0;
}
