/*
 * ExtraChain Core
 * Copyright (C) 2026 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "chain/actor_index.h"
#include "chain/dag.h"
#include "consensus/balance_snapshot.h"
#include "consensus/base_state.h"
#include "consensus/consensus_service.h"
#include "consensus/light_client.h"
#include "consensus/thin_history.h"
#include "core/extrachain_node.h"
#include "network/wire_format.h"
#include "utils/compression.h"
#include "utils/exc_logs.h"
#include "utils/file_io.h"

// The records of the old epochs of a node that does not keep their blocks: folder consensus/thin
namespace ExtraChain::Consensus {
    std::filesystem::path ConsensusService::thin_folder() const {
        return directory_ / ThinFolderName;
    }

    bool ConsensusService::store_thin_record(const ThinEpochV1& record) {
        const auto bytes  = encode_thin_epoch(record);
        const auto packed = bytes.has_value() ? Compression::compress(bytes.value(), {}, 19)
                                              : std::unexpected(Compression::Error::InvalidInput);
        return packed.has_value()
               && FileIo::write_atomic(thin_folder() / thin_record_name(record.epoch), packed.value()).has_value();
    }

    // On the storage worker. Each record goes from one signed state to the next one before it is stored, so the
    // blocks of an epoch are not needed once its record is here. False: a record cannot be made, and the blocks
    // stay
    bool ConsensusService::thin_history_to(std::uint64_t until) {
        WireFormat::Scope                   canonical(WireFormat::Mode::Canonical);
        StartDocumentV1                     document;
        std::shared_ptr<const EpochHistory> epochs;
        {
            std::lock_guard lock(mutex_);
            if (!consensus_)
                return false;
            document = consensus_->start();
            epochs   = consensus_->epochs();
        }
        const auto refuse = [&](std::uint64_t epoch, ConsensusError error) {
            // An epoch with contracts keeps its blocks: nothing is wrong with it
            if (error == ConsensusError::NotReady)
                eLog("[Shadow] The blocks of epoch {} stay: a thinned record cannot hold them", epoch);
            else
                eWarning("[Shadow] The blocks of epoch {} stay: no thinned record holds (error {})",
                         epoch,
                         std::to_underlying(error));
            return false;
        };
        const auto start_of = [&](std::uint64_t epoch) -> std::optional<EpochStartV1> {
            const auto found = epochs->after(epoch - 1, 1);
            if (!found.has_value() || found.value().empty() || found.value().front().validators.epoch != epoch)
                return std::nullopt;
            return found.value().front();
        };
        const auto kept_state = [&](std::uint64_t epoch, std::uint64_t section) -> std::optional<ThinState> {
            const auto bytes    = FileIo::read_all(directory_ / fmt::format("base-state-{}.msgpack", epoch));
            const auto state    = bytes.has_value() ? decode_base_state(bytes.value())
                                                    : std::unexpected(ConsensusError::StorageUnavailable);
            const auto accounts = state.has_value()
                                      ? unpack_balances(state.value().accounts, MaximumBaseStateAccounts)
                                      : std::nullopt;
            if (!accounts.has_value())
                return std::nullopt;
            return ThinState { .section  = section,
                               .balances = accounts.value().first,
                               .nonces   = accounts.value().second };
        };

        const auto floor = static_cast<std::uint64_t>(
            std::max<std::int64_t>(0, node_.dag()->history_floor().to_int().value_or(0)));
        std::uint64_t   first = std::max<std::uint64_t>(1, epochs->epoch_at_section(floor + 1));
        std::error_code error;
        std::filesystem::create_directories(thin_folder(), error);
        while (first < until && std::filesystem::exists(thin_folder() / thin_record_name(first), error))
            ++first;
        if (first >= until)
            return true;

        auto light = LightClientVerifier::from_checked_history(document, epochs);
        if (!light.has_value())
            return refuse(first, light.error());
        const auto read_section = [&](std::uint64_t section) {
            return node_.dag()->read_section(SectionId(section));
        };
        const auto read_key = [&](const ActorId& account) -> std::optional<std::string> {
            const auto actor = node_.actor_index()->read_actor(account, ActorGetType::NoRequest);
            if (!actor.has_value())
                return std::nullopt;
            const auto key = actor.value().key().public_key();
            return std::string(key.begin(), key.end());
        };
        const auto sample_of = [&](std::uint64_t epoch) {
            const auto group = thin_group(epoch) * ThinSampleEpochs + 1;
            const auto begin = start_of(group);
            const auto after = start_of(group + ThinSampleEpochs);
            return begin.has_value() && after.has_value()
                       ? thin_sample_period(document, begin.value(), after.value())
                       : UINT64_MAX;
        };

        const auto               began = std::chrono::steady_clock::now();
        std::optional<ThinState> state;
        std::vector<ThinEpochV1> waiting;
        std::uint64_t            made   = 0;
        const auto               follow = [&](const ThinEpochV1& record) -> std::expected<void, ConsensusError> {
            const auto next = start_of(record.epoch + 1);
            if (!next.has_value())
                return std::unexpected(ConsensusError::DataUnavailable);
            const auto followed = follow_thin_epoch(state.value(),
                                                    record,
                                                    document,
                                                    next.value(),
                                                    sample_of(record.epoch),
                                                    light.value());
            if (!followed.has_value())
                return followed;
            if (!store_thin_record(record))
                return std::unexpected(ConsensusError::StorageFailure);
            ++made;
            return {};
        };
        for (auto epoch = first; epoch < until; ++epoch) {
            const auto start = start_of(epoch);
            const auto next  = start_of(epoch + 1);
            if (!start.has_value() || !next.has_value())
                return refuse(epoch, ConsensusError::DataUnavailable);
            const auto section = start.value().bootstrap.first_dag_section;
            auto       record =
                make_thin_epoch(document, next.value(), section, sample_of(epoch), read_section, read_key);
            if (!record.has_value())
                return refuse(epoch, record.error());
            if (!state.has_value() && waiting.empty())
                state = kept_state(epoch, section - 1);
            if (state.has_value()) {
                if (const auto followed = follow(record.value()); !followed.has_value())
                    return refuse(epoch, followed.error());
                continue;
            }
            // The first time on a long chain: the states of its first epochs are not here, and the way back from
            // the next one that is gives them
            waiting.push_back(std::move(record.value()));
            const auto after = kept_state(epoch + 1, waiting.back().last_section);
            if (!after.has_value())
                continue;
            auto before = thin_state_before(waiting, after.value().balances, after.value().nonces);
            if (!before.has_value())
                return refuse(epoch, before.error());
            state = std::move(before.value());
            if (waiting.front().epoch == 1) {
                const auto origin = pack_balances(state.value().balances, state.value().nonces);
                if (!origin.has_value()
                    || !FileIo::write_atomic(thin_folder() / ThinOriginName,
                                             std::string(origin.value().begin(), origin.value().end()))
                            .has_value())
                    return refuse(epoch, ConsensusError::StorageFailure);
            }
            for (const auto& kept : waiting)
                if (const auto followed = follow(kept); !followed.has_value())
                    return refuse(kept.epoch, followed.error());
            waiting.clear();
        }
        if (!waiting.empty())
            return refuse(waiting.front().epoch, ConsensusError::DataUnavailable);
        eInfo("[Shadow] {} old epochs are thinned: {} requests stay whole, {} are summed up, {} ms",
              made,
              state.value().transactions,
              state.value().summed,
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began)
                  .count());
        return true;
    }
} // namespace ExtraChain::Consensus
