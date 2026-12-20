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

#include <memoria/core/tools/sha2.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace memoria;

namespace {

template <std::size_t N>
std::string to_hex(const std::array<std::uint8_t, N>& digest)
{
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out;
    for (auto byte: digest) {
        out += digits[byte >> 4];
        out += digits[byte & 0xF];
    }
    return out;
}

struct Vector {
    std::string message;
    const char* sha224;
    const char* sha384;
    const char* sha512;
};

}

// FIPS 180-4's examples and messages about the blocks' padding boundaries
// (55, 56, 63, 64 bytes: SHA-224's; 111, 112, 127, 128, 129: SHA-384's and
// SHA-512's); the digests are Python's hashlib's.
TEST_CASE("SHA-224, SHA-384, SHA-512 match the standard's vectors", "[sha2]")
{
    const std::vector<Vector> vectors = {
    {std::string(""), "d14a028c2a3a2bc9476102bb288234c415a2b01f828ea62ac5b3e42f", "38b060a751ac96384cd9327eb1b1e36a21fdb71114be07434c0cc7bf63f6e1da274edebfe76f65fbd51ad2f14898b95b", "cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927da3e"},
    {std::string("abc"), "23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7", "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7", "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"},
    {std::string("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"), "75388b16512776cc5dba5da1fd890150b0c6455cb4f58b1952522525", "3391fdddfc8dc7393707a65b1b4709397cf8b1d162af05abfe8f450de5f36bc6b0455a8520bc4e6f5fe95b1fe3c8452b", "204a8fc6dda82f0a0ced7beb8e08a41657c16ef468b228a8279be331a703c33596fd15c13b1b07f9aa1d3bea57789ca031ad85c7a71dd70354ec631238ca3445"},
    {std::string("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"), "c97ca9a559850ce97a04a96def6d99a9e0e0e2ab14e6b8df265fc0b3", "09330c33f71147e83d192fc782cd1b4753111b173b3b05d22fa08086e3b0f712fcc7c71a557e2db966c3e9fa91746039", "8e959b75dae313da8cf4f72814fc143f8f7779c6eb9f7fa17299aeadb6889018501d289e4900f7e4331b99dec4b5433ac7d329eeb6dd26545e96e55b874be909"},
    {std::string(55, 'a'), "fb0bd626a70c28541dfa781bb5cc4d7d7f56622a58f01a0b1ddd646f", "5d91ac7e74e62b5c728904b40f10784d66b7af9cb6302123e48c92f0432ceb8d2a92c02de77dcb29ed75c4b42bde46f4", "b0220c772cbf6c1822e2cb38a437d0e1d58772417a4bbb21c961364f8b6143e05aa6316dca8d1d7b19e16448419076395f6086cb55101fbd6d5497b148e1745f"},
    {std::string(56, 'a'), "d40854fc9caf172067136f2e29e1380b14626bf6f0dd06779f820dcd", "8a8d9649ea04e993a6ca7135af7e3392cc5fca84f8531cac7aa3feed4eb98f55dcbe0f3284b61c6f35f98b02cc644b4c", "962b64aae357d2a4fee3ded8b539bdc9d325081822b0bfc55583133aab44f18bafe11d72a7ae16c79ce2ba620ae2242d5144809161945f1367f41b3972e26e04"},
    {std::string(63, 'a'), "1d4e051f4d6fed2a63fd2421e65834cec00d64456553de3496ae8b1d", "7e7f097e95b52bb8f53383450ecaf9868187c130981730c03b6d573adfc0b991e365244e5b4bfa082bfb43c517d37120", "c1b0f5c6d3b03dfe4a2602e67242f54e344090b66e01100a469b129f583f016c7e27dddeaa438393dcc7ec54b0b57c9ba7af007f9b56db5f6fb677d972a31362"},
    {std::string(64, 'a'), "a88cd5cde6d6fe9136a4e58b49167461ea95d388ca2bdb7afdc3cbf4", "2e404b9339da795776e510d96930b3be2904c500395b8cb7413334b82d4dec413b4b8113045a05bbbcff846f027423f6", "01d35c10c6c38c2dcf48f7eebb3235fb5ad74a65ec4cd016e2354c637a8fb49b695ef3c1d6f7ae4cd74d78cc9c9bcac9d4f23a73019998a7f73038a5c9b2dbde"},
    {std::string(111, 'a'), "4aeec1a49b2c1bc663abf2809b36faaa64359523d4f26d02dbc2cba3", "3c37955051cb5c3026f94d551d5b5e2ac38d572ae4e07172085fed81f8466b8f90dc23a8ffcdea0b8d8e58e8fdacc80a", "fa9121c7b32b9e01733d034cfc78cbf67f926c7ed83e82200ef86818196921760b4beff48404df811b953828274461673c68d04e297b0eb7b2b4d60fc6b566a2"},
    {std::string(112, 'a'), "0336b66821946e7f1052102e3b9c29f3039efe9b261746370305f894", "187d4e07cb306103c69967bf544d0dfbe9042577599c73c330abc0cb64c61236d5ed565ee19119d8c31779a38f791fcd", "c01d080efd492776a1c43bd23dd99d0a2e626d481e16782e75d54c2503b5dc32bd05f0f1ba33e568b88fd2d970929b719ecbb152f58f130a407c8830604b70ca"},
    {std::string(127, 'a'), "0822db3f33424aead078f71ed05f30edc077a3c254b7c79c89a7a4a1", "9bd06b1763c2cf7aef40e795dc65bc96d59c41b537f3ad72ebdefd485476b5717c1aeb37c327fe9c1831b12b9efd08ae", "828613968b501dc00a97e08c73b118aa8876c26b8aac93df128502ab360f91bab50a51e088769a5c1eff4782ace147dce3642554199876374291f5d921629502"},
    {std::string(128, 'a'), "39873a2441c56608137850f4c54dde157710b9a2b83c8bdc756dd643", "edb12730a366098b3b2beac75a3bef1b0969b15c48e2163c23d96994f8d1bef760c7e27f3c464d3829f56c0d53808b0b", "b73d1929aa615934e61a871596b3f3b33359f42b8175602e89f7e06e5f658a243667807ed300314b95cacdd579f3e33abdfbe351909519a846d465c59582f321"},
    {std::string(129, 'a'), "321318841bcc3d0da8185fdd8643f3e4ac629d18f298fc141324074f", "39b6f5a7b0e781dbc419f72e49b30eaac10f2c98c4403bc610da31067fd1b48f324138c8615d2b496d08d73d5e865326", "4f681e0bd53cda4b5a2041cc8a06f2eabde44fb16c951fbd5b87702f07aeab611565b19c47fde30587177ebb852e3971bbd8d3fd30da18d71037dfbd98420429"},
    {std::string(1000000, 'a'), "20794655980c91d8bbb4c1ea97618a4bf03f42581948b2ee4ee7ad67", "9d0e1809716474cb086e834e310a4a1ced149e9c00f248527972cec5704c2a5b07b8b3dc38ecc4ebae97ddd87f3d8985", "e718483d0ce769644e2e42c7bc15b4638e1f98b13b2044285632a803afa973ebde0ff244877ea60a4cb0432ce577c31beb009c5c2c49aa2e4eadb217ad8cc09b"},
    };
    for (const auto& v: vectors) {
        INFO(v.message.size() << " bytes");
        CHECK(to_hex(Sha224::hash(v.message)) == v.sha224);
        CHECK(to_hex(Sha384::hash(v.message)) == v.sha384);
        CHECK(to_hex(Sha512::hash(v.message)) == v.sha512);
    }
}

TEST_CASE("SHA-2's digests do not depend on how the message is split", "[sha2]")
{
    // The law of update(): any split of a message is its digest.
    std::mt19937_64 g(180);
    for (int round = 0; round < 200; round++) {
        std::vector<std::uint8_t> m(g() % 700);
        for (auto& b: m) b = std::uint8_t(g());
        Sha224 a;
        Sha384 b;
        Sha512 c;
        for (std::size_t at = 0; at < m.size();) {
            const std::size_t n = std::min<std::size_t>(m.size() - at, g() % 200);
            const std::span<const std::uint8_t> part(m.data() + at, n);
            a.update(part);
            b.update(part);
            c.update(part);
            at += n;
        }
        CHECK(a.finish() == Sha224::hash(std::span<const std::uint8_t>(m)));
        CHECK(b.finish() == Sha384::hash(std::span<const std::uint8_t>(m)));
        CHECK(c.finish() == Sha512::hash(std::span<const std::uint8_t>(m)));
    }
}

// Usable in constant expressions, as Sha256.
static_assert(Sha224::hash("abc")[0] == 0x23 && Sha384::hash("abc")[0] == 0xcb && Sha512::hash("abc")[0] == 0xdd);
