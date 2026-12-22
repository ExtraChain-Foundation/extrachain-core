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

#include "chain/private_profile.h"

#include "core/extrachain_node.h"
#include "encryption/encryption_tools.h"
#include "utils/exc_utils.h"
#include "utils/file_io.h"

PrivateProfile PrivateProfile::create(const Actor<KeyPrivate>          &system_actor,
                                      const Actor<KeyPrivate>          &main_actor,
                                      const std::string                &hash,
                                      ExtraChain::Core::ExtraChainNode *node,
                                      bool                              is_save) {
    PrivateProfile user;
    user.actors_.push_back(system_actor);
    user.actors_.push_back(main_actor);

    user.system_        = system_actor.id();
    user.main_          = main_actor.id();
    user.hash_          = hash;
    user.creation_date_ = Utils::current_date_ms();
    user.modified_date_ = user.creation_date_;
    user.node           = node;
    if (is_save) {
        user.save();
    }
    return user;
}

std::expected<PrivateProfile, PrivateProfileReadError> PrivateProfile::read(const ActorId     &actor_id,
                                                                            const std::string &hash,
                                                                            ExtraChain::Core::ExtraChainNode *node,
                                                                            const std::optional<KeyPass> &key) {
    PrivateProfile user;
    user.system_ = actor_id;
    user.hash_   = hash;
    user.node    = node;
    return user.read(key);
}

PrivateProfile PrivateProfile::load(const ActorId                    &actor_id,
                                    const std::string                &hash,
                                    ExtraChain::Core::ExtraChainNode *node,
                                    const std::optional<KeyPass>     &key) {
    PrivateProfile user;
    user.system_ = actor_id;
    user.hash_   = hash;
    user.node    = node;
    user.load(key);
    return user;
}

PrivateProfile PrivateProfile::import(const ImportedUser               &imported_user,
                                      const std::string                &hash,
                                      ExtraChain::Core::ExtraChainNode *node) {
    PrivateProfile private_profile;
    private_profile.hash_         = hash;
    private_profile.actors_.assign(imported_user.actors.begin(), imported_user.actors.end());
    private_profile.imports_      = imported_user.imports;
    private_profile.wallet_names_ = imported_user.wallet_names;

    if (imported_user.creation_date == 0) {
        // Version compatibility: 0.15.0
        private_profile.creation_date_ = Utils::current_date_ms();
        private_profile.modified_date_ = private_profile.creation_date_;
    } else {
        private_profile.creation_date_ = imported_user.creation_date;
        private_profile.modified_date_ = imported_user.modified_date;
    }

    private_profile.system_  = imported_user.system;
    private_profile.main_    = imported_user.main;
    private_profile.current_ = imported_user.system;
    private_profile.node     = node;

    // The profile can be here already and hold a wallet that is younger than the export
    std::error_code error;
    if (const auto file = private_profile.path(); std::filesystem::exists(file, error)) {
        const auto here = read(imported_user.system, hash, node);
        if (here.has_value()) {
            const auto add = [](auto &list, const Actor<KeyPrivate> &actor) {
                if (std::ranges::find(list, actor.id(), &Actor<KeyPrivate>::id) == list.end()) {
                    list.push_back(actor);
                }
            };
            for (const auto &actor : here.value().actors_) {
                add(private_profile.actors_, actor);
            }
            for (const auto &actor : here.value().imports_) {
                add(private_profile.imports_, actor);
            }
            private_profile.wallet_names_.insert(here.value().wallet_names_.begin(),
                                                 here.value().wallet_names_.end());
        } else {
            // Another password guards it: it stays beside the new one
            auto kept = file;
            kept += ".before-import-" + std::to_string(Utils::current_date_ms());
            std::filesystem::rename(file, kept, error);
            eWarning("[PrivateProfile] The profile that was here does not open with this password and stays as {}",
                     kept.filename().string());
        }
    }

    private_profile.save();
    return private_profile;
}

const Actor<KeyPrivate> &PrivateProfile::system() const {
    if (system_.is_zero()) {
        eFatal("ExtraUser system error");
    }

    auto system_actor = get_actor(system_);
    if (!system_actor.has_value()) {
        eFatal("ExtraUser system error");
    }
    return system_actor->get();
}

const Actor<KeyPrivate> &PrivateProfile::current() const {
    if (current_.is_zero())
        return system();

    auto current_actor = get_actor(current_);
    if (!current_actor.has_value()) {
        eFatal("ExtraUser current error");
    }
    return current_actor.value().get();
}

std::vector<Actor<KeyPrivate>> PrivateProfile::actors() const {
    std::shared_lock lock(actors_mutex_.value);
    return { actors_.begin(), actors_.end() };
}

const std::vector<Actor<KeyPrivate>> &PrivateProfile::imports() const {
    return imports_;
}

std::expected<std::reference_wrapper<const Actor<KeyPrivate>>, PrivateProfileError> PrivateProfile::main() const {
    if (main_.is_zero()) {
        eFatal("Zero main");
    }
    return get_actor(main_);
}

bool PrivateProfile::change_current(const ActorId &actorId) {
    auto changed_actor = get_actor(actorId);
    if (!changed_actor.has_value()) {
        return false;
    }

    current_ = actorId;
    return true;
}

void PrivateProfile::add_wallet(const Actor<KeyPrivate> &actor, bool is_save) {
    {
        std::unique_lock lock(actors_mutex_.value);
        actors_.push_back(actor);
    }

    if (is_save) {
        save();
    }
}

bool PrivateProfile::rename_wallet(const ActorId &actor_id, const std::string &wallet_name) {
    if (wallet_name.empty()) {
        return false;
    }

    // TODO: check unicode

    // if (wallet_name.size() > 50) {
    //     return false;
    // }

    bool is_exists = node->actor_index()->exists(actor_id);
    if (!is_exists) {
        return false;
    }

    this->wallet_names_[actor_id] = wallet_name;
    // eLog("_____> {} {} {}", fmt::ptr(this), fmt::ptr(&wallet_names_), wallet_names_);

    save();
    return true;
}

std::expected<std::reference_wrapper<const Actor<KeyPrivate>>, PrivateProfileError> PrivateProfile::get_actor(
    const ActorId &actorId) const {
    if (actorId.is_zero()) {
        return std::unexpected(PrivateProfileError::ZeroActor);
    }

    std::shared_lock lock(actors_mutex_.value);
    for (const auto &actor : std::as_const(actors_)) {
        if (actorId == actor.id()) {
            return std::ref(actor);
        }
    }

    return std::unexpected(PrivateProfileError::NoActor);
}

bool PrivateProfile::loaded() {
    return !system_.is_zero() && !actors_.empty();
}

const std::string &PrivateProfile::hash() const {
    return hash_;
}

void PrivateProfile::save(uint64_t modified_date) {
    // The file of a seed profile holds the master seed: written over by this object, the seed was gone
    if (seed_backed_) {
        return;
    }
    if (modified_date == 0) {
        modified_date = Utils::current_date_ms();
    }
    this->modified_date_ = modified_date;

    auto json_bytes = Json::serialize(*this);
    // eLog("_____ {}", json_bytes);
    auto encrypted = Cryptography::symmetric_encrypt_password(Bytes(json_bytes.begin(), json_bytes.end()), hash_);
    if (!encrypted.has_value()) {
        eFatal("Incorrect private profile save");
    }

    if (!FileIo::write_private_atomic(path(), ByteArray(encrypted.value()).toString()).has_value()) {
        eFatal("[Accounts] Cannot persist private profile");
    }
}

void PrivateProfile::reencrypt(const std::string &new_hash) {
    hash_ = new_hash;
    save();
}

std::expected<PrivateProfile, PrivateProfileReadError> PrivateProfile::read(const std::optional<KeyPass> &key) {
    std::ifstream file(path(), std::ios::binary);
    if (!file) {
        return std::unexpected(PrivateProfileReadError::File);
    }
    std::string data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    auto json_bytes = key.has_value() && !data.starts_with("ECP2")
                          ? Cryptography::symmetric_decrypt(ByteArray(data).toBytes(), key.value())
                          : Cryptography::symmetric_decrypt_password(ByteArray(data).toBytes(), hash_);
    if (!json_bytes.has_value()) {
        // eWarning("Incorrect private profile load");
        return std::unexpected(PrivateProfileReadError::Decrypt);
    }

    auto profile = Json::deserialize<PrivateProfile>(json_bytes.value());
    if (!profile.has_value()) {
        // eWarning("Incorrect private profile load: incorrect json");
        return std::unexpected(PrivateProfileReadError::Json);
    }

    return profile.value();
}

void PrivateProfile::load(const std::optional<KeyPass> &key) {
    auto profile = this->read(key);
    if (!profile.has_value()) {
        return;
    }

    this->system_       = profile->system_;
    this->current_      = profile->system_;
    this->main_         = profile->main_;
    this->actors_       = profile->actors_;
    this->imports_      = profile->imports_;
    this->wallet_names_ = profile->wallet_names_;

    if (profile->creation_date_ == 0) {
        // Version compatibility: 0.15.0
        auto file_creation_time = Utils::read_file_creation_time_ms(path());

        this->creation_date_ =
            file_creation_time.has_value() ? file_creation_time.value() : Utils::current_date_ms();
        this->modified_date_ = this->creation_date_;
        this->save();
    } else {
        this->creation_date_ = profile->creation_date_;
        this->modified_date_ = profile->modified_date_;
    }

    if (profile->main_.is_zero()) {
        if (this->actors_.size() > 1) {
            // Version compatibility: 0.19.0
            this->main_ = this->actors_[1].id();
        } else {
            // Version compatibility: 0.17.0
            Actor<KeyPrivate> main_actor;
            main_actor.create(ActorType::User);
            this->actors_.insert(this->actors_.begin() + 1, main_actor);
            this->main_      = main_actor.id();
            auto save_result = node->actor_index()->store_new_actor(main_actor.to_public());
            if (!save_result.has_value() && save_result.error() != ActorSaveError::AlreadyExists) {
                eWarning("[PrivateProfile] Cannot save main actor: error {}",
                         static_cast<int>(save_result.error()));
            }
        }

        this->save();
    }
}

std::filesystem::path PrivateProfile::path() {
    return Profiles::folder + Utils::platformDelimeter() + system_.to_string() + Profiles::format;
}

std::unordered_map<ActorId, std::string> PrivateProfile::wallet_names() const {
    return wallet_names_;
}

std::expected<std::string, ImportError> PrivateProfile::export_actor(const ActorId &actor_id) {
    auto actor = get_actor(actor_id);
    if (!actor.has_value()) {
        return std::unexpected(ImportError::NoActor);
    }

    return Json::serialize(actor);
}

void PrivateProfile::add_imported_actor(const Actor<KeyPrivate> &imported_actor) {
    imports_.push_back(imported_actor);
}

namespace {
    const std::string ServiceKeysSuffix = ".keys";
}

std::expected<void, bool> SeedProfile::save(const std::string &password) {
    if (password.empty() || actors_.empty()) {
        return std::unexpected(false);
    }
    const auto encrypted = Cryptography::symmetric_encrypt_password(Bytes(seed_.begin(), seed_.end()), password);
    if (!encrypted.has_value()) {
        return std::unexpected(false);
    }
    const auto filename = fmt::format("{}/{}{}", Profiles::folder, actors_.front().id(), Profiles::format);
    if (!FileIo::write_private_atomic(filename, ByteArray(encrypted.value()).toString()).has_value()) {
        return std::unexpected(false);
    }
    filename_ = filename;
    if (service_keys_.empty()) {
        return {};
    }
    std::vector<std::string> keys;
    for (const auto &actor : service_keys_) {
        keys.push_back(actor.toJson());
    }
    const auto json   = Json::serialize(keys);
    const auto sealed = Cryptography::symmetric_encrypt_password(Bytes(json.begin(), json.end()), password);
    if (!sealed.has_value()
        || !FileIo::write_private_atomic(filename + ServiceKeysSuffix, ByteArray(sealed.value()).toString())
                .has_value()) {
        return std::unexpected(false);
    }
    return {};
}

std::expected<SeedProfile, PrivateProfileReadError> SeedProfile::load(const std::string &file_name,
                                                                      const std::string &password) {
    const auto expected_actor = ActorId::create(file_name);
    if (!expected_actor.has_value() || password.empty()) {
        return std::unexpected(PrivateProfileReadError::File);
    }
    SeedProfile profile;
    profile.filename_ = fmt::format("{}/{}{}", Profiles::folder, file_name, Profiles::format);
    std::ifstream file(profile.filename_, std::ios::binary);
    if (!file) {
        return std::unexpected(PrivateProfileReadError::File);
    }
    std::array<char, 1024> buffer;
    file.read(buffer.data(), buffer.size());
    if (!file.eof()) {
        return std::unexpected(PrivateProfileReadError::File);
    }
    const std::string data(buffer.data(), static_cast<std::size_t>(file.gcount()));
    file.close();
    if (data.empty()) {
        return std::unexpected(PrivateProfileReadError::File);
    }
    const bool legacy    = !data.starts_with("ECP2");
    auto       encrypted = ByteArray(data).toBytes();
    if (legacy) {
        if (data.size() != 64) {
            return std::unexpected(PrivateProfileReadError::File);
        }
        const auto decoded = Utils::from_base64(data);
        if (!decoded.has_value()) {
            return std::unexpected(PrivateProfileReadError::File);
        }
        encrypted = ByteArray(decoded.value()).toBytes();
    }
    auto seed = Cryptography::symmetric_decrypt_password(encrypted, password, legacy);
    if (!seed.has_value() || seed.value().size() != profile.seed_.size()) {
        return std::unexpected(PrivateProfileReadError::Decrypt);
    }
    std::copy(seed.value().begin(), seed.value().end(), profile.seed_.begin());
    sodium_memzero(seed.value().data(), seed.value().size());
    profile.generate();
    if (profile.actors().front().id() != expected_actor.value()) {
        return std::unexpected(PrivateProfileReadError::Decrypt);
    }
    const auto sealed = FileIo::read_all(profile.filename_ + ServiceKeysSuffix);
    if (sealed.has_value()) {
        const auto json =
            Cryptography::symmetric_decrypt_password(ByteArray(sealed.value()).toBytes(), password, false);
        const auto keys = json.has_value()
                              ? Json::deserialize<std::vector<std::string>>(ByteArray(json.value()).toString())
                              : std::unexpected(std::string("wrong password"));
        if (!keys.has_value()) {
            eWarning("[Accounts] The service keys beside the seed cannot be read: {}", keys.error());
        } else {
            for (const auto &key : keys.value()) {
                if (const auto actor = Actor<KeyPrivate>::fromJson(key); !actor.empty()) {
                    profile.add_service_key(actor);
                }
            }
        }
    }
    // The old file opened, so the profile opens: a full disk only leaves it in the old format
    if (legacy && !profile.save(password).has_value()) {
        eWarning("[Accounts] The seed profile stays in its old format: the file cannot be written");
    }
    return profile;
}

void SeedProfile::generate() {
    for (int i = 0; i < 2; i++) {
        Actor<KeyPrivate> actor;
        actor.generate_from_seed(seed_, i, ActorType::User);
        actors_.push_back(actor);
    }

    Actor<KeyPrivate> chat;
    chat.generate_from_seed(seed_, std::string("chat"), ActorType::User);
    actors_.push_back(chat);
}

namespace {
    // Earlier builds left holes in the numbers of the wallets: the scan goes on past this many missing ones
    constexpr int WalletGap = 20;

    std::string service_label(int index) {
        return "service-" + std::to_string(index);
    }
} // namespace

std::vector<Actor<KeyPrivate>> SeedProfile::generate_other(ExtraChain::Core::ExtraChainNode *node) {
    std::vector<Actor<KeyPrivate>> found;
    const auto                     scan = [&](int first, const auto &derive) {
        for (int index = first, missing = 0; missing < WalletGap; ++index) {
            const auto actor = derive(index);
            if (!node->actor_index()->exists(actor.id())) {
                ++missing;
                continue;
            }
            missing = 0;
            if (std::ranges::find(actors_, actor.id(), &Actor<KeyPrivate>::id) == actors_.end()) {
                found.push_back(actor);
                actors_.push_back(actor);
            }
        }
    };
    scan(2, [&](int index) {
        Actor<KeyPrivate> actor;
        actor.generate_from_seed(seed_, index, ActorType::User);
        return actor;
    });
    scan(0, [&](int index) {
        Actor<KeyPrivate> actor;
        actor.generate_from_seed(seed_, service_label(index), ActorType::Service);
        return actor;
    });
    return found;
}

// The number of a wallet is its place among the wallets, not among all actors: counted with the chat actor, the
// first wallet took number 3, the second repeated it, and none was found again after a restart
Actor<KeyPrivate> SeedProfile::next_wallet() {
    for (int index = 2;; ++index) {
        Actor<KeyPrivate> actor;
        actor.generate_from_seed(seed_, index, ActorType::User);
        if (std::ranges::find(actors_, actor.id(), &Actor<KeyPrivate>::id) == actors_.end()) {
            actors_.push_back(actor);
            return actor;
        }
    }
}

Actor<KeyPrivate> SeedProfile::next_service() {
    for (int index = 0;; ++index) {
        Actor<KeyPrivate> actor;
        actor.generate_from_seed(seed_, service_label(index), ActorType::Service);
        if (std::ranges::find(actors_, actor.id(), &Actor<KeyPrivate>::id) == actors_.end()) {
            actors_.push_back(actor);
            return actor;
        }
    }
}

void SeedProfile::add_service_key(const Actor<KeyPrivate> &actor) {
    if (std::ranges::find(service_keys_, actor.id(), &Actor<KeyPrivate>::id) == service_keys_.end()) {
        service_keys_.push_back(actor);
    }
}
