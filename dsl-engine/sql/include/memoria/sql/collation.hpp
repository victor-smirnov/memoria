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

// G15 (docs/sql-pg-gaps-design.md): collations, PostgreSQL's providers: libc's
// C and POSIX, the builtin provider's ucs_basic, pg_c_utf8 and pg_unicode_fast,
// ICU's. A collation is an id of the process's registry (SqlType::coll): 0 the
// database's default ("C": bytes' order).

#include <memoria/core/error.hpp>

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace memoria::sql {

// An expression's collation the binder could not determine (two different
// implicit ones): a comparison under it fails where it runs (PostgreSQL's
// InvalidOid input collation).
constexpr uint16_t CollIndeterminate = 0xFFFF;
// The registry's fixed ids: "default" (the database's), and pg_c_utf8
// (PostgreSQL's builtin C.UTF-8).
constexpr uint16_t CollDefault = 0;
constexpr uint16_t CollCUtf8 = 4;

// L1 (docs/sql-fts-extensions-design.md): the collation whose character
// classes and case mappings the default collation has in the thread's
// session's database: pg_c_utf8's in a C.UTF-8 database, else the default's
// own (ASCII's). The order is the same either way (code points').
uint16_t default_ctype_collation() noexcept;
// Set by each statement's start (Storage::begin_statement), kept across a
// switch of sessions (StackSuspend).
void set_default_ctype_utf8(bool on) noexcept;
// A collation's for classes and case: the default's resolved as above.
inline uint16_t ctype_collation(uint16_t id) noexcept { return id == CollDefault ? default_ctype_collation() : id; }

struct CollationDesc {
    uint32_t oid{};
    std::string name;
    uint32_t nsp_oid{11};        // its schema's PostgreSQL OID (pg_catalog's: 11)
    uint64_t schema{};           // a user collation's schema (RID); 0: pg_catalog
    char provider{'c'};          // 'd' default, 'c' libc, 'b' builtin, 'i' ICU
    bool deterministic{true};
    std::string locale;          // colllocale (builtin, ICU); libc's collcollate
    std::string rules;           // ICU's tailoring rules (collicurules)
    std::string version;         // collversion
    // Its case mapping: 'a' ASCII's (C, POSIX, default, ucs_basic), 's' Unicode's
    // simple mappings (pg_c_utf8), 'f' Unicode's full ones (pg_unicode_fast), 'i' ICU's.
    char casing{'a'};
    bool bytes_order() const noexcept { return provider != 'i'; }
};

// The collation of PostgreSQL's catalog named `name` (a built-in or an ICU
// locale's `<tag>-x-icu`); nullopt: none of them. 0 is "default".
std::optional<uint16_t> builtin_collation(std::string_view name);
// A user collation's (CREATE COLLATION): registered, its id.
Expected<uint16_t> register_collation(CollationDesc d);
// Its description; `id` 0 the default's.
const CollationDesc& collation_desc(uint16_t id) noexcept;
// A PostgreSQL OID's built-in collation (pg_collation's rows: 100, 950, ...).
std::optional<uint16_t> builtin_collation_of_oid(uint32_t oid);
// pg_collation's rows of the built-ins: the fixed ones, then an ICU locale's each.
struct BuiltinCollationRow {
    uint32_t oid;
    std::string name;
    char provider;
    std::string locale;       // colllocale
    std::string collcollate;  // libc's
    int32_t encoding;
    std::string version;
};
std::span<const BuiltinCollationRow> builtin_collation_rows();
// ICU's version of a locale's collation (ucol_getVersion), PostgreSQL's
// pg_collation_actual_version; empty: none (C, POSIX).
std::string collation_actual_version(uint16_t id);
// An ICU locale is one ICU opens (its language known): PostgreSQL's checks of
// CREATE COLLATION's locale.
Expected<void> check_icu_locale(std::string_view locale, std::string_view rules);

// CREATE COLLATION's ICU checks (pg_locale.c's): uloc_toLanguageTag's (strict)
// BCP 47 tag, or ICU's error's name; the language ICU has no locale of (none:
// a known one, "", "root" or "und"); the collator's version (collversion).
std::expected<std::string, std::string> icu_language_tag(std::string_view locale);
std::optional<std::string> icu_unknown_language(std::string_view locale);
std::string icu_collation_version(std::string_view locale, std::string_view rules);
// C1: a's order against b's under the collation (deterministic: ties by the
// bytes). An ICU collation's error (a failed open): the bytes' order.
int collate_compare(uint16_t id, std::string_view a, std::string_view b) noexcept;
// C3: equal under it (a deterministic one's: the bytes').
bool collate_equal(uint16_t id, std::string_view a, std::string_view b) noexcept;
// The ICU sort key of `s` appended to `out` (no zero byte in it): a
// nondeterministic collation's key and hash.
void collate_sort_key(uint16_t id, std::string_view s, std::string& out);
// Whether the collation is ICU's nondeterministic one (its equality is not
// the bytes').
bool collate_nondeterministic(uint16_t id) noexcept;
// G15b: a needle's match in hay from `from` under a nondeterministic
// collation (PostgreSQL's text_position_next): the first position with a
// substring equal to the needle; of those its longest (greedy) or, not greedy,
// the needle's length's or else its shortest. (start, length); start npos: none.
std::pair<size_t, size_t> collate_find(uint16_t id, std::string_view hay, std::string_view needle, size_t from, bool greedy);

// C5: upper ('u'), lower ('l'), initcap ('t'), casefold ('f') under the collation.
std::string collate_case(uint16_t id, std::string_view s, char op);

// Collations' names as psql shows them: quoted when they need it.
std::string collation_shown(uint16_t id);
// G15: normalize(s, form): ICU's NFC, NFD, NFKC or NFKD (lower case).
Expected<std::string> unicode_normalize(std::string_view s, std::string_view form);

}
