#pragma once

#include <expected>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "chain/transaction.h"
#include "consensus/consensus_protocol.h"
#include "consensus/consensus_types.h"
#include "consensus/storage_checks.h"

namespace ExtraChain::Consensus {
    struct MiningState;

    // The stake of one account. A deposit burns native coins; the state keeps them until the exit.
    struct StakeEntry {
        // The record of the last deposit: the keys and the node of the participant.
        ValidatorRecord record;
        std::uint64_t   units = 0;
        // The block time when the remaining stake may go back to the account. In TWO_FAULT, the clock
        // starts after exclusion from both scheduled committees.
        std::uint64_t release_time = 0;
        bool          penalized    = false;
        // The packed units that the participant declared, and the checks of the last rounds by round.
        std::uint64_t                             storage_units = 0;
        std::map<std::uint64_t, PackedCheckRound> storage_checks;
        // The block time of the last request of the account: a deposit, StakeActive, or a storage request.
        std::uint64_t active_time = 0;

#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        // This trailing field preserves the legacy encoding of entries without an exit. Replaying a
        // TWO_FAULT history with exits or penalties under the former rules requires a protocol upgrade.
        bool exit_requested = false;

        template <typename Packer>
        void msgpack_pack(Packer& packer) const {
            if (exit_requested)
                msgpack::type::make_define_array(record,
                                                 units,
                                                 release_time,
                                                 penalized,
                                                 storage_units,
                                                 storage_checks,
                                                 active_time,
                                                 exit_requested)
                    .msgpack_pack(packer);
            else
                msgpack::type::make_define_array(record,
                                                 units,
                                                 release_time,
                                                 penalized,
                                                 storage_units,
                                                 storage_checks,
                                                 active_time)
                    .msgpack_pack(packer);
        }

        void msgpack_unpack(const msgpack::object& object) {
            exit_requested = false;
            msgpack::type::make_define_array(record,
                                             units,
                                             release_time,
                                             penalized,
                                             storage_units,
                                             storage_checks,
                                             active_time,
                                             exit_requested)
                .msgpack_unpack(object);
        }
#else
        MSGPACK_DEFINE(record, units, release_time, penalized, storage_units, storage_checks, active_time)
#endif
    };

    // A stake without a request in this many epochs has no weight, also in the bootstrap epochs: when its
    // node is offline, the participants that are online keep the quorum. The node sends StakeActive each
    // half epoch.
    inline constexpr std::uint64_t InactiveEpochs = 3;

    // Two votes of one participant for different blocks in the same view and step, both signed for the
    // validator set with this hash.
    struct DoubleVoteEvidence {
        Vote        first;
        Vote        second;
        std::string validator_set_hash;

        MSGPACK_DEFINE(first, second, validator_set_hash)
    };

    using StakeReleases = std::map<std::string, std::uint64_t>;

    struct StakeReleaseCommittees {
        const ValidatorSet& current;
        const ValidatorSet& next;
    };

    [[nodiscard]] bool is_stake_operation(IntentOperation operation);
    // The base units of a decimal amount of the native coin, or nothing for more than eight decimals.
    [[nodiscard]] std::optional<std::uint64_t> native_units(std::string_view amount);

    // The metadata of a deposit: the record of the participant, signed by its account. It names the vote
    // key, the VRF key, and the node of the participant.
    std::expected<std::string, ConsensusError> stake_deposit_metadata(const ActorId&           network,
                                                                      const Actor<KeyPrivate>& account,
                                                                      const KeyPrivate&        vote_key,
                                                                      std::string_view         vrf_public_key,
                                                                      std::string              node_identifier);

    // A deposit: the Burn transaction of a StakeDeposit intent; `parent_time` is the block time.
    std::expected<void, ConsensusError> apply_stake_deposit(MiningState&          state,
                                                            const IntentEnvelope& envelope,
                                                            std::uint64_t         parent_time);
    // An exit or evidence of a fault; `parent_time` is the block time that the batch carries.
    std::expected<void, ConsensusError> apply_stake_request(MiningState&          state,
                                                            const IntentEnvelope& envelope,
                                                            std::uint64_t         parent_time);
    // Returns matured stakes. In TWO_FAULT, both authenticated committees are required to start or
    // complete a release.
    StakeReleases release_stakes(MiningState&                  state,
                                 std::uint64_t                 parent_time,
                                 const StakeReleaseCommittees* committees = nullptr);

    // True when the account sent a request in the last InactiveEpochs epochs before `time`.
    [[nodiscard]] bool stake_active(const MiningState& state, const StakeEntry& entry, std::uint64_t time);

    // The weight of a stake in an epoch that the state at block time `time` gives: min(proven packed
    // units, storage_factor * stake coins) after the bootstrap epochs, the stake coins alone before them.
    // Zero for a stake that does not take part or is not active.
    std::uint64_t stake_weight(const MiningState& state,
                               const StakeEntry&  entry,
                               std::uint64_t      epoch,
                               std::uint64_t      time);

    // The participants of an epoch from the stake state, by stake_weight. Empty when nobody qualifies.
    // The rules version in the metadata of a StakeActive: empty is version 1, otherwise a decimal number above 1
    std::optional<std::uint32_t> rules_signal(std::string_view metadata);

    // The rules of the epoch after the next one: the highest version above the current one that accounts with
    // the weight of a quorum of this set say their nodes know. A network never goes back to older rules
    std::uint32_t next_rules_version(const MiningState& state, const ValidatorSet& validators);

    std::vector<ValidatorRecord> stake_participants(const MiningState& state,
                                                    std::uint64_t      epoch,
                                                    std::uint64_t      time);

#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
    struct SafeEpochRotation {
        ValidatorSet validators;
        bool         carried = false;
    };

    [[nodiscard]] EXTRACHAIN_EXPORT std::expected<SafeEpochRotation, ConsensusError> derive_safe_epoch_rotation(
        const StartDocumentV1& start,
        const ValidatorSet&    current,
        const ValidatorSet&    next,
        const Proposal&        last,
        const MiningState&     state);
#endif

    // The participants of the epoch after `next`: the stakes at the last block of `current` give them. Every node
    // gets the same set, and a node that begins with a state checks the set of a peer with it
    [[nodiscard]] EXTRACHAIN_EXPORT std::expected<ValidatorSet, ConsensusError> derive_next_participants(
        const StartDocumentV1& start,
        const ValidatorSet&    current,
        const ValidatorSet&    next,
        const Proposal&        last,
        const MiningState&     state);

    // The stake of one account as an operator sees it.
    struct StakeStatus {
        StakeEntry entry;
        // Whole ExC available to storage. A voluntary pending TWO_FAULT exit can still take part.
        std::uint64_t coins = 0;
        // The declared units that the checks accept.
        std::uint64_t proven_units = 0;
        // The weight in the set of `epoch`, the next set that the final state gives. The set keeps
        // only the MaximumCommitteeSize largest weights.
        std::uint64_t weight = 0;
        std::uint64_t epoch  = 0;
    };

    std::string stake_release_identity(const ActorId& network, const SectionId& section);
    std::expected<Transaction, ConsensusError>   make_stake_release_transaction(const ActorId&       network,
                                                                                std::uint64_t        section,
                                                                                const StakeReleases& releases);
    std::expected<StakeReleases, ConsensusError> decode_stake_release_transaction(const Transaction& transaction);
    // The credits of a release for the ledger.
    std::expected<std::map<ActorId, BigNumberFloat>, ConsensusError> stake_release_deltas(
        const Transaction& transaction);
} // namespace ExtraChain::Consensus
