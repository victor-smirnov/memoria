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

// The message header on the wire: little-endian, the layout documented on
// MessageHeader (common.hpp), checked against known bytes both ways.

#include "hrpc_tests_common.hpp"

#include <array>
#include <cstring>
#include <vector>

using namespace memoria;
using namespace memoria::hrpc;

namespace {

using Bytes = std::vector<uint8_t>;

template <size_t N>
Bytes encode(uint32_t optionals, const std::function<void(MessageHeader&)>& fill)
{
    alignas(MessageHeader) std::array<uint8_t, N> buf{};
    MessageHeader* header = new (buf.data()) MessageHeader(optionals);
    fill(*header);
    return Bytes(buf.begin(), buf.begin() + header->header_size());
}

}


TEST_CASE( "A credit header encodes to known little-endian bytes" ) {
    uint32_t optionals = HeaderOptF::SHARD_ID | HeaderOptF::CREDIT;
    Bytes bytes = encode<64>(optionals, [](MessageHeader& h) {
        h.set_message_size(32);
        h.set_message_type(MessageType::CONTEXT_CHANNEL_CREDIT);
        h.set_channel_code(0x1234);
        h.set_call_id(0x0102030405060708ull);
        h.set_opt_shard_id(0x1122334455667788ull);
        h.set_opt_credit(0xA1B2C3D4E5F60718ull);
    });

    const Bytes expected{
        0x20, 0x00, 0x00, 0x00,                         // size 32
        0x0B, 0x34, 0x12, 0x0C,                         // type 11, channel 0x1234, optionals 0xC
        0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, // call ID
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, // shard ID
        0x18, 0x07, 0xF6, 0xE5, 0xD4, 0xC3, 0xB2, 0xA1, // credit
    };
    CHECK(bytes == expected);

    alignas(MessageHeader) uint8_t buf[64]{};
    std::memcpy(buf, expected.data(), expected.size());
    auto* header = reinterpret_cast<const MessageHeader*>(buf);
    CHECK(header->message_size() == 32);
    CHECK(header->message_type() == MessageType::CONTEXT_CHANNEL_CREDIT);
    CHECK(header->message_type_code() == 11);
    CHECK(header->channel_code() == 0x1234);
    CHECK(header->call_id() == 0x0102030405060708ull);
    CHECK(header->optionals() == 0xC);
    CHECK(header->header_size() == 32);
    CHECK_FALSE(header->has_session_id());
    CHECK_FALSE(header->has_endpoint_id());
    CHECK(header->shard_id() == 0x1122334455667788ull);
    CHECK(header->credit() == 0xA1B2C3D4E5F60718ull);
}


TEST_CASE( "A call header with session and endpoint IDs encodes to known bytes" ) {
    const UID256 session{0x0011223344556677ull, 0x8899AABBCCDDEEFFull, 1ull, 2ull};
    const UID256 endpoint{3ull, 4ull, 0xFEDCBA9876543210ull, 5ull};

    uint32_t optionals = HeaderOptF::SESSION_ID | HeaderOptF::ENDPOINT_ID;
    Bytes bytes = encode<128>(optionals, [&](MessageHeader& h) {
        h.set_message_size(0x00010203);
        h.set_message_type(MessageType::CALL);
        h.set_call_id(6);
        h.set_opt_session_id(session);
        h.set_opt_endpoint_id(endpoint);
    });

    REQUIRE(bytes.size() == 16 + 32 + 32);

    const Bytes basic{
        0x03, 0x02, 0x01, 0x00,                         // size 0x10203
        0x02, 0x00, 0x00, 0x03,                         // type 2 (CALL), channel 0, optionals 0x3
        0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // call ID 6
    };
    CHECK(Bytes(bytes.begin(), bytes.begin() + 16) == basic);

    const Bytes session_bytes{
        0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0x00,
        0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA, 0x99, 0x88,
        0x01, 0, 0, 0, 0, 0, 0, 0,
        0x02, 0, 0, 0, 0, 0, 0, 0,
    };
    CHECK(Bytes(bytes.begin() + 16, bytes.begin() + 48) == session_bytes);

    const Bytes endpoint_bytes{
        0x03, 0, 0, 0, 0, 0, 0, 0,
        0x04, 0, 0, 0, 0, 0, 0, 0,
        0x10, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0xFE,
        0x05, 0, 0, 0, 0, 0, 0, 0,
    };
    CHECK(Bytes(bytes.begin() + 48, bytes.begin() + 80) == endpoint_bytes);

    alignas(MessageHeader) uint8_t buf[128]{};
    std::memcpy(buf, bytes.data(), bytes.size());
    auto* header = reinterpret_cast<const MessageHeader*>(buf);
    CHECK(header->message_type() == MessageType::CALL);
    CHECK(header->call_id() == 6);
    CHECK(header->session_id() == session);
    CHECK(header->endpoint_id() == endpoint);
    CHECK_FALSE(header->has_credit());
}


TEST_CASE( "The message types keep their wire codes" ) {
    CHECK(static_cast<int>(MessageType::SESSION_START) == 0);
    CHECK(static_cast<int>(MessageType::CALL) == 2);
    CHECK(static_cast<int>(MessageType::RETURN) == 3);
    CHECK(static_cast<int>(MessageType::CALL_CHANNEL_CREDIT) == 10);
    CHECK(static_cast<int>(MessageType::CONTEXT_CHANNEL_CREDIT) == 11);
    CHECK(static_cast<int>(MessageType::CANCEL_CALL) == 12);
    CHECK(static_cast<int>(MessageType::SESSION_DRAIN) == 13);
    CHECK(MESSAGE_TYPES == 14);
    CHECK(PROTOCOL_VERSION.value() == 2);
    // SESSION_DRAIN is announced, not implied by the version.
    CHECK(SESSION_FEATURES == 1);
    CHECK(static_cast<uint64_t>(HrpcErrors::REFUSED) == 2);
    CHECK(static_cast<uint64_t>(HrpcErrors::LIMIT) == 3);
}


TEST_CASE( "A session drain is a header with the limit in the call ID field" ) {
    // u32 size 16, u32 bits type 13, u64 limit 9
    const uint8_t bytes[16] = {16, 0, 0, 0, 13, 0, 0, 0, 9, 0, 0, 0, 0, 0, 0, 0};
    alignas(MessageHeader) uint8_t buf[16]{};
    std::memcpy(buf, bytes, sizeof(bytes));
    auto* header = reinterpret_cast<const MessageHeader*>(buf);
    CHECK(header->message_type() == MessageType::SESSION_DRAIN);
    CHECK(header->message_size() == 16);
    CHECK(header->header_size() == 16);
    CHECK(header->call_id() == 9);
}
