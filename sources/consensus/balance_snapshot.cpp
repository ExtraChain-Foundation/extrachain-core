#include "consensus/balance_snapshot.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <limits>
#include <set>

#include <boost/multiprecision/cpp_int.hpp>

#include "contracts/contract_hash.h"
#include "contracts/contract_module.h"
#include "contracts/contract_transaction.h"
#include "network/wire_format.h"
#include "utils/serialization.h"
#include "utils/exc_utils.h"
#include "utils/msgpack_limits.h"

namespace ExtraChain::Consensus {
    namespace {
        std::optional<ContractTransitionData> contract_transition(const LightContractSnapshotV1& snapshot) {
            if (!snapshot.transaction.meta().has_value())
                return std::nullopt;
            const auto metadata = Json::deserialize<ContractTransactionData>(snapshot.transaction.meta().value());
            if (!metadata.has_value() || metadata.value().schema != 4)
                return std::nullopt;
            if (snapshot.transaction.receiver().to_string() == snapshot.contract_id) {
                const auto& m = metadata.value();
                return ContractTransitionData {
                    .contract_id         = snapshot.contract_id,
                    .kind                = m.kind,
                    .language            = m.language,
                    .method              = m.method,
                    .arguments_base64    = m.arguments_base64,
                    .module_hash         = m.module_hash,
                    .previous_state_hash = m.previous_state_hash,
                    .state_hash          = m.state_hash,
                    .effects_hash        = m.effects_hash,
                    .effects_base64      = m.effects_base64,
                    .version             = m.version,
                    .revision            = m.revision,
                    .checkpoint          = m.checkpoint,
                    .checkpoint_revision = m.checkpoint_revision,
                };
            }
            const auto& transitions = metadata.value().transitions;
            const auto  found =
                std::ranges::find(transitions, snapshot.contract_id, &ContractTransitionData::contract_id);
            if (found == transitions.end()
                || std::ranges::count(transitions, snapshot.contract_id, &ContractTransitionData::contract_id)
                       != 1)
                return std::nullopt;
            return *found;
        }

        using RawActor = std::array<std::uint8_t, ActorId::SIZE / 2>;

        std::optional<RawActor> raw_actor(const ActorId& actor) {
            const auto& text = actor.to_string();
            RawActor    raw {};
            if (text.size() != ActorId::SIZE)
                return std::nullopt;
            for (std::size_t index = 0; index < raw.size(); ++index) {
                const auto digit = [&](std::size_t position) {
                    const char symbol = text[position];
                    return symbol >= '0' && symbol <= '9'   ? symbol - '0'
                           : symbol >= 'a' && symbol <= 'f' ? symbol - 'a' + 10
                                                            : -1;
                };
                const int high = digit(2 * index), low = digit(2 * index + 1);
                if (high < 0 || low < 0)
                    return std::nullopt;
                raw[index] = static_cast<std::uint8_t>(high << 4 | low);
            }
            return raw;
        }

        void put_number(std::vector<std::uint8_t>& out, std::uint64_t value) {
            for (; value > 127; value >>= 7)
                out.push_back(static_cast<std::uint8_t>(value & 127) | 128);
            out.push_back(static_cast<std::uint8_t>(value));
        }

        struct PackedAmount {
            std::uint8_t              scale = 0;
            std::vector<std::uint8_t> digits;
        };

        // The digits as one number and the place of the point. The root is over the text of the amount
        std::string amount_text(std::uint8_t scale, std::span<const std::uint8_t> digits) {
            boost::multiprecision::cpp_int number = 0;
            if (!digits.empty())
                boost::multiprecision::import_bits(number, digits.begin(), digits.end());
            auto text = number.str();
            if (scale != 0) {
                if (text.size() <= scale)
                    text.insert(0, scale + 1 - text.size(), '0');
                text.insert(text.size() - scale, 1, '.');
            }
            return text;
        }

        std::optional<PackedAmount> pack_amount(const BigNumberFloat& amount) {
            auto         text  = amount.to_string();
            const auto   whole = text;
            const auto   point = text.find('.');
            PackedAmount packed;
            if (point != std::string::npos) {
                if (text.size() - point - 1 > 255)
                    return std::nullopt;
                packed.scale = static_cast<std::uint8_t>(text.size() - point - 1);
                text.erase(point, 1);
            }
            // A leading zero would make the number octal
            text.erase(0, std::min(text.find_first_not_of('0'), text.size()));
            if (text.find_first_not_of("0123456789") != std::string::npos)
                return std::nullopt;
            if (!text.empty())
                boost::multiprecision::export_bits(boost::multiprecision::cpp_int(text),
                                                   std::back_inserter(packed.digits),
                                                   8);
            if (packed.digits.size() > 255 || amount_text(packed.scale, packed.digits) != whole)
                return std::nullopt;
            return packed;
        }

        class PackedReader {
        public:
            PackedReader(std::span<const std::uint8_t> bytes, std::size_t maximum)
                : bytes_(bytes)
                , maximum_(maximum) {
            }
            std::optional<std::uint64_t> number() {
                std::uint64_t value = 0;
                for (int shift = 0; shift < 64 && !bytes_.empty(); shift += 7) {
                    const auto byte = bytes_.front();
                    bytes_          = bytes_.subspan(1);
                    if (shift == 63 && byte > 1)
                        return std::nullopt;
                    value |= static_cast<std::uint64_t>(byte & 127) << shift;
                    if (byte < 128)
                        return value;
                }
                return std::nullopt;
            }
            // How many records of at least `bytes` each follow
            std::optional<std::size_t> count(std::size_t bytes) {
                const auto value = number();
                if (!value.has_value() || value.value() > maximum_
                    || value.value() > bytes_.size() / bytes)
                    return std::nullopt;
                return static_cast<std::size_t>(value.value());
            }
            std::optional<std::span<const std::uint8_t>> take(std::size_t size) {
                if (size > bytes_.size())
                    return std::nullopt;
                const auto part = bytes_.first(size);
                bytes_          = bytes_.subspan(size);
                return part;
            }
            // Accounts in their order, each once
            std::optional<std::vector<ActorId>> actors(std::size_t size, bool ordered) {
                const auto raw = take(size * std::tuple_size_v<RawActor>);
                if (!raw.has_value())
                    return std::nullopt;
                std::vector<ActorId> result;
                result.reserve(size);
                for (std::size_t index = 0; index < size; ++index) {
                    const auto part =
                        raw.value().subspan(index * std::tuple_size_v<RawActor>, std::tuple_size_v<RawActor>);
                    std::string text;
                    text.reserve(ActorId::SIZE);
                    for (const auto byte : part) {
                        text += "0123456789abcdef"[byte >> 4];
                        text += "0123456789abcdef"[byte & 15];
                    }
                    auto id = ActorId::create(text);
                    if (!id.has_value() || (ordered && !result.empty() && !(result.back() < id.value())))
                        return std::nullopt;
                    result.push_back(std::move(id.value()));
                }
                return result;
            }
            [[nodiscard]] bool finished() const {
                return bytes_.empty();
            }

        private:
            std::span<const std::uint8_t> bytes_;
            std::size_t                   maximum_;
        };
    } // namespace

    // Column after column, as each of them compresses best with its own kind: the tokens; the accounts; how many
    // tokens an account has; of each row the token, the place of the point, the size of the number, the number;
    // the nonces
    std::optional<std::vector<std::uint8_t>> pack_balances(const AccountBalances& balances,
                                                           const AccountNonces&   nonces) {
        std::map<ActorId, std::uint64_t> tokens;
        for (const auto& [key, amount] : balances)
            tokens.emplace(key.second, 0);
        std::vector<std::uint8_t> head, counts, token_column, scales, sizes, digits;
        put_number(head, tokens.size());
        const auto put_actor = [](std::vector<std::uint8_t>& out, const ActorId& actor) {
            const auto raw = raw_actor(actor);
            if (raw.has_value())
                out.insert(out.end(), raw.value().begin(), raw.value().end());
            return raw.has_value();
        };
        std::uint64_t number = 0;
        for (auto& [token, index] : tokens) {
            if (!put_actor(head, token))
                return std::nullopt;
            index = number++;
        }
        std::vector<std::uint8_t> accounts;
        std::uint64_t             account_count = 0;
        for (auto row = balances.begin(); row != balances.end(); ++account_count) {
            const auto&   account = row->first.first;
            std::uint64_t rows    = 0;
            if (!put_actor(accounts, account))
                return std::nullopt;
            for (; row != balances.end() && row->first.first == account; ++row, ++rows) {
                const auto amount = pack_amount(row->second);
                if (!amount.has_value())
                    return std::nullopt;
                put_number(token_column, tokens.at(row->first.second));
                scales.push_back(amount.value().scale);
                sizes.push_back(static_cast<std::uint8_t>(amount.value().digits.size()));
                digits.insert(digits.end(), amount.value().digits.begin(), amount.value().digits.end());
            }
            put_number(counts, rows);
        }
        put_number(head, account_count);
        std::vector<std::uint8_t> nonce_accounts, nonce_values;
        for (const auto& [account, nonce] : nonces) {
            if (!put_actor(nonce_accounts, account))
                return std::nullopt;
            put_number(nonce_values, nonce);
        }
        std::vector<std::uint8_t> nonce_count;
        put_number(nonce_count, nonces.size());
        for (const auto* column : { &accounts,
                                    &counts,
                                    &token_column,
                                    &scales,
                                    &sizes,
                                    &digits,
                                    &nonce_count,
                                    &nonce_accounts,
                                    &nonce_values })
            head.insert(head.end(), column->begin(), column->end());
        return head;
    }

    std::optional<std::pair<AccountBalances, AccountNonces>> unpack_balances(std::span<const std::uint8_t> bytes,
                                                                             std::size_t maximum) {
        constexpr std::size_t ActorBytes = std::tuple_size_v<RawActor>;
        PackedReader          reader(bytes, maximum);
        const auto            token_count = reader.count(ActorBytes);
        if (!token_count.has_value())
            return std::nullopt;
        const auto tokens        = reader.actors(token_count.value(), true);
        const auto account_count = tokens.has_value() ? reader.count(ActorBytes) : std::nullopt;
        if (!account_count.has_value())
            return std::nullopt;
        const auto accounts = reader.actors(account_count.value(), true);
        if (!accounts.has_value())
            return std::nullopt;
        std::vector<std::size_t> counts;
        std::size_t              rows = 0;
        counts.reserve(accounts.value().size());
        for (std::size_t index = 0; index < accounts.value().size(); ++index) {
            const auto count = reader.number();
            if (!count.has_value() || count.value() == 0 || count.value() > tokens.value().size()
                || rows + count.value() > maximum)
                return std::nullopt;
            counts.push_back(static_cast<std::size_t>(count.value()));
            rows += counts.back();
        }
        std::vector<std::size_t> row_tokens;
        row_tokens.reserve(rows);
        for (std::size_t index = 0; index < rows; ++index) {
            const auto token = reader.number();
            if (!token.has_value() || token.value() >= tokens.value().size())
                return std::nullopt;
            row_tokens.push_back(static_cast<std::size_t>(token.value()));
        }
        const auto scales = reader.take(rows);
        const auto sizes  = scales.has_value() ? reader.take(rows) : std::nullopt;
        if (!sizes.has_value())
            return std::nullopt;
        std::pair<AccountBalances, AccountNonces> result;
        std::size_t                               row = 0;
        for (std::size_t account = 0; account < counts.size(); ++account) {
            for (std::size_t index = 0; index < counts[account]; ++index, ++row) {
                const auto digits = reader.take(sizes.value()[row]);
                if (!digits.has_value())
                    return std::nullopt;
                const auto amount = BigNumberFloat::create(amount_text(scales.value()[row], digits.value()));
                if (!amount.has_value()
                    || !result.first
                            .emplace(std::pair { accounts.value()[account], tokens.value()[row_tokens[row]] },
                                     amount.value())
                            .second)
                    return std::nullopt;
            }
        }
        const auto nonce_count = reader.count(ActorBytes);
        if (!nonce_count.has_value())
            return std::nullopt;
        const auto nonce_accounts = reader.actors(nonce_count.value(), true);
        if (!nonce_accounts.has_value())
            return std::nullopt;
        for (const auto& account : nonce_accounts.value()) {
            const auto nonce = reader.number();
            if (!nonce.has_value())
                return std::nullopt;
            result.second.emplace(account, nonce.value());
        }
        if (!reader.finished())
            return std::nullopt;
        return result;
    }

    std::string encode_light_answer(const BalanceSnapshotV2& snapshot, std::uint64_t base_height) {
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        auto              rows = pack_balances(snapshot.balances, snapshot.nonces);
        // Every node writes amounts that pack: the old form is for the one that would not
        if (!rows.has_value())
            return base_height == 0 ? MessagePack::serialize(snapshot) : std::string();
        return MessagePack::serialize(LightBalancesV3 { .base_height = base_height,
                                                        .rows        = std::move(rows.value()),
                                                        .proof       = snapshot.proof,
                                                        .contracts   = snapshot.contracts,
                                                        .receipts    = snapshot.receipts,
                                                        .holders     = snapshot.holders });
    }

    std::expected<LightAnswer, ConsensusError> decode_light_answer(std::string_view bytes) {
        if (bytes.empty() || bytes.size() > MaximumBalanceSnapshotBytes
            || !MessagePack::has_bounded_structure(bytes, 1'000'000, MaximumSnapshotBalances, 16))
            return std::unexpected(ConsensusError::DataTooLarge);
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        auto              packed = MessagePack::deserialize<LightBalancesV3>(bytes);
        if (!packed.has_value()) {
            auto whole = decode_balance_snapshot(bytes);
            if (!whole.has_value())
                return std::unexpected(whole.error());
            return LightAnswer { .snapshot = std::move(whole.value()) };
        }
        auto rows = unpack_balances(packed.value().rows);
        if (!rows.has_value())
            return std::unexpected(ConsensusError::InvalidProof);
        return LightAnswer { .base_height = packed.value().base_height,
                             .snapshot    = { .balances  = std::move(rows.value().first),
                                              .proof     = std::move(packed.value().proof),
                                              .nonces    = std::move(rows.value().second),
                                              .contracts = std::move(packed.value().contracts),
                                              .receipts  = std::move(packed.value().receipts),
                                              .holders   = std::move(packed.value().holders) } };
    }

    std::expected<BalanceSnapshotV2, ConsensusError> decode_balance_snapshot(std::string_view bytes) {
        if (bytes.empty() || bytes.size() > MaximumBalanceSnapshotBytes
            || !MessagePack::has_bounded_structure(bytes, 1'000'000, MaximumSnapshotBalances, 16))
            return std::unexpected(ConsensusError::DataTooLarge);
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        const auto        snapshot = MessagePack::deserialize<BalanceSnapshotV2>(bytes);
        if (!snapshot.has_value())
            return std::unexpected(ConsensusError::InvalidProof);
        return snapshot.value();
    }

    std::string balance_snapshot_root(const std::map<std::pair<ActorId, ActorId>, BigNumberFloat>& balances,
                                      const std::map<ActorId, std::uint64_t>&                      nonces) {
        std::vector<std::pair<std::string, std::string>> entries;
        entries.reserve(balances.size() + nonces.size());
        for (const auto& [key, amount] : balances) {
            if (amount != 0)
                entries.emplace_back(key.first.to_string() + ':' + key.second.to_string(), amount.to_string());
        }
        for (const auto& [actor, nonce] : nonces) {
            if (nonce != 0)
                entries.emplace_back("@nonce:" + actor.to_string(), std::to_string(nonce));
        }
        return segmented_state_root("accounts", entries);
    }

    std::string contract_snapshot_value(const LightContractSnapshotV1& snapshot) {
        return MessagePack::serialize(std::tuple { snapshot.owner_id,
                                                   snapshot.kind,
                                                   snapshot.language,
                                                   snapshot.version,
                                                   snapshot.revision,
                                                   snapshot.module_hash,
                                                   snapshot.state_hash,
                                                   snapshot.transaction_hash,
                                                   snapshot.section });
    }

    std::expected<Contracts::ContractRecord, ConsensusError> verify_contract_snapshot(
        const LightContractSnapshotV1& snapshot,
        std::string_view               root) {
        const auto id    = ActorId::create(snapshot.contract_id);
        const auto owner = ActorId::create(snapshot.owner_id);
        if (!id.has_value() || id.value().is_zero() || !owner.has_value() || owner.value().is_zero()
            || snapshot.kind.empty() || snapshot.kind.size() > 64 || snapshot.version == 0
            || snapshot.version > MaximumLightContractVersions || snapshot.revision < snapshot.version
            || snapshot.section == 0 || snapshot.module.empty() || snapshot.module.size() > 2 * 1024 * 1024
            || snapshot.state.size() > Contracts::ContractMaximumStateBytes
            || Contracts::content_hash(snapshot.module) != snapshot.module_hash
            || Contracts::content_hash(snapshot.state) != snapshot.state_hash
            || !verify_state_entry_proof("contracts",
                                         snapshot.contract_id,
                                         contract_snapshot_value(snapshot),
                                         snapshot.proof,
                                         root))
            return std::unexpected(ConsensusError::InvalidProof);
        const auto language = Contracts::module_language(snapshot.module);
        if (!language.has_value() || language.value() != snapshot.language)
            return std::unexpected(ConsensusError::InvalidProof);
        auto transaction = snapshot.transaction;
        transaction.update_hash();
        if (transaction.hash() != snapshot.transaction_hash || !is_contract_transaction(transaction.type())
            || transaction.section().to_int().value_or(0) != snapshot.section)
            return std::unexpected(ConsensusError::InvalidProof);
        const auto transition = contract_transition(snapshot);
        if (!transition.has_value() || transition.value().kind != snapshot.kind
            || transition.value().language != snapshot.language || transition.value().version != snapshot.version
            || transition.value().revision != snapshot.revision
            || transition.value().module_hash != snapshot.module_hash
            || transition.value().state_hash != snapshot.state_hash || transition.value().checkpoint_revision == 0
            || transition.value().checkpoint_revision > snapshot.revision
            || (transition.value().checkpoint && transition.value().checkpoint_revision != snapshot.revision))
            return std::unexpected(ConsensusError::InvalidProof);
        Contracts::ContractRecord record {
            .contract_id    = snapshot.contract_id,
            .owner_id       = snapshot.owner_id,
            .kind           = snapshot.kind,
            .language       = snapshot.language,
            .active_version = snapshot.version,
        };
        // Only the active version is proven. Earlier slots contain no historical module or state.
        record.versions.resize(snapshot.version);
        for (std::size_t index = 0; index < record.versions.size(); ++index)
            record.versions[index].version = static_cast<std::uint32_t>(index + 1);
        auto& active       = record.versions.back();
        active.module_hash = snapshot.module_hash;
        active.module      = snapshot.module;
        Contracts::StateRevision revision {
            .revision            = snapshot.revision,
            .block               = snapshot.section,
            .previous_hash       = transition.value().previous_state_hash,
            .state_hash          = snapshot.state_hash,
            .transaction_hash    = snapshot.transaction_hash,
            .author_id           = transaction.sender().to_string(),
            .state               = snapshot.state,
            .checkpoint_revision = transition.value().checkpoint_revision,
        };
        if (transition.value().checkpoint) {
            revision.checkpoint_block            = snapshot.section;
            revision.checkpoint_hash             = snapshot.state_hash;
            revision.checkpoint_transaction_hash = snapshot.transaction_hash;
            revision.checkpoint_author_id        = revision.author_id;
        }
        active.revisions.push_back(std::move(revision));
        return record;
    }

    Contracts::ContractSummary light_contract_summary(const LightContractSnapshotV1& snapshot) {
        Contracts::ContractSummary summary {
            .contract_id      = snapshot.contract_id,
            .owner_id         = snapshot.owner_id,
            .kind             = snapshot.kind,
            .language         = snapshot.language,
            .version          = snapshot.version,
            .revision         = snapshot.revision,
            .module_hash      = snapshot.module_hash,
            .state_hash       = snapshot.state_hash,
            .transaction_hash = snapshot.transaction_hash,
            .section          = snapshot.section,
        };
        const auto transition = contract_transition(snapshot);
        if (transition.has_value()) {
            summary.checkpoint_revision = transition.value().checkpoint_revision;
            summary.replay_depth        = snapshot.revision - summary.checkpoint_revision;
            if (transition.value().checkpoint) {
                summary.checkpoint_section          = snapshot.section;
                summary.checkpoint_state_hash       = snapshot.state_hash;
                summary.checkpoint_transaction_hash = snapshot.transaction_hash;
            }
        }
        return summary;
    }

    bool verify_balance_snapshot(const BalanceSnapshotV2& snapshot, const LightClientVerifier& verifier) {
        if (snapshot.balances.size() > MaximumSnapshotBalances || snapshot.nonces.size() > MaximumSnapshotBalances
            || snapshot.contracts.size() > MaximumLightContracts || snapshot.receipts.size() > MaximumLightReceipts
            || snapshot.holders.size() > MaximumLightReceipts
            || std::ranges::any_of(snapshot.balances,
                                   [](const auto& entry) {
                                       return entry.first.first.is_zero() || entry.second < 0;
                                   })
            || std::ranges::any_of(snapshot.nonces, [](const auto& entry) {
                   return entry.first.is_zero() || entry.second == 0
                          || entry.second > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
               }))
            return false;
        const auto& proposal = snapshot.proof.finalized_proposal;
        const auto& header   = proposal.header;
        const auto& state    = proposal.state;
        if (header.protocol_version != ProtocolVersion || state.protocol_version != ProtocolVersion
            || state.network_id != header.network_id || state.epoch != header.epoch
            || state.height != header.height || state.section_root != header.section_root
            || state.validator_set_hash != header.validator_set_hash
            || header.dag_section != proposal.batch.last_section
            || hash_state_commitment(state) != header.state_commitment
            || balance_snapshot_root(snapshot.balances, snapshot.nonces) != state.account_state_root
            || !verifier.verify_finality_proof(snapshot.proof))
            return false;
        std::set<std::string> contracts;
        for (const auto& contract : snapshot.contracts) {
            if (contract.section > header.dag_section || !contracts.insert(contract.contract_id).second
                || !verify_contract_snapshot(contract, state.contract_state_root).has_value())
                return false;
        }
        std::set<std::string> receipts;
        for (const auto& receipt : snapshot.receipts) {
            if (receipt.height > header.height || !receipts.insert(receipt.transaction_hash).second
                || receipt.network_id != header.network_id || !verifier.verify_transaction_proof(receipt))
                return false;
        }
        return true;
    }
} // namespace ExtraChain::Consensus
