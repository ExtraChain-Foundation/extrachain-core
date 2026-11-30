/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include <boost/describe/class.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "contracts/contract_types.h"

struct LegacyTokenMigrationData {
    std::uint32_t schema = 1;
    std::string   plan_transaction_hash;
    std::string   legacy_token_id;
    std::string   target_contract_id;
    std::string   source_transaction_hash;
    std::uint64_t source_section = 0;
    std::uint64_t cutoff_section = 0;
    std::string   cutoff_section_hash;
    std::string   cutoff_control_hash;
    std::string   balances_hash;
    std::string   supply;
    // Contract effects count base units; the legacy balances of the token count whole tokens.
    std::uint32_t decimals = 0;
    // The balances come in ordered parts of Contracts::LegacyImportPartHolders. The token
    // moves to the contract with the last part.
    std::uint32_t part  = 0;
    std::uint32_t parts = 1;
};
BOOST_DESCRIBE_STRUCT(LegacyTokenMigrationData,
                      (),
                      (schema,
                       plan_transaction_hash,
                       legacy_token_id,
                       target_contract_id,
                       source_transaction_hash,
                       source_section,
                       cutoff_section,
                       cutoff_section_hash,
                       cutoff_control_hash,
                       balances_hash,
                       supply,
                       decimals,
                       part,
                       parts))

inline bool completes_legacy_import(const LegacyTokenMigrationData &migration) {
    return migration.parts != 0 && migration.part + 1 == migration.parts;
}

struct ContractTransitionData {
    std::string   contract_id;
    std::string   caller_contract_id;
    std::string   kind;
    std::string   language;
    std::string   method;
    std::string   arguments_base64;
    std::string   module_hash;
    std::string   previous_state_hash;
    std::string   state_hash;
    std::string   effects_hash;
    std::string   effects_base64;
    std::uint32_t version             = 1;
    std::uint64_t revision            = 1;
    bool          checkpoint          = false;
    std::uint64_t checkpoint_revision = 0;
    std::optional<std::string> checkpoint_state_base64;
};
BOOST_DESCRIBE_STRUCT(ContractTransitionData,
                      (),
                      (contract_id,
                       caller_contract_id,
                       kind,
                       language,
                       method,
                       arguments_base64,
                       module_hash,
                       previous_state_hash,
                       state_hash,
                       effects_hash,
                       effects_base64,
                       version,
                       revision,
                       checkpoint,
                       checkpoint_revision,
                       checkpoint_state_base64))

struct ContractTransactionData {
    std::uint32_t                         schema = 4;
    std::string                           kind;
    std::string                           language;
    std::string                           method;
    std::string                           arguments_base64;
    std::string                           module_hash;
    std::string                           previous_state_hash;
    std::string                           state_hash;
    std::string                           effects_hash;
    std::string                           effects_base64;
    std::uint32_t                         version             = 1;
    std::uint64_t                         revision            = 1;
    bool                                  checkpoint          = false;
    std::uint64_t                         checkpoint_revision = 0;
    std::optional<std::string>                           checkpoint_state_base64;
    std::vector<ContractTransitionData>   transitions;
    ExtraChain::Contracts::VerifiedInputs verified_inputs;
    std::optional<ExtraChain::Contracts::VerifiedInputs> requested_inputs;
    std::optional<LegacyTokenMigrationData> legacy_migration;
    // The signed limit of each execution of an intent. The interpreter does not report the
    // instructions that it used, so a batch budget counts the limits. A transaction without
    // an intent has no limit here and uses the runtime limit.
    std::int32_t instructions = 0;
    // The position of a contract intent in its batch. The leader writes it. A section keeps
    // its transactions in hash order, so each reader sorts by this field.
    std::uint32_t sequence = 0;
};
BOOST_DESCRIBE_STRUCT(ContractTransactionData,
                      (),
                      (schema,
                       kind,
                       language,
                       method,
                       arguments_base64,
                       module_hash,
                       previous_state_hash,
                       state_hash,
                       effects_hash,
                       effects_base64,
                       version,
                       revision,
                       checkpoint,
                       checkpoint_revision,
                       checkpoint_state_base64,
                       transitions,
                       verified_inputs,
                       requested_inputs,
                       legacy_migration,
                       instructions,
                       sequence))
