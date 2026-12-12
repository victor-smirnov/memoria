
// Copyright 2016 Victor Smirnov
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

#include <memoria/core/error.hpp>
#include <memoria/core/tools/uuid.hpp>
#include <memoria/core/tools/uid_256.hpp>
#include <memoria/core/tools/generic_error.hpp>
#include <memoria/core/memory/ptr_cast.hpp>

#include <boost/uuid/uuid.hpp>

#include "uid_parse.hpp"

#include <string.h>
#include <chrono>
#include <memory>
#include <sstream>
#include <cstdlib>
#include <random>

namespace memoria {

using AtomT = UID256::AtomT;
using Type  = UID256::Type;

namespace {

class RNG {
    std::random_device rd_;
    std::mt19937_64 mt64_;
    std::uniform_int_distribution<AtomT> distrib_;
public:
    // The whole state from random_device (M-R15: one 32-bit word gave 2^32
    // streams; threads sharing one gave equal IDs).
    RNG() {
        uint32_t words[16];
        for (auto& w: words) {
            w = rd_();
        }
        std::seed_seq seq(std::begin(words), std::end(words));
        mt64_.seed(seq);
    }

    AtomT gen() {
        return distrib_(mt64_);
    }
};

RNG& get_RNG()
{
    static thread_local RNG rng;
    return rng;
}

}

UID256 UID256::make_random()
{
    UID256 uuid;

    for (size_t c = 0; c < UID256::NUM_ATOMS; c++) {
        uuid.set_atom(c, get_RNG().gen());
    }

    uuid.set_type(UID256::Type::TYPE1);

    return uuid;
}

UID256 UID256::make_type2(AtomT meta, AtomT value) {
    return make_type2(make_random(), meta, value);
}

UID256 UID256::make_type3(AtomT meta, AtomT value)
{
    return make_type3(make_random(), meta, value);
}


U8String UID256::to_u8() const
{
    std::stringstream ss;
    ss << *this;
    return U8String(ss.str());
}

U16String UID256::to_u16() const
{
    return to_u8().to_u16();
}

U8String UID256::to_cxx_decl() const
{
    std::stringstream ss;
    ss << "UID256{";

    bool first = true;
    for (size_t c = 0; c < NUM_ATOMS; c++) {
        if (!first) {
            ss << ", ";
        }
        else {
            first = false;
        }

        ss << atoms_[c] << "ull";
    }

    ss << "}";

    return ss.str();
}

AnyID UID256::as_any_id() const {
    return AnyID{std::make_unique<DefaultAnyIDImpl<UID256>>(*this)};
}

static Expected<UID256> UID256_parse(std::string_view text)
{
    UID256Content content;
    if (!parse_uid256_text(text, content)) {
        return make_error(ErrorCode::PARSE_ERROR, "invalid UID256 text: {}", text);
    }

    UID256 uuid;

    if (content.type == 0 && (content.payload || content.metadata || content.counter)) {
        // The null UID has no fields (M-R20: they were dropped).
        return make_error(ErrorCode::PARSE_ERROR, "the null UID256 has no fields: {}", text);
    }

    if (content.type > 0) {

        using Type = UID256::Type;

        auto type_val = content.type;
        Type type = static_cast<Type>(type_val);

        auto& payload = content.payload;
        auto& metadata = content.metadata;
        auto& counter = content.counter;

        if (type_val <= 3)
        {
            uuid.set_type(type);

            if (payload) {
                if (type_val > 0)
                {
                    if (payload->length() > uuid.payload_length()) {
                        return make_error(ErrorCode::PARSE_ERROR,
                            "UID256 TYPE{} payload has {} digits, at most {} fit: {}",
                            type_val, payload->length(), uuid.payload_length(), text);
                    }

                    // The parser admits only hex digits into the payload.
                    for (size_t c = 0; c < payload->length(); c++) {
                        char ch = (*payload)[c];
                        UID256::AtomT digit = ch <= '9' ? ch - '0' : (ch | 0x20) - 'a' + 10;
                        uuid.set_payload_4bit(c, digit);
                    }
                }
                else {
                    return make_error(ErrorCode::PARSE_ERROR, "UID256 TYPE0 has no payload: {}", text);
                }
            }

            if (metadata)
            {
                // A metadata that does not fit its field is an error (M-R20:
                // it was truncated to 8 or 16 bits).
                const uint64_t meta_bits = type_val == 2 ? 8 : 16;
                if ((type_val == 2 || type_val == 3) && metadata.value() >> meta_bits) {
                    return make_error(ErrorCode::PARSE_ERROR, "UID256 TYPE{} metadata {} does not fit {} bits: {}",
                                      type_val, metadata.value(), meta_bits, text);
                }
                if (type_val == 2)
                {
                    uuid.set_metadata2(metadata.value());
                }
                else if (type_val == 3)
                {
                    uuid.set_metadata3(metadata.value());
                }
                else {
                    return make_error(ErrorCode::PARSE_ERROR, "UID256 TYPE{} has no metadata: {}", type_val, text);
                }
            }

            if (counter)
            {
                if (type_val == 2 || type_val == 3)
                {
                    uuid.set_atom(0, counter.value());
                }
                else {
                    return make_error(ErrorCode::PARSE_ERROR, "UID256 TYPE{} has no counter: {}", type_val, text);
                }
            }
        }
        else {
            return make_error(ErrorCode::PARSE_ERROR, "unknown UID256 type {}: {}", type_val, text);
        }
    }

    return uuid;
}


Expected<UID256> UID256::parse(U8StringView in)
{
    return UID256_parse(std::string_view(in.data(), in.size()));
}

std::ostream& operator<<(std::ostream& out, const UID256& uuid)
{
    std::ios_base::fmtflags flags( out.flags() );
    out << std::dec;

    out << "{";

    using Type = UID256::Type;

    if (uuid.type() == Type::TYPE0) {

    }
    else if (static_cast<UID256::AtomT>(uuid.type()) > static_cast<UID256::AtomT>(Type::TYPE3)) {
        // Of no type: a damaged ID read from a store, printed in the error
        // that reports it (it panicked here). The type and the raw atoms.
        out << "?" << static_cast<UID256::AtomT>(uuid.type()) << "|" << std::hex;
        for (size_t c = 0; c < UID256::NUM_ATOMS; c++) {
            out << (c ? ":" : "") << uuid.atom(c);
        }
        out << std::dec;
    }
    else {
        out << static_cast<UID256::AtomT>(uuid.type());
        out << "|";

        out << std::hex;

        for (size_t qq = 0; qq < uuid.payload_length(); qq++) {
            out << uuid.get_payload_4bit(qq);
        }

        out << std::dec;

        if (uuid.type() == Type::TYPE2 || uuid.type() == Type::TYPE3) {
            out << "|";
            out << uuid.metadata();
            out << "|";
            out << uuid.counter();
        }
        else if (uuid.type() == Type::TYPE1) {}
        else {
            panic("unknown UID256 type {}", static_cast<UID256::AtomT>(uuid.type()));
        }
    }

    out << "}";

    out.flags(flags);

    return out;
}

std::istream& operator>>(std::istream& in, UID256& uuid)
{
    // The rest of the stream, read as Qi read it: by `>>`, so skipws applies.
    std::string text;
    char ch;
    while (in >> ch) text += ch;
    // The loop ends on a failed read; the stream fails only if the text does.
    in.clear(in.rdstate() & ~std::ios_base::failbit);
    if (auto r = UID256_parse(text)) {
        uuid = *r;
    }
    else {
        in.setstate(std::ios_base::failbit);
    }

    return in;
}

namespace {

UID256 debug_uid_0{};

}

UID256& get_debug_uid256_0() {
    return debug_uid_0;
}

void set_debug_uid256_0(const UID256& val) {
    debug_uid_0 = val;
}

}
