// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <memoria/core/tools/sha256.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>

using memoria::Sha256;

namespace {

std::string to_hex(const Sha256::Digest& digest)
{
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out;
    for (auto byte : digest) {
        out += digits[byte >> 4];
        out += digits[byte & 0xF];
    }
    return out;
}

}

// Test vectors from FIPS 180-4 examples and NIST CAVP.
TEST_CASE("SHA-256 matches the standard test vectors", "[sha256]")
{
    CHECK(to_hex(Sha256::hash("")) ==
          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    CHECK(to_hex(Sha256::hash("abc")) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    CHECK(to_hex(Sha256::hash("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    CHECK(to_hex(Sha256::hash(std::string(1'000'000, 'a'))) ==
          "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST_CASE("SHA-256 does not depend on how the input is split", "[sha256]")
{
    std::string text;
    for (int i = 0; i < 1000; i++) {
        text += static_cast<char>(i * 37 + 11);
    }

    const auto expected = Sha256::hash(text);

    for (std::size_t chunk : {1uz, 3uz, 55uz, 56uz, 63uz, 64uz, 65uz, 127uz, 999uz}) {
        Sha256 hasher;
        std::string_view rest = text;
        while (!rest.empty()) {
            auto n = std::min(chunk, rest.size());
            hasher.update(rest.substr(0, n));
            rest.remove_prefix(n);
        }
        INFO("chunk size " << chunk);
        CHECK(hasher.finish() == expected);
    }
}

TEST_CASE("SHA-256 pads messages around the block boundary", "[sha256]")
{
    // 55 bytes fit the length into the last block; 56..64 need an extra block.
    CHECK(to_hex(Sha256::hash(std::string(55, 'a'))) ==
          "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318");
    CHECK(to_hex(Sha256::hash(std::string(56, 'a'))) ==
          "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a");
    CHECK(to_hex(Sha256::hash(std::string(64, 'a'))) ==
          "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb");
}

TEST_CASE("SHA-256 is usable in constant expressions", "[sha256]")
{
    constexpr auto digest = Sha256::hash("abc");
    STATIC_REQUIRE(digest[0] == 0xba);
    STATIC_REQUIRE(digest[31] == 0xad);
}
