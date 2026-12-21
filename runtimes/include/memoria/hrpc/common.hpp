
// Copyright 2023 Victor Smirnov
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

#pragma once

#include <memoria/core/strings/u8_string.hpp>
#include <memoria/core/tools/bitmap.hpp>
#include <memoria/core/tools/uid_256.hpp>

#include <memoria/core/memory/memory.hpp>
#include <memoria/core/error.hpp>

#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <type_traits>

namespace memoria::hrpc {

using EndpointID    = UID256;
using CallID        = uint64_t;
using SessionID     = UID256;
using ShardID       = uint64_t;
using ChannelCode   = uint16_t;

namespace st {

class Context;
class EndpointRepoitory;
class Call;
class Session;
class Client;
class Server;

}


class ProtocolVersion {
    uint32_t value_;
public:
    constexpr ProtocolVersion(): value_() {}
    constexpr ProtocolVersion(uint32_t value): value_(value) {}

    constexpr uint32_t value() const {
        return value_;
    }

    constexpr bool operator<(const ProtocolVersion& other) const noexcept {
        return value_ < other.value_;
    }

    constexpr bool operator==(const ProtocolVersion& other) const noexcept {
        return value_ == other.value_;
    }

    constexpr bool operator!=(const ProtocolVersion& other) const noexcept {
        return value_ != other.value_;
    }
};

// Version 2: a channel's flow-control grant is a credit that carries the
// bytes the receiver has consumed (CALL_CHANNEL_CREDIT,
// CONTEXT_CHANNEL_CREDIT), and the header is little-endian on the wire.
// Version 1 sent a buffer reset without a count. The two do not
// interoperate: a peer with another version is refused at the session start
// with ErrorCode::UNSUPPORTED.
constexpr ProtocolVersion PROTOCOL_VERSION = ProtocolVersion(2);

enum class SessionSide: uint8_t {
    CLIENT, SERVER
};

// Which end of a call a channel belongs to on this side: CALL for a channel
// of a call this side made, CONTEXT for a channel of a context that serves
// the peer's call. A call's input channel is its peer context's output
// channel, and the other way round.
enum class ChannelSide: uint8_t {
    CALL, CONTEXT
};


enum class MessageType: uint8_t {
    SESSION_START,
    SESSION_CLOSE,
    CALL,
    RETURN,
    CALL_CHANNEL_MESSAGE,
    CONTEXT_CHANNEL_MESSAGE,
    CALL_CLOSE_INPUT_CHANNEL,
    CONTEXT_CLOSE_INPUT_CHANNEL,
    CALL_CLOSE_OUTPUT_CHANNEL,
    CONTEXT_CLOSE_OUTPUT_CHANNEL,
    // The receiver of a call's output channel (CALL_) or of a context's
    // output channel (CONTEXT_) grants credit: a message of only a header
    // whose CREDIT field is the total of framed bytes (message_size()) the
    // receiver has taken out of the channel so far. Codes 10 and 11 were
    // BUFFER_RESET in protocol version 1.
    CALL_CHANNEL_CREDIT,
    CONTEXT_CHANNEL_CREDIT,
    CANCEL_CALL,
    // The sender serves no new calls (docs/hrpc-quic.md, "Graceful end"): a
    // message of only a header whose call ID field is the limit L. The
    // receiver's calls with IDs below L are served; those at L or above are
    // refused (ErrorCode::REFUSED at the caller) and may be retried
    // elsewhere. Sent only to a peer whose SESSION_START announced
    // SessionFeatures::SESSION_DRAIN, so protocol version 2 peers without it
    // never see the type.
    SESSION_DRAIN
};

// The number of message types: a received type at or above it is malformed.
constexpr uint32_t MESSAGE_TYPES = static_cast<uint32_t>(MessageType::SESSION_DRAIN) + 1;

// What a side understands beyond protocol version 2, announced in its
// SESSION_START (ConnectionMetadata::features()). A peer that does not
// announce a feature is never sent what it adds.
enum class SessionFeatures: uint64_t {
    NONE = 0,
    SESSION_DRAIN = 1,
};

// The features this side announces.
constexpr uint64_t SESSION_FEATURES = static_cast<uint64_t>(SessionFeatures::SESSION_DRAIN);

// The largest message a transport accepts from the peer, header included. A
// frame that declares more is malformed (ErrorCode::PARSE_ERROR). A transport
// also has a configured limit below it (ProtocolConfig::max_message_bytes(),
// 64 MiB by default), and allocates a message's buffer as its bytes arrive,
// not from the size field alone.
constexpr uint32_t MESSAGE_SIZE_LIMIT = 256u * 1024u * 1024u;


// The wire is little-endian (docs/hrpc-quic.md, "Decisions", 2): every
// multi-byte field of a message header is stored in little-endian order and
// read and written through these functions. On a little-endian host they are
// plain loads and stores.
namespace wire {

static_assert(std::endian::native == std::endian::little || std::endian::native == std::endian::big,
    "HRPC: a mixed-endian host is not supported");

template <typename T>
constexpr T to_le(T value) noexcept
{
    static_assert(std::is_integral_v<T> && std::is_unsigned_v<T>);
    if constexpr (std::endian::native == std::endian::little) {
        return value;
    }
    else {
        return std::byteswap(value);
    }
}

template <typename T>
constexpr T from_le(T value) noexcept {
    return to_le(value);
}

template <typename T>
inline T load_le(const uint8_t* addr) noexcept
{
    T value;
    std::memcpy(&value, addr, sizeof(T));
    return from_le(value);
}

template <typename T>
inline void store_le(uint8_t* addr, T value) noexcept
{
    value = to_le(value);
    std::memcpy(addr, &value, sizeof(T));
}

// A 256-bit ID is four 64-bit atoms, atom 0 first, each little-endian.
static_assert(sizeof(UID256) == 4 * sizeof(uint64_t));

inline UID256 load_uid256(const uint8_t* addr) noexcept
{
    UID256 id;
    for (size_t c = 0; c < UID256::NUM_ATOMS; c++) {
        id.atoms()[c] = load_le<uint64_t>(addr + c * sizeof(uint64_t));
    }
    return id;
}

inline void store_uid256(uint8_t* addr, const UID256& id) noexcept
{
    for (size_t c = 0; c < UID256::NUM_ATOMS; c++) {
        store_le<uint64_t>(addr + c * sizeof(uint64_t), id.atom(c));
    }
}

template <typename T>
inline T load(const uint8_t* addr) noexcept
{
    if constexpr (std::is_same_v<T, UID256>) {
        return load_uid256(addr);
    }
    else {
        return load_le<T>(addr);
    }
}

template <typename T>
inline void store(uint8_t* addr, const T& value) noexcept
{
    if constexpr (std::is_same_v<T, UID256>) {
        store_uid256(addr, value);
    }
    else {
        store_le<T>(addr, value);
    }
}

}


namespace detail {

constexpr size_t OPT_FIELDS = 4;

static constexpr uint64_t compute_optf_sizes()
{
    constexpr size_t sizes[OPT_FIELDS]{sizeof(SessionID), sizeof(EndpointID), sizeof(ShardID), sizeof(uint64_t)};

    uint64_t storage = 0;
    for (size_t mask = 0; mask < 1 << OPT_FIELDS; mask++)
    {
        uint64_t size = 0;
        for(size_t idx = 0; idx < OPT_FIELDS; idx++)
        {
            auto bit = (mask >> idx) & 0x1;
            size += sizes[idx] * bit;
        }

        storage |= (size / 8) << (mask * 4);
    }

    return storage;
}

constexpr uint64_t OPTF_SIZES  = compute_optf_sizes();


// An optional header field: present when its bit is set in the header's
// optional-field bits, stored after the basic header in the order of the
// bits, little-endian.
template <typename T> class OptField {
    const size_t field_num_;

public:
    constexpr OptField(size_t field_num):
        field_num_(field_num)
    {}

    template <typename MessageHeader>
    T get(const MessageHeader* host, uint64_t bits) const
    {
        if (bits & (1ull << field_num_))
        {
            const uint8_t* addr = reinterpret_cast<const uint8_t*>(host) + sizeof(MessageHeader);
            return wire::load<T>(addr + offset(field_num_, bits));
        }
        else {
            // The session checks a received header's fields before it reads
            // them (HRPCSessionBase::validate_header()): a read of a missing
            // field is a programming error.
            panic("HRPC: reading the missing optional field {} of a message header", field_num_);
        }
    }

    bool is_present(uint64_t bits) const {
        return bits & (1ull << field_num_);
    }

    template <typename MessageHeader>
    void set(MessageHeader* host, uint64_t bits, const T& value) const
    {
        if (bits & (1ull << field_num_))
        {
            uint8_t* addr = reinterpret_cast<uint8_t*>(host) + sizeof(MessageHeader);
            wire::store<T>(addr + offset(field_num_, bits), value);
        }
    }

    // The offset of field `idx` after the basic header, given the bits.
    static constexpr size_t offset(size_t idx, uint64_t bits)
    {
        uint64_t mask = (1ull << idx) - 1;
        return value(OPTF_SIZES, bits & mask) * 8;
    }

private:
    static constexpr size_t value(uint64_t vals, uint64_t bits) {
        return (vals >> (bits * 4)) & 0xF;
    }
};

}

enum class HeaderOptF: uint32_t {
    NONE = 0, SESSION_ID = 1, ENDPOINT_ID = 2, SHARD_ID = 4, CREDIT = 8
};

inline uint32_t operator|(HeaderOptF l, HeaderOptF r) {
    return (uint32_t)l | (uint32_t)r;
}

inline uint32_t operator|(uint32_t l, HeaderOptF r) {
    return l | (uint32_t)r;
}

inline uint32_t operator|(HeaderOptF l, uint32_t r) {
    return (uint32_t)l | r;
}


// The header of every HRPC message: 16 bytes, then the optional fields its
// bits name (session ID, endpoint ID, shard ID, credit, in that order), then
// the message's Writ document if it has one. On the wire, little-endian:
//
//   offset 0, u32: the message size, header and document included
//   offset 4, u32: bits 0-5 the message type, 6 durability, 7 ordering,
//                  8-23 the channel code, 24-27 the optional fields,
//                  28-31 extra data (zero)
//   offset 8, u64: the call ID (in SESSION_START, the protocol version)
//
// A session ID and an endpoint ID are 32 bytes each (four u64, atom 0
// first), a shard ID and a credit 8 bytes each. The object holds the wire
// bytes; the accessors convert.
class alignas(8) MessageHeader {

    static constexpr BitField MESSAGE_TYPE = BitField(0, 6);
    static constexpr BitField DURABILITY   = BitField(6, 1);
    static constexpr BitField ORDERING     = BitField(7, 1);
    static constexpr BitField CHANNEL_CODE = BitField(8, 16);
    static constexpr BitField OPTIONALS    = BitField(24, 4);
    static constexpr BitField EXTRA_DATA   = BitField(28, 4);


    static constexpr uint64_t OPTF_SIZES  = detail::OPTF_SIZES;

    using BitFieldsT = uint32_t;

    static constexpr detail::OptField<SessionID>  SESSION_ID  = detail::OptField<SessionID>(0);
    static constexpr detail::OptField<EndpointID> ENDPOINT_ID = detail::OptField<EndpointID>(1);
    static constexpr detail::OptField<ShardID>    SHARD_ID    = detail::OptField<ShardID>(2);
    static constexpr detail::OptField<uint64_t>   CREDIT      = detail::OptField<uint64_t>(3);

    // In wire order; read through the accessors.
    uint32_t message_size_le_;
    BitFieldsT bits_le_;
    uint64_t call_id_le_;

    BitFieldsT bits() const {
        return wire::from_le(bits_le_);
    }

    void update_bits(BitField field, uint32_t value)
    {
        BitFieldsT bits = this->bits();
        field.set(bits, value);
        bits_le_ = wire::to_le(bits);
    }

public:
    MessageHeader():
        message_size_le_(),
        bits_le_(),
        call_id_le_()
    {}

    MessageHeader(uint32_t opt_fields):
        message_size_le_(),
        bits_le_(),
        call_id_le_()
    {
        update_bits(OPTIONALS, opt_fields);
    }

    uint32_t message_size() const {return wire::from_le(message_size_le_);}
    MessageType message_type() const {return (MessageType) MESSAGE_TYPE.get(bits());}
    ChannelCode channel_code() const {return CHANNEL_CODE.get(bits());}
    CallID call_id() const {return wire::from_le(call_id_le_);}

    SessionID session_id() const {
        return SESSION_ID.get(this, optionals());
    }

    EndpointID endpoint_id() const {
        return ENDPOINT_ID.get(this, optionals());
    }

    ShardID shard_id() const {
        return SHARD_ID.get(this, optionals());
    }

    // A credit message's total of consumed bytes.
    uint64_t credit() const {
        return CREDIT.get(this, optionals());
    }

    bool has_session_id() const {
        return SESSION_ID.is_present(optionals());
    }

    bool has_endpoint_id() const {
        return ENDPOINT_ID.is_present(optionals());
    }

    bool has_shard_id() const {
        return SHARD_ID.is_present(optionals());
    }

    bool has_credit() const {
        return CREDIT.is_present(optionals());
    }

    // The optional-field bits.
    uint32_t optionals() const {
        return OPTIONALS.get(bits());
    }

    // The raw type bits, which a received header may have out of range.
    uint32_t message_type_code() const {
        return MESSAGE_TYPE.get(bits());
    }


    void set_message_size(uint32_t size) {
        message_size_le_ = wire::to_le(size);
    }

    void set_message_type(MessageType type){
        update_bits(MESSAGE_TYPE, static_cast<uint32_t>(type));
    }

    void set_call_id(CallID id) {
        call_id_le_ = wire::to_le(id);
    }

    void set_channel_code(ChannelCode code) {
        update_bits(CHANNEL_CODE, code);
    }

    void set_opt_session_id(const SessionID& id) {
        SESSION_ID.set(this, optionals(), id);
    }

    void set_opt_endpoint_id(const EndpointID& id) {
        ENDPOINT_ID.set(this, optionals(), id);
    }

    void set_opt_shard_id(const ShardID& id) {
        SHARD_ID.set(this, optionals(), id);
    }

    void set_opt_credit(uint64_t consumed) {
        CREDIT.set(this, optionals(), consumed);
    }

    size_t header_size() const {
        return value(OPTF_SIZES, optionals()) + basic_size();
    }

    static constexpr size_t header_size_for(BitFieldsT optionals) {
        return value(OPTF_SIZES, optionals) + basic_size();
    }

    size_t docuemnt_size() const {
        return message_size() - header_size();
    }

    static constexpr size_t basic_size() {
        return sizeof(MessageHeader);
    }

    friend struct MessageHeaderLayout;

private:
    static constexpr size_t value(uint64_t vals, uint64_t bits) {
        return ((vals >> (bits * 4)) & 0xF) * 8;
    }
};

// The layout described above, checked at compile time.
struct MessageHeaderLayout {
    static_assert(sizeof(MessageHeader) == 16);
    static_assert(alignof(MessageHeader) == 8);
    static_assert(std::is_trivially_copyable_v<MessageHeader>);
    static_assert(std::is_standard_layout_v<MessageHeader>);
    static_assert(offsetof(MessageHeader, message_size_le_) == 0);
    static_assert(offsetof(MessageHeader, bits_le_) == 4);
    static_assert(offsetof(MessageHeader, call_id_le_) == 8);

    static_assert(MessageHeader::header_size_for(0) == 16);
    static_assert(MessageHeader::header_size_for((uint32_t)HeaderOptF::SESSION_ID) == 48);
    static_assert(MessageHeader::header_size_for((uint32_t)HeaderOptF::ENDPOINT_ID) == 48);
    static_assert(MessageHeader::header_size_for((uint32_t)HeaderOptF::SHARD_ID) == 24);
    static_assert(MessageHeader::header_size_for((uint32_t)HeaderOptF::CREDIT) == 24);
    static_assert(MessageHeader::header_size_for(0xF) == 16 + 32 + 32 + 8 + 8);
    static_assert(detail::OptField<uint64_t>::offset(3, 0xF) == 72);
    static_assert(detail::OptField<uint64_t>::offset(2, 0x6) == 32);
    static_assert(detail::OptField<uint64_t>::offset(3, 0x8) == 0);
};

using RawMessagePtr = UniquePtr<uint8_t>;

}
