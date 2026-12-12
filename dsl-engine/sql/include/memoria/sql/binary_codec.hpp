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

// The engine's values in PostgreSQL's binary formats (docs/msql-design.md, M4):
// what a driver asks for in Bind's format codes, and COPY's FORMAT binary
// (docs/sql-copy-design.md, C3). The engine keeps dates, times,
// timestamps and intervals as PostgreSQL does (days and microseconds from
// 2000-01-01), so those are their integers; numeric goes through its text.

#include <memoria/sql/value.hpp>
#include <memoria/core/error.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace memoria::sql {

// A result column's type OID: the engine's (sql::pg_type_oid); an unresolved
// literal's as text, as PostgreSQL's.
uint32_t result_oid(SqlType t) noexcept;

// A value (not NULL) in the binary format of its type's OID; nothing for a type
// without one here.
std::optional<std::string> to_binary(const Value& v);

// A value sent in binary (a protocol parameter, COPY BINARY's field): of the
// OID's type when the engine has it (its strings in `keep`), checked as the
// type's *_recv checks it: 08P01 for bytes too few, 22P03 for too many (in
// bind parameter `param` when it is not 0) or malformed, 22021 for text not
// UTF-8 or with NUL.
Expected<Value> from_binary(uint32_t oid, std::string_view bytes, std::string& keep, int param = 0);

// Text in the server's encoding, UTF-8 without NUL; else pg_verifymbstr's 22021
// naming the invalid sequence's bytes (those of `after` too, the bytes that
// followed s in its input: a COPY line's newline).
Expected<void> verify_utf8(std::string_view s, std::string_view after = {});

// A fixed-size type's binary size (bool 1, int2 2, int4 4, ...); 0 for others.
size_t binary_fixed_size(uint32_t oid) noexcept;

// numeric's binary format (base-10000 digits) from and to its text.
std::optional<std::string> numeric_text_to_binary(std::string_view text);
Expected<std::string> numeric_binary_to_text(std::string_view bytes);

// Big-endian integers of the binary formats: a reader whose read past the end
// fails (ok() false, zeros returned), not overruns.
class BeReader {
public:
    explicit BeReader(std::string_view b) noexcept: b_(b) {}
    uint8_t i8() noexcept { return uint8_t(take(1)); }
    int16_t i16() noexcept { return int16_t(take(2)); }
    int32_t i32() noexcept { return int32_t(take(4)); }
    int64_t i64() noexcept { return int64_t(take(8)); }
    std::string_view bytes(size_t n) noexcept
    {
        if (!ok_ || b_.size() - at_ < n) {
            ok_ = false;
            return {};
        }
        auto r = b_.substr(at_, n);
        at_ += n;
        return r;
    }
    size_t left() const noexcept { return b_.size() - at_; }
    bool ok() const noexcept { return ok_; }
    bool done() const noexcept { return ok_ && at_ == b_.size(); }

private:
    uint64_t take(size_t n) noexcept
    {
        if (!ok_ || b_.size() - at_ < n) {
            ok_ = false;
            return 0;
        }
        uint64_t v = 0;
        for (size_t i = 0; i < n; i++) v = v << 8 | uint8_t(b_[at_ + i]);
        at_ += n;
        return v;
    }

    std::string_view b_;
    size_t at_{};
    bool ok_{true};
};

// Big-endian integers appended to `out`.
inline void put_be(std::string& out, uint64_t v, size_t n)
{
    for (size_t i = n; i-- > 0;) out.push_back(char(uint8_t(v >> (i * 8))));
}

}
