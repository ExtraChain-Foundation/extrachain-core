#include "consensus/vrf.h"
#include "test_support.h"

#include <sodium.h>

using namespace ExtraChain::Consensus;

namespace {
    std::string from_hex(std::string_view hex) {
        std::string out(hex.size() / 2, '\0');
        std::size_t written = 0;
        TEST_REQUIRE(sodium_hex2bin(reinterpret_cast<unsigned char*>(out.data()),
                                    out.size(),
                                    hex.data(),
                                    hex.size(),
                                    nullptr,
                                    &written,
                                    nullptr)
                     == 0);
        TEST_REQUIRE_EQ(written, out.size());
        return out;
    }

    struct Example {
        std::string_view secret;
        std::string_view public_key;
        std::string_view alpha;
        std::string_view proof;
        std::string_view output;
    };

    // RFC 9381, appendix B.4: ECVRF-EDWARDS25519-SHA512-ELL2.
    constexpr Example Examples[] = {
        { "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
          "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
          "",
          "7d9c633ffeee27349264cf5c667579fc583b4bda63ab71d001f89c10003ab46f14adf9a3cd8b8412d9038531e865c341"
          "cafa73589b023d14311c331a9ad15ff2fb37831e00f0acaa6d73bc9997b06501",
          "9d574bf9b8302ec0fc1e21c3ec5368269527b87b462ce36dab2d14ccf80c53cccf6758f058c5b1c856b116388152bbe5"
          "09ee3b9ecfe63d93c3b4346c1fbc6c54" },
        { "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
          "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
          "72",
          "47b327393ff2dd81336f8a2ef10339112401253b3c714eeda879f12c509072ef055b48372bb82efbdce8e10c8cb9a2f9"
          "d60e93908f93df1623ad78a86a028d6bc064dbfc75a6a57379ef855dc6733801",
          "38561d6b77b71d30eb97a062168ae12b667ce5c28caccdf76bc88e093e4635987cd96814ce55b4689b3dd2947f80e59a"
          "ac7b7675f8083865b46c89b2ce9cc735" },
        { "c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
          "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
          "af82",
          "926e895d308f5e328e7aa159c06eddbe56d06846abf5d98c2512235eaa57fdce35b46edfc655bc828d44ad09d1150f31"
          "374e7ef73027e14760d42e77341fe05467bb286cc2c9d7fde29120a0b2320d04",
          "121b7f9b9aaaa29099fc04a94ba52784d44eac976dd1a3cca458733be5cd090a7b5fbd148444f17f8daf1fb55cb04b1a"
          "e85a626e30a54b4b0f8abf4a43314a58" },
    };
} // namespace

int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    // The Elligator 2 input of each example.
    constexpr std::string_view uniform[] = {
        "d620782a206d9de584b74e23ae5ee1db5ca5298b3fc527c4867f049dee6dd419b3674967bd614890f621c128d72269ae",
        "04ae20a9ad2a2330fb33318e376a2448bd77bb99e81d126f47952b156590444a9225b84128b66a2f15b41294fa2f2f6d",
        "be0aed556e36cdfddf8f1eeddbb7356a24fad64cf95a922a098038f215588b216beabbfe6acf20256188e883292b7a3a",
    };
    for (std::size_t index = 0; index < std::size(Examples); ++index)
        TEST_REQUIRE(Vrf::encode_to_curve_bytes(from_hex(Examples[index].public_key) + from_hex(Examples[index].alpha))
                     == from_hex(uniform[index]));
    for (const auto& example : Examples) {
        const auto key = Vrf::key_from_seed(from_hex(example.secret));
        TEST_REQUIRE(key.has_value());
        TEST_REQUIRE(key.value().public_key == from_hex(example.public_key));
        const auto alpha = from_hex(example.alpha);
        const auto proof = Vrf::prove(key.value(), alpha);
        TEST_REQUIRE(proof.has_value());
        TEST_REQUIRE(proof.value() == from_hex(example.proof));
        const auto output = Vrf::verify(key.value().public_key, alpha, proof.value());
        TEST_REQUIRE(output.has_value());
        TEST_REQUIRE(output.value() == from_hex(example.output));
        TEST_REQUIRE(Vrf::proof_to_hash(proof.value()).value() == output.value());

        // Each changed byte of the proof, a changed input and another key fail.
        for (std::size_t index = 0; index < Vrf::ProofBytes; ++index) {
            auto changed = proof.value();
            changed[index] ^= 0x01;
            TEST_REQUIRE(!Vrf::verify(key.value().public_key, alpha, changed).has_value());
        }
        TEST_REQUIRE(!Vrf::verify(key.value().public_key, alpha + "x", proof.value()).has_value());
        const auto other = Vrf::generate_key();
        TEST_REQUIRE(!Vrf::verify(other.public_key, alpha, proof.value()).has_value());
        TEST_REQUIRE(!Vrf::verify(key.value().public_key, alpha, proof.value().substr(1)).has_value());
    }

    // A key of small order or outside the curve is refused, also with a proof that it could make.
    const std::string identity = from_hex("0100000000000000000000000000000000000000000000000000000000000000");
    const auto        key      = Vrf::generate_key();
    const auto        proof    = Vrf::prove(key, "input");
    TEST_REQUIRE(proof.has_value());
    TEST_REQUIRE(Vrf::verify(key.public_key, "input", proof.value()).has_value());
    TEST_REQUIRE(!Vrf::verify(identity, "input", proof.value()).has_value());
    TEST_REQUIRE(!Vrf::verify(std::string(32, '\xff'), "input", proof.value()).has_value());

    // A proof with s + q has the same value modulo q and must not be a second valid encoding.
    auto non_canonical = proof.value();
    {
        const std::string q     = from_hex("edd3f55c1a631258d69cf7a2def9de1400000000000000000000000000000010");
        unsigned          carry = 0;
        for (std::size_t index = 0; index < 32; ++index) {
            const unsigned sum = static_cast<unsigned char>(non_canonical[48 + index])
                                 + static_cast<unsigned char>(q[index]) + carry;
            non_canonical[48 + index] = static_cast<char>(sum & 0xff);
            carry                     = sum >> 8;
        }
        if (carry == 0)
            TEST_REQUIRE(!Vrf::verify(key.public_key, "input", non_canonical).has_value());
    }
    return 0;
}
