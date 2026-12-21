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

// Memoria datatypes in Writ documents (ADR 0062 R11g): of Hermes's datatypes only
// Uid256 and Uid64 are not Writ natives, so they are Writ user datatypes, registered
// at core init (InitTypeReflections).

#include <memoria/core/error.hpp>
#include <memoria/core/datatypes/core.hpp>
#include <memoria/core/tools/uid_256.hpp>
#include <memoria/core/tools/uid_64.hpp>

#include <logos/writ/any_val.hpp>
#include <logos/writ/arena.hpp>
#include <logos/writ/user_datatype.hpp>

#include <optional>
#include <algorithm>
#include <cstring>
#include <string>

namespace memoria {

// A user datatype's callbacks (docs/sql-json-design.md, R2). From Logos's
// LOGOS_WRIT_VARIABLE_USER_DATATYPES on they take the value's length, and a
// type may be of variable size; Memoria's callbacks take it, adapted to an
// older Logos (a fixed type's length is its size) by these.
namespace writ_udt {

#if defined(LOGOS_WRIT_VARIABLE_USER_DATATYPES)
inline constexpr bool variable_sizes = true;
#else
inline constexpr bool variable_sizes = false;
#endif

using TextFn = void (*)(const uint8_t*, uint32_t, std::string&);
using CheckFn = const char* (*)(const uint8_t*, uint32_t);
using CompareFn = int (*)(const uint8_t*, uint32_t, const uint8_t*, uint32_t);

#if defined(LOGOS_WRIT_VARIABLE_USER_DATATYPES)
template <TextFn F, uint32_t Size> inline constexpr TextFn text = F;
template <CheckFn F, uint32_t Size> inline constexpr CheckFn check = F;
template <CompareFn F, uint32_t Size> inline constexpr CompareFn compare = F;
#else
template <TextFn F, uint32_t Size>
void text_fixed(const uint8_t* v, std::string& out) { F(v, Size, out); }
template <CheckFn F, uint32_t Size>
const char* check_fixed(const uint8_t* v) { return F(v, Size); }
template <CompareFn F, uint32_t Size>
int compare_fixed(const uint8_t* a, const uint8_t* b) { return F(a, Size, b, Size); }

template <TextFn F, uint32_t Size> inline constexpr auto text = text_fixed<F, Size>;
template <CheckFn F, uint32_t Size> inline constexpr auto check = check_fixed<F, Size>;
template <CompareFn F, uint32_t Size> inline constexpr auto compare = compare_fixed<F, Size>;
#endif

// The registered type's check of a value of `len` bytes; nullptr: accepted.
inline const char* run_check(const logos::writ::UserDatatype& u, const uint8_t* v, uint32_t len) noexcept
{
    if (!u.check) return nullptr;
#if defined(LOGOS_WRIT_VARIABLE_USER_DATATYPES)
    return u.check(v, len);
#else
    (void)len;
    return u.check(v);
#endif
}

// Its order of two values; bytes, then length, without a compare.
inline int run_compare(const logos::writ::UserDatatype& u, const uint8_t* a, uint32_t alen, const uint8_t* b, uint32_t blen) noexcept
{
    if (u.compare) {
#if defined(LOGOS_WRIT_VARIABLE_USER_DATATYPES)
        return u.compare(a, alen, b, blen);
#else
        return u.compare(a, b);
#endif
    }
    const int c = std::memcmp(a, b, std::min(alen, blen));
    return c ? c : (alen < blen ? -1 : alen > blen);
}

}

inline constexpr uint64_t WRIT_UID256_CODE = logos::writ::USER_DATATYPE_CODE_BASE + TypeHash<Uid256>::Value;
inline constexpr uint64_t WRIT_UID64_CODE  = logos::writ::USER_DATATYPE_CODE_BASE + TypeHash<Uid64>::Value;

// A UID value made in `arena`; Writ's error when it refuses it.
Expected<logos::writ::AnyVal> writ_uid256(logos::writ::Arena& arena, const UID256& uid);
Expected<logos::writ::AnyVal> writ_uid64(logos::writ::Arena& arena, const UID64& uid);

// The UID `v` holds, or nullopt when it holds another kind.
std::optional<UID256> writ_as_uid256(logos::writ::AnyVal v);
std::optional<UID64> writ_as_uid64(logos::writ::AnyVal v);

}
