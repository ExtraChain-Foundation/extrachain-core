#include "utils/hash.h"

#include <cstdio>
#include <vector>

#include <hash-library/sha3.h>

std::string Utils::finished_hash(const blake3_hasher &hasher) {
    std::uint8_t hash[BLAKE3_OUT_LEN];
    blake3_hasher_finalize(&hasher, hash, BLAKE3_OUT_LEN);
    constexpr char digits[] = "0123456789abcdef";
    std::string    text(BLAKE3_OUT_LEN * 2, '0');
    for (std::size_t index = 0; index < BLAKE3_OUT_LEN; ++index) {
        text[index * 2]     = digits[hash[index] >> 4];
        text[index * 2 + 1] = digits[hash[index] & 15];
    }
    return text;
}

std::string Utils::calculate_hash_bytes(const char *data, std::size_t size, HashAlgorithm hash_algorithm) {
    if (hash_algorithm == HashAlgorithm::Sha3_512) {
        SHA3 sha3(SHA3::Bits512);
        return sha3(data, size);
    }
    if (hash_algorithm != HashAlgorithm::Blake3) {
        return {};
    }

    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    blake3_hasher_update(&hasher, data, size);

    return finished_hash(hasher);
}

std::string Utils::calculate_hash(const std::string &data, HashAlgorithm hash_algorithm) {
    return calculate_hash_bytes(data.data(), data.size(), hash_algorithm);
}

std::expected<std::string, Utils::FileHashError> Utils::calculate_hash_file(const FsPath &path) {
    const auto exists = path.exists();
    if (!exists) {
        return std::unexpected(FileHashError::FileNotFound);
    }

    const auto has_read_permission = path.has_read_permission();
    if (!has_read_permission || !*has_read_permission) {
        return std::unexpected(FileHashError::AccessError);
    }

    FILE *file = std::fopen(path.native().string().c_str(), "rb");
    if (file == nullptr) {
        return std::unexpected(FileHashError::ReadError);
    }

    blake3_hasher hasher;
    blake3_hasher_init(&hasher);

    constexpr std::size_t BufferSize = 64 * 1024;
    std::vector<std::uint8_t> buffer(BufferSize);
    while (const std::size_t bytes_read = std::fread(buffer.data(), 1, buffer.size(), file)) {
        blake3_hasher_update(&hasher, buffer.data(), bytes_read);
    }

    if (std::ferror(file) != 0) {
        std::fclose(file);
        return std::unexpected(FileHashError::ReadError);
    }
    std::fclose(file);

    return finished_hash(hasher);
}
