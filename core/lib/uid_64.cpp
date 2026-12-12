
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
#include <memoria/core/tools/uid_64.hpp>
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

using AtomT = UID64::AtomT;


U8String UID64::to_u8() const
{
    std::stringstream ss;
    ss << *this;
    return U8String(ss.str());
}

U16String UID64::to_u16() const
{
    return to_u8().to_u16();
}

static Expected<UID64> UID64_parse(std::string_view text)
{
    UID64Content content;
    if (!parse_uid64_text(text, content)) {
        return make_error(ErrorCode::PARSE_ERROR, "invalid UID64 text: {}", text);
    }

    // A field that does not fit is an error, as is metadata on the null UID
    // (M-R20: both were truncated, {2^60} read as the null UID and {1|42} as
    // {1|10}). parse(text of u) == u for every UID.
    constexpr uint64_t meta_limit = uint64_t{1} << UID64::METADATA_BITSIZE;
    constexpr uint64_t value_limit = uint64_t{1} << (UID64::ATOM_BITSIZE - UID64::METADATA_BITSIZE);
    if (content.value >= value_limit) {
        return make_error(ErrorCode::PARSE_ERROR, "UID64 value {} does not fit {} bits: {}",
                          content.value, UID64::ATOM_BITSIZE - UID64::METADATA_BITSIZE, text);
    }
    const uint64_t metadata = content.metadata ? content.metadata.value() : uint64_t{0};
    if (metadata >= meta_limit) {
        return make_error(ErrorCode::PARSE_ERROR, "UID64 metadata {} does not fit {} bits: {}",
                          metadata, UID64::METADATA_BITSIZE, text);
    }
    if (content.value == 0 && metadata != 0) {
        return make_error(ErrorCode::PARSE_ERROR, "the null UID64 has no metadata: {}", text);
    }

    UID64 uuid;
    if (content.value > 0) {
        uuid.set_value(content.value);
        uuid.set_metadata(metadata);
    }
    return uuid;
}


Expected<UID64> UID64::parse(U8StringView in)
{
    return UID64_parse(std::string_view(in.data(), in.size()));
}

AnyID UID64::as_any_id() const {
    return AnyID{std::make_unique<DefaultAnyIDImpl<UID64>>(*this)};
}

std::ostream& operator<<(std::ostream& out, const UID64& uuid)
{
    std::ios_base::fmtflags flags( out.flags() );
    out << std::dec;

    out << "{";
    if (uuid) {
        out << uuid.value();

        AtomT meta = uuid.metadata();
        if (meta) {
            out << "|";
            out << meta;
        }
    }
    out << "}";
    out.flags(flags);

    return out;
}

std::istream& operator>>(std::istream& in, UID64& uuid)
{
    // The rest of the stream, read as Qi read it: by `>>`, so skipws applies.
    std::string text;
    char ch;
    while (in >> ch) text += ch;
    // The loop ends on a failed read; the stream fails only if the text does.
    in.clear(in.rdstate() & ~std::ios_base::failbit);
    if (auto r = UID64_parse(text)) {
        uuid = *r;
    }
    else {
        in.setstate(std::ios_base::failbit);
    }

    return in;
}

}
