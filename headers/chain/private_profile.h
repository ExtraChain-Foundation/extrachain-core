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

#pragma once

#include <deque>
#include <shared_mutex>

#include "chain/actor.h"

enum class PrivateProfileError {
    Unknown,
    NoActor,
    ZeroActor
};

enum class ImportError {
    NoNetworkId,
    EmptyProfile,
    CryptoError,
    NoActor,
    FileError
};

enum class PrivateProfileReadError {
    File,
    Decrypt,
    Json
};

struct ImportedUser {
    std::string                              version;
    uint64_t                                 date = 0;
    ActorId                                  system;
    ActorId                                  main;
    std::vector<Actor<KeyPrivate>>           actors;
    std::vector<Actor<KeyPrivate>>           imports;
    std::unordered_map<ActorId, std::string> wallet_names;
    uint64_t                                 creation_date = 0;
    uint64_t                                 modified_date = 0;
};
BOOST_DESCRIBE_STRUCT(ImportedUser,
                      (),
                      (date, system, main, actors, imports, wallet_names, creation_date, modified_date))

namespace ExtraChain::Core {
    class ExtraChainNode;
}

class EXTRACHAIN_EXPORT PrivateProfile {
    // A copy of a profile has a mutex of its own
    struct CopiedMutex {
        CopiedMutex() = default;
        CopiedMutex(const CopiedMutex &) {
        }
        CopiedMutex &operator=(const CopiedMutex &) {
            return *this;
        }
        std::shared_mutex value;
    };

public:
    PrivateProfile() = default; // only for json
    static PrivateProfile                                         create(const Actor<KeyPrivate>          &system_actor,
                                                                         const Actor<KeyPrivate>          &main_actor,
                                                                         const std::string                &hash,
                                                                         ExtraChain::Core::ExtraChainNode *node,
                                                                         bool                              is_save = true);
    static std::expected<PrivateProfile, PrivateProfileReadError> read(
        const ActorId                    &actor_id,
        const std::string                &hash,
        ExtraChain::Core::ExtraChainNode *node,
        const std::optional<KeyPass>     &key = std::nullopt);
    static PrivateProfile load(const ActorId                    &actor_id,
                               const std::string                &hash,
                               ExtraChain::Core::ExtraChainNode *node,
                               const std::optional<KeyPass>     &key = std::nullopt);
    static PrivateProfile import(const ImportedUser               &imported_user,
                                 const std::string                &hash,
                                 ExtraChain::Core::ExtraChainNode *node);

    const Actor<KeyPrivate>              &system() const;
    const Actor<KeyPrivate>              &current() const;
    std::vector<Actor<KeyPrivate>>        actors() const;
    const std::vector<Actor<KeyPrivate>> &imports() const;

    std::expected<std::reference_wrapper<const Actor<KeyPrivate>>, PrivateProfileError> main() const;

    ActorId system_id() const {
        return system_;
    }

    ActorId main_id() const {
        return main_;
    }

    bool change_current(const ActorId &actorId);
    void add_wallet(const Actor<KeyPrivate> &actor, bool is_save = true);
    bool rename_wallet(const ActorId &actor_id, const std::string &wallet_name);

    std::expected<std::reference_wrapper<const Actor<KeyPrivate>>, PrivateProfileError> get_actor(
        const ActorId &actorId) const;
    bool               loaded();
    const std::string &hash() const;

    // Re-encrypts the profile file under a new hash. The contents are untouched:
    // only the key guarding them changes
    void reencrypt(const std::string &new_hash);

    // Follows a hash change that did not go through this file: a new profile keeps
    // its data in the seed, but seed_hex() and export still read the hash from here
    void set_hash(const std::string &new_hash) {
        hash_ = new_hash;
    }

    std::unordered_map<ActorId, std::string> wallet_names() const;

    std::uint64_t creation_date() const {
        return creation_date_;
    }
    std::uint64_t modified_date() const {
        return modified_date_;
    }

    // The seed profile owns the file of this profile
    void keep_seed_file() {
        seed_backed_ = true;
    }

    std::expected<std::string, ImportError> export_actor(const ActorId &actor_id);
    void                                    add_imported_actor(const Actor<KeyPrivate> &imported_actor);

private:
    void                                                   save(std::uint64_t modified_date = 0);
    std::expected<PrivateProfile, PrivateProfileReadError> read(const std::optional<KeyPass> &key = std::nullopt);
    void                                                   load(const std::optional<KeyPass> &key = std::nullopt);
    std::filesystem::path                                  path();

    ActorId                                  system_;
    ActorId                                  main_;
    ActorId                                  current_;
    std::string                              hash_;
    bool                                     seed_backed_ = false;
    // The chats restore their accounts while the storage threads sign with the ones that are here: an account
    // keeps its place for as long as the profile lives
    std::deque<Actor<KeyPrivate>>            actors_;
    mutable CopiedMutex                      actors_mutex_;
    std::vector<Actor<KeyPrivate>>           imports_;
    std::unordered_map<ActorId, std::string> wallet_names_;
    std::uint64_t                            creation_date_ = 0;
    std::uint64_t                            modified_date_ = 0;

    ExtraChain::Core::ExtraChainNode *node;

    BOOST_DESCRIBE_CLASS(PrivateProfile,
                         (),
                         (),
                         (),
                         (system_, main_, actors_, imports_, wallet_names_, creation_date_, modified_date_))
};

class SeedProfile {
public:
    std::expected<void, bool>                                  save(const std::string &hash);
    static std::expected<SeedProfile, PrivateProfileReadError> load(const std::string &file_name,
                                                                    const std::string &password);

    void                           generate();
    std::vector<Actor<KeyPrivate>> generate_other(ExtraChain::Core::ExtraChainNode *node);
    Actor<KeyPrivate>              next_wallet();
    Actor<KeyPrivate>              next_service();
    // Keys that do not come from the seed: kept beside it, under the same password
    void                                  add_service_key(const Actor<KeyPrivate> &actor);
    const std::vector<Actor<KeyPrivate>> &service_keys() const {
        return service_keys_;
    }

    MasterSeed seed() {
        return seed_;
    }

    void set(MasterSeed seed) {
        seed_ = seed;
    }

    const std::vector<Actor<KeyPrivate>> &actors() const {
        return actors_;
    }

    const std::string &filename() const {
        return filename_;
    }

    SeedProfile &operator=(const SeedProfile &) = default;

private:
    MasterSeed                     seed_ = MasterSeed();
    std::string                    filename_;
    std::vector<Actor<KeyPrivate>> actors_;
    std::vector<Actor<KeyPrivate>> service_keys_;
};
