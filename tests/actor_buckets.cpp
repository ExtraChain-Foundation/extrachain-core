#include "chain/actor_filter.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace {
    std::uint64_t fnv(const std::string& text) {
        std::uint64_t hash = 14695981039346656037ULL;
        for (const char character : text)
            hash = (hash ^ static_cast<std::uint64_t>(character)) * 1099511628211ULL;
        return hash;
    }

    // What every released node sends: for each bucket the hash of its sorted ids in hex, one after another
    std::vector<std::uint8_t> reference_request(const std::set<std::string>& ids) {
        std::array<std::string, 256> texts;
        for (const auto& id : ids)
            texts[fnv(id) % 256] += id;
        std::array<std::uint64_t, 256> hashes {};
        for (std::size_t index = 0; index < texts.size(); ++index)
            if (!texts[index].empty())
                hashes[index] = fnv(texts[index]);
        std::vector<std::uint8_t> bytes(sizeof(hashes));
        std::memcpy(bytes.data(), hashes.data(), bytes.size());
        return bytes;
    }

    std::vector<ActorId> actor_ids(const std::set<std::string>& ids) {
        std::vector<ActorId> result;
        for (const auto& id : ids)
            result.push_back(ActorId(id));
        return result;
    }
} // namespace

// The compact list of the accounts sends the same bytes as the set of ids it replaces, however the ids came
int main() {
    std::set<std::string> all { std::string(40, '0'), std::string(40, 'f'), "9" + std::string(39, 'a') };
    while (all.size() < 5000)
        all.insert(Utils::generate_random_hex(40));
    for (const auto& id : all)
        TEST_REQUIRE_EQ(id.size(), 40);

    ActorSynchronizer empty;
    TEST_REQUIRE(empty.create_sync_request() == reference_request({}));

    ActorSynchronizer whole;
    whole.set_actors(actor_ids(all));
    TEST_REQUIRE(whole.create_sync_request() == reference_request(all));

    // By one, in batches, repeated in a batch and between batches, with the hashes asked on the way
    ActorSynchronizer     parts;
    std::set<std::string> known;
    std::vector<ActorId>  batch;
    std::size_t           count = 0;
    const auto            mixed = [&] {
        std::vector<std::string> ids(all.begin(), all.end());
        std::sort(ids.begin(), ids.end(), [](const std::string& left, const std::string& right) {
            return fnv(left) < fnv(right);
        });
        return ids;
    }();
    for (const auto& id : mixed) {
        known.insert(id);
        if (count < 100) {
            parts.apply_received_ids({ ActorId(id) });
        } else {
            batch.push_back(ActorId(id));
            batch.push_back(ActorId(mixed[count / 2]));
            batch.push_back(ActorId(id));
        }
        ++count;
        if (batch.size() >= 900 || count == mixed.size()) {
            parts.apply_received_ids(batch);
            batch.clear();
            TEST_REQUIRE(parts.create_sync_request() == reference_request(known));
        }
    }
    parts.apply_received_ids(actor_ids(all));
    TEST_REQUIRE(parts.create_sync_request() == reference_request(all));

    // A peer that lacks some ids gets the buckets that hold them, in id order and each id once
    std::set<std::string> fewer = all;
    const std::string     lost  = mixed[1234];
    fewer.erase(lost);
    std::vector<ActorId> expected;
    for (const auto& id : all)
        if (fnv(id) % 256 == fnv(lost) % 256)
            expected.push_back(ActorId(id));
    TEST_REQUIRE(expected.size() > 1);
    TEST_REQUIRE(whole.process_sync_request(reference_request(fewer)) == expected);
    TEST_REQUIRE(whole.process_sync_request(reference_request(all)).empty());
    TEST_REQUIRE(whole.process_sync_request(reference_request({})) == actor_ids(all));
}
