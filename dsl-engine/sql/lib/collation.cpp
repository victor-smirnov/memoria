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

// G15 (docs/sql-pg-gaps-design.md): the collations' registry and their
// operations, PostgreSQL's pg_locale_icu.c and pg_locale_builtin.c.

#include <memoria/sql/collation.hpp>

#include "engine.hpp"
#include "pg_regex_raw.hpp"

#include <unicode/ucasemap.h>
#include <unicode/uchar.h>
#include <unicode/ucol.h>
#include <unicode/unorm2.h>
#include <unicode/uloc.h>
#include <unicode/ustring.h>
#include <unicode/utf8.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <mutex>
#include <shared_mutex>

namespace memoria::sql {

namespace {

struct Entry {
    CollationDesc d;
    std::once_flag opened;
    UCollator* coll{};     // ICU's; null: not opened or failed
    UCaseMap* casemap{};
    std::string open_error;
};

// The six fixed built-ins after "default" (PostgreSQL's pg_collation.dat), then
// ICU's "unicode"; an ICU locale's `<tag>-x-icu` registered at its first use.
struct Registry {
    std::shared_mutex mutex;
    std::deque<Entry> entries;
    std::map<std::string, uint16_t, std::less<>> by_name;   // the built-ins'

    Registry()
    {
        auto add = [&](uint32_t oid, std::string name, char provider, std::string locale, char casing, std::string version = {}) {
            auto& e = entries.emplace_back();
            e.d.oid = oid;
            e.d.name = std::move(name);
            e.d.provider = provider;
            e.d.locale = std::move(locale);
            e.d.casing = casing;
            e.d.version = std::move(version);
            by_name.emplace(e.d.name, uint16_t(entries.size() - 1));
        };
        add(100, "default", 'd', {}, 'a');
        add(950, "C", 'c', "C", 'a');
        add(951, "POSIX", 'c', "POSIX", 'a');
        add(962, "ucs_basic", 'b', "C", 'a', "1");
        add(811, "pg_c_utf8", 'b', "C.UTF-8", 's', "1");
        add(6411, "pg_unicode_fast", 'b', "PG_UNICODE_FAST", 'f', "1");
        add(963, "unicode", 'i', "und", 'i');
    }
};

Registry& registry()
{
    static Registry r;
    return r;
}

// ICU's language tag of a locale ID (uloc_toLanguageTag, strict).
std::string language_tag(const char* name)
{
    char buf[ULOC_FULLNAME_CAPACITY];
    UErrorCode st = U_ZERO_ERROR;
    const int32_t n = uloc_toLanguageTag(name, buf, sizeof buf, true, &st);
    if (U_FAILURE(st) || n <= 0 || size_t(n) >= sizeof buf) return {};
    return std::string(buf, size_t(n));
}

// PostgreSQL's pg_import_system_collations: `<tag>-x-icu` for the root and each
// locale ICU has, OIDs from 12000 by ICU's order.
struct IcuNames {
    std::vector<BuiltinCollationRow> rows;
    std::map<std::string, std::string, std::less<>> locale_of;   // the name's language tag
};

const IcuNames& icu_names()
{
    static const IcuNames n = [] {
        IcuNames r;
        auto add = [&](const BuiltinCollationRow& row) { r.rows.push_back(row); };
        add({100, "default", 'd', {}, {}, -1, {}});
        add({950, "C", 'c', {}, "C", -1, {}});
        add({951, "POSIX", 'c', {}, "POSIX", -1, {}});
        add({962, "ucs_basic", 'b', "C", {}, 6, "1"});
        add({963, "unicode", 'i', "und", {}, -1, {}});
        add({811, "pg_c_utf8", 'b', "C.UTF-8", {}, 6, "1"});
        add({6411, "pg_unicode_fast", 'b', "PG_UNICODE_FAST", {}, 6, "1"});
        uint32_t oid = 12000;
        for (int32_t i = -1; i < uloc_countAvailable(); i++) {
            const std::string tag = language_tag(i < 0 ? "" : uloc_getAvailable(i));
            if (tag.empty() || !std::ranges::all_of(tag, [](char c) { return uint8_t(c) < 0x80; })) continue;
            std::string name = tag + "-x-icu";
            if (r.locale_of.contains(name)) continue;
            r.locale_of.emplace(name, tag);
            add({oid++, std::move(name), 'i', tag, {}, -1, {}});
        }
        return r;
    }();
    return n;
}

UCollator* open_collator(const std::string& locale, const std::string& rules, std::string& error)
{
    UErrorCode st = U_ZERO_ERROR;
    UCollator* c = ucol_open(locale.c_str(), &st);
    if (U_FAILURE(st)) {
        error = std::format("could not open collator for locale \"{}\": {}", locale, u_errorName(st));
        return nullptr;
    }
    if (rules.empty()) return c;
    // make_icu_collator: the locale's tailoring, then the rules.
    int32_t len = 0;
    const UChar* std_rules = ucol_getRules(c, &len);
    std::u16string all(reinterpret_cast<const char16_t*>(std_rules), size_t(len));
    std::u16string mine(rules.size() * 2 + 1, u'\0');
    int32_t mlen = 0;
    st = U_ZERO_ERROR;
    u_strFromUTF8(reinterpret_cast<UChar*>(mine.data()), int32_t(mine.size()), &mlen, rules.data(), int32_t(rules.size()), &st);
    ucol_close(c);
    if (U_FAILURE(st)) {
        error = std::format("could not convert the rules \"{}\": {}", rules, u_errorName(st));
        return nullptr;
    }
    all.append(mine.data(), size_t(mlen));
    st = U_ZERO_ERROR;
    c = ucol_openRules(reinterpret_cast<const UChar*>(all.data()), int32_t(all.size()), UCOL_DEFAULT, UCOL_DEFAULT, nullptr, &st);
    if (U_FAILURE(st)) {
        error = std::format("could not open collator for locale \"{}\" with rules \"{}\": {}", locale, rules, u_errorName(st));
        return nullptr;
    }
    return c;
}

// foldcase_options: Turkish and Azeri keep their dotted and dotless i.
uint32_t fold_options(const std::string& locale)
{
    char lang[ULOC_LANG_CAPACITY];
    UErrorCode st = U_ZERO_ERROR;
    uloc_getLanguage(locale.c_str(), lang, sizeof lang, &st);
    if (U_SUCCESS(st) && (std::strcmp(lang, "tr") == 0 || std::strcmp(lang, "az") == 0)) return U_FOLD_CASE_EXCLUDE_SPECIAL_I;
    return U_FOLD_CASE_DEFAULT;
}

Entry& entry(uint16_t id) noexcept
{
    auto& r = registry();
    std::shared_lock lock(r.mutex);
    return r.entries[id < r.entries.size() ? id : 0];
}

Entry& opened(uint16_t id)
{
    Entry& e = entry(id);
    if (e.d.provider == 'i') {
        std::call_once(e.opened, [&] {
            e.coll = open_collator(e.d.locale, e.d.rules, e.open_error);
            UErrorCode st = U_ZERO_ERROR;
            e.casemap = ucasemap_open(e.d.locale.c_str(), fold_options(e.d.locale), &st);
            if (U_FAILURE(st)) e.casemap = nullptr;
        });
    }
    return e;
}

int bytes_compare(std::string_view a, std::string_view b) noexcept
{
    const int r = a.compare(b);
    return r < 0 ? -1 : r > 0;
}

// Unicode's simple mappings of each code point (pg_c_utf8), its title case
// at a word's start, a word being letters and digits (POSIX's).
std::string simple_case(std::string_view s, char op)
{
    std::string out;
    out.reserve(s.size());
    bool word = false;
    int32_t i = 0;
    const int32_t n = int32_t(s.size());
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    while (i < n) {
        UChar32 c;
        U8_NEXT(p, i, n, c);
        if (c < 0) c = 0xFFFD;
        UChar32 m = c;
        if (op == 'u') m = u_toupper(c);
        else if (op == 'l') m = u_tolower(c);
        else if (op == 'f') m = u_foldCase(c, U_FOLD_CASE_DEFAULT);
        else {
            // pg_c_utf8's initcap (unicode_strtitle, not full): a word's start
            // (alnum, POSIX's digits: ASCII's) upper, not title, the rest lower.
            const bool alnum = u_hasBinaryProperty(c, UCHAR_ALPHABETIC) || (c >= '0' && c <= '9');
            m = alnum != word ? u_toupper(c) : u_tolower(c);
            word = alnum;
        }
        char buf[4];
        int32_t k = 0;
        UBool err = false;
        U8_APPEND(reinterpret_cast<uint8_t*>(buf), k, 4, m, err);
        out.append(buf, size_t(k));
    }
    return out;
}

std::string icu_case(UCaseMap* cm, std::string_view s, char op)
{
    std::string out(s.size() + 16, '\0');
    for (int round = 0; round < 2; round++) {
        UErrorCode st = U_ZERO_ERROR;
        int32_t n = 0;
        if (op == 'u') n = ucasemap_utf8ToUpper(cm, out.data(), int32_t(out.size()), s.data(), int32_t(s.size()), &st);
        else if (op == 'l') n = ucasemap_utf8ToLower(cm, out.data(), int32_t(out.size()), s.data(), int32_t(s.size()), &st);
        else if (op == 'f') n = ucasemap_utf8FoldCase(cm, out.data(), int32_t(out.size()), s.data(), int32_t(s.size()), &st);
        else n = ucasemap_utf8ToTitle(cm, out.data(), int32_t(out.size()), s.data(), int32_t(s.size()), &st);
        if (st == U_BUFFER_OVERFLOW_ERROR) {
            out.assign(size_t(n) + 1, '\0');
            continue;
        }
        if (U_FAILURE(st)) return std::string(s);
        out.resize(size_t(n));
        return out;
    }
    return std::string(s);
}

std::string ascii_case(std::string_view s, char op)
{
    std::string r(s);
    bool word = false;
    for (char& c: r) {
        const auto u = static_cast<unsigned char>(c);
        if (op == 'u') {
            if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
        }
        else if (op == 'l' || op == 'f') {
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        }
        else {
            const bool alnum = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z');
            if (alnum) {
                if (word && c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
                if (!word && c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
            }
            word = alnum;
        }
    }
    return r;
}

}

std::optional<uint16_t> builtin_collation(std::string_view name)
{
    auto& r = registry();
    {
        std::shared_lock lock(r.mutex);
        if (auto it = r.by_name.find(name); it != r.by_name.end()) return it->second;
    }
    const auto& n = icu_names();
    auto it = n.locale_of.find(name);
    if (it == n.locale_of.end()) return std::nullopt;
    std::unique_lock lock(r.mutex);
    if (auto j = r.by_name.find(name); j != r.by_name.end()) return j->second;
    uint32_t oid = 0;
    for (const auto& row: n.rows) {
        if (row.name == name) oid = row.oid;
    }
    auto& e = r.entries.emplace_back();
    e.d.oid = oid;
    e.d.name = std::string(name);
    e.d.provider = 'i';
    e.d.locale = it->second;
    e.d.casing = 'i';
    const auto id = uint16_t(r.entries.size() - 1);
    r.by_name.emplace(e.d.name, id);
    return id;
}

Expected<uint16_t> register_collation(CollationDesc d)
{
    auto& r = registry();
    std::unique_lock lock(r.mutex);
    if (r.entries.size() >= CollIndeterminate) return sql_error("54000", "too many collations");
    d.casing = d.provider == 'i' ? 'i' : d.locale == "C.UTF-8" ? 's' : d.locale == "PG_UNICODE_FAST" ? 'f' : 'a';
    // The same description (a catalog loaded again): its id.
    for (size_t i = 0; i < r.entries.size(); i++) {
        const auto& x = r.entries[i].d;
        if (x.oid == d.oid && x.name == d.name && x.schema == d.schema && x.nsp_oid == d.nsp_oid && x.provider == d.provider
            && x.deterministic == d.deterministic && x.locale == d.locale && x.rules == d.rules && x.version == d.version) {
            return uint16_t(i);
        }
    }
    auto& e = r.entries.emplace_back();
    e.d = std::move(d);
    return uint16_t(r.entries.size() - 1);
}

const CollationDesc& collation_desc(uint16_t id) noexcept
{
    return entry(id).d;
}

std::optional<uint16_t> builtin_collation_of_oid(uint32_t oid)
{
    for (const auto& row: icu_names().rows) {
        if (row.oid == oid) return builtin_collation(row.name);
    }
    return std::nullopt;
}

std::span<const BuiltinCollationRow> builtin_collation_rows()
{
    return icu_names().rows;
}

std::string collation_actual_version(uint16_t id)
{
    Entry& e = opened(id);
    if (e.d.provider == 'b') return "1";
    if (e.d.provider != 'i' || !e.coll) return {};
    UVersionInfo v;
    ucol_getVersion(e.coll, v);
    char buf[U_MAX_VERSION_STRING_LENGTH];
    u_versionToString(v, buf);
    return buf;
}

Expected<void> check_icu_locale(std::string_view locale, std::string_view rules)
{
    std::string error;
    UCollator* c = open_collator(std::string(locale), std::string(rules), error);
    if (!c) return sql_error("22023", std::move(error));
    ucol_close(c);
    return {};
}

std::expected<std::string, std::string> icu_language_tag(std::string_view locale)
{
    const std::string l(locale);
    std::string buf(32, '\0');
    for (;;) {
        UErrorCode st = U_ZERO_ERROR;
        const int32_t n = uloc_toLanguageTag(l.c_str(), buf.data(), int32_t(buf.size()), true, &st);
        if ((st == U_BUFFER_OVERFLOW_ERROR || st == U_STRING_NOT_TERMINATED_WARNING) && buf.size() < (1u << 20)) {
            buf.assign(std::max<size_t>(buf.size() * 2, size_t(n) + 1), '\0');
            continue;
        }
        if (U_FAILURE(st)) return std::unexpected(std::string(u_errorName(st)));
        buf.resize(size_t(n));
        return buf;
    }
}

std::optional<std::string> icu_unknown_language(std::string_view locale)
{
    const std::string l(locale);
    char lang[ULOC_LANG_CAPACITY];
    UErrorCode st = U_ZERO_ERROR;
    uloc_getLanguage(l.c_str(), lang, ULOC_LANG_CAPACITY, &st);
    if (U_FAILURE(st) || st == U_STRING_NOT_TERMINATED_WARNING) return std::string();
    if (std::strcmp(lang, "") == 0 || std::strcmp(lang, "root") == 0 || std::strcmp(lang, "und") == 0) return std::nullopt;
    for (int32_t i = 0; i < uloc_countAvailable(); i++) {
        char other[ULOC_LANG_CAPACITY];
        st = U_ZERO_ERROR;
        uloc_getLanguage(uloc_getAvailable(i), other, ULOC_LANG_CAPACITY, &st);
        if (U_FAILURE(st) || st == U_STRING_NOT_TERMINATED_WARNING) continue;
        if (std::strcmp(lang, other) == 0) return std::nullopt;
    }
    return std::string(lang);
}

std::string icu_collation_version(std::string_view locale, std::string_view rules)
{
    std::string error;
    UCollator* c = open_collator(std::string(locale), std::string(rules), error);
    if (!c) return {};
    UVersionInfo v;
    ucol_getVersion(c, v);
    ucol_close(c);
    char buf[U_MAX_VERSION_STRING_LENGTH];
    u_versionToString(v, buf);
    return buf;
}

int collate_compare(uint16_t id, std::string_view a, std::string_view b) noexcept
{
    if (id == 0) [[likely]] return bytes_compare(a, b);
    Entry& e = opened(id);
    if (e.d.provider != 'i' || !e.coll) return bytes_compare(a, b);
    UErrorCode st = U_ZERO_ERROR;
    const UCollationResult r = ucol_strcollUTF8(e.coll, a.data(), int32_t(a.size()), b.data(), int32_t(b.size()), &st);
    if (U_FAILURE(st)) return bytes_compare(a, b);
    if (r == UCOL_EQUAL) return e.d.deterministic ? bytes_compare(a, b) : 0;
    return r == UCOL_LESS ? -1 : 1;
}

bool collate_equal(uint16_t id, std::string_view a, std::string_view b) noexcept
{
    if (id == 0 || entry(id).d.deterministic) return a == b;
    return collate_compare(id, a, b) == 0;
}

bool collate_nondeterministic(uint16_t id) noexcept
{
    return id != 0 && id != CollIndeterminate && !entry(id).d.deterministic;
}

std::pair<size_t, size_t> collate_find(uint16_t id, std::string_view hay, std::string_view needle, size_t from, bool greedy)
{
    auto next = [&](size_t i) {
        i++;
        while (i < hay.size() && (uint8_t(hay[i]) & 0xC0) == 0x80) i++;
        return i;
    };
    for (size_t h = from; h < hay.size(); h = next(h)) {
        if (!greedy && hay.size() - h >= needle.size() && collate_compare(id, hay.substr(h, needle.size()), needle) == 0) {
            return {h, needle.size()};
        }
        size_t found = 0;
        for (size_t end = next(h);; end = next(end)) {
            if (collate_compare(id, hay.substr(h, end - h), needle) == 0) {
                found = end - h;
                if (!greedy) break;
            }
            if (end >= hay.size()) break;
        }
        if (found) return {h, found};
    }
    return {std::string_view::npos, 0};
}

void collate_sort_key(uint16_t id, std::string_view s, std::string& out)
{
    Entry& e = opened(id);
    if (e.d.provider != 'i' || !e.coll) {
        out.append(s);
        return;
    }
    std::u16string u(s.size() + 1, u'\0');
    int32_t ulen = 0;
    UErrorCode st = U_ZERO_ERROR;
    u_strFromUTF8(reinterpret_cast<UChar*>(u.data()), int32_t(u.size()), &ulen, s.data(), int32_t(s.size()), &st);
    if (U_FAILURE(st)) {
        out.append(s);
        return;
    }
    const size_t at = out.size();
    out.resize(at + size_t(ulen) * 4 + 16);
    int32_t n = ucol_getSortKey(e.coll, reinterpret_cast<const UChar*>(u.data()), ulen, reinterpret_cast<uint8_t*>(out.data() + at),
                                int32_t(out.size() - at));
    if (size_t(n) > out.size() - at) {
        out.resize(at + size_t(n));
        n = ucol_getSortKey(e.coll, reinterpret_cast<const UChar*>(u.data()), ulen, reinterpret_cast<uint8_t*>(out.data() + at), n);
    }
    out.resize(at + size_t(n > 0 ? n - 1 : 0));   // its terminating zero dropped
}

std::string collate_case(uint16_t id, std::string_view s, char op)
{
    Entry& e = opened(id);
    switch (e.d.casing) {
        case 's': return simple_case(s, op);
        case 'f': {
            // Full mappings, not by a locale's: ICU's root's.
            static UCaseMap* root = [] {
                UErrorCode st = U_ZERO_ERROR;
                return ucasemap_open("", U_FOLD_CASE_DEFAULT, &st);
            }();
            return root ? icu_case(root, s, op) : simple_case(s, op);
        }
        case 'i': return e.casemap ? icu_case(e.casemap, s, op) : ascii_case(s, op);
        default: return ascii_case(s, op);
    }
}

Expected<std::string> unicode_normalize(std::string_view s, std::string_view form)
{
    UErrorCode st = U_ZERO_ERROR;
    const UNormalizer2* n = form == "nfc" ? unorm2_getNFCInstance(&st) : form == "nfd" ? unorm2_getNFDInstance(&st)
                          : form == "nfkc" ? unorm2_getNFKCInstance(&st) : form == "nfkd" ? unorm2_getNFKDInstance(&st) : nullptr;
    if (!n) return sql_error("22023", std::format("invalid normalization form: {}", form));
    if (U_FAILURE(st)) return sql_error("XX000", std::format("could not open the Unicode normalizer: {}", u_errorName(st)));
    std::u16string u(s.size() + 1, u'\0');
    int32_t ulen = 0;
    u_strFromUTF8(reinterpret_cast<UChar*>(u.data()), int32_t(u.size()), &ulen, s.data(), int32_t(s.size()), &st);
    if (U_FAILURE(st)) return sql_error("22021", "invalid byte sequence for encoding \"UTF8\"");
    std::u16string out(size_t(ulen) * 3 + 16, u'\0');
    int32_t olen = unorm2_normalize(n, reinterpret_cast<const UChar*>(u.data()), ulen, reinterpret_cast<UChar*>(out.data()), int32_t(out.size()), &st);
    if (st == U_BUFFER_OVERFLOW_ERROR) {
        st = U_ZERO_ERROR;
        out.assign(size_t(olen) + 1, u'\0');
        olen = unorm2_normalize(n, reinterpret_cast<const UChar*>(u.data()), ulen, reinterpret_cast<UChar*>(out.data()), int32_t(out.size()), &st);
    }
    if (U_FAILURE(st)) return sql_error("XX000", std::format("could not normalize: {}", u_errorName(st)));
    std::string r(size_t(olen) * 3 + 1, '\0');
    int32_t rlen = 0;
    u_strToUTF8(r.data(), int32_t(r.size()), &rlen, reinterpret_cast<const UChar*>(out.data()), olen, &st);
    r.resize(size_t(rlen));
    return r;
}

std::string collation_shown(uint16_t id)
{
    const auto& d = collation_desc(id);
    const bool plain = !d.name.empty() && std::ranges::all_of(d.name, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; });
    return plain ? d.name : "\"" + d.name + "\"";
}

namespace pgre_raw {

namespace {

constexpr uint32_t mask(UCharCategory c) { return U_MASK(c); }

// common/unicode_category.c's predicates (PostgreSQL's builtin provider),
// `posix` its POSIX-compatible forms (pg_c_utf8's).
bool u_digit(char32_t c, bool posix) { return posix ? c >= '0' && c <= '9' : u_charType(UChar32(c)) == U_DECIMAL_DIGIT_NUMBER; }
bool u_alpha(char32_t c) { return u_hasBinaryProperty(UChar32(c), UCHAR_ALPHABETIC); }
bool u_space(char32_t c) { return u_hasBinaryProperty(UChar32(c), UCHAR_WHITE_SPACE); }
bool u_graph(char32_t c)
{
    const uint32_t m = U_MASK(u_charType(UChar32(c)));
    return !(m & (mask(U_CONTROL_CHAR) | mask(U_SURROGATE) | mask(U_UNASSIGNED))) && !u_space(c);
}
bool u_print(char32_t c)
{
    const auto t = u_charType(UChar32(c));
    if (t == U_CONTROL_CHAR) return false;
    return u_graph(c) || c == '\t' || t == U_SPACE_SEPARATOR;
}
bool u_punct(char32_t c, bool posix)
{
    const uint32_t m = U_MASK(u_charType(UChar32(c)));
    const uint32_t p = U_GC_P_MASK;
    if (!posix) return m & p;
    if (u_alpha(c)) return false;
    return m & (p | U_GC_S_MASK);
}

}

bool ctype_is(int kind, int cls, char32_t c) noexcept
{
    const auto u = UChar32(c);
    if (kind == CtypeIcu) {
        // pg_locale_icu.c's methods.
        switch (cls) {
            case IsDigit: return u_isdigit(u);
            case IsAlpha: return u_isalpha(u);
            case IsAlnum: return u_isalnum(u);
            case IsUpper: return u_isupper(u);
            case IsLower: return u_islower(u);
            case IsGraph: return u_isgraph(u);
            case IsPrint: return u_isprint(u);
            case IsPunct: return u_ispunct(u);
            case IsSpace: return u_isspace(u);
            default: return false;
        }
    }
    const bool posix = kind != CtypeUnicode;   // pg_locale_builtin.c's !casemap_full
    switch (cls) {
        case IsDigit: return u_digit(c, posix);
        case IsAlpha: return u_alpha(c);
        case IsAlnum: return u_alpha(c) || u_digit(c, posix);
        case IsUpper: return u_hasBinaryProperty(u, UCHAR_UPPERCASE);
        case IsLower: return u_hasBinaryProperty(u, UCHAR_LOWERCASE);
        case IsGraph: return u_graph(c);
        case IsPrint: return u_print(c);
        case IsPunct: return u_punct(c, posix);
        case IsSpace: return u_space(c);
        default: return false;
    }
}

char32_t ctype_case(int, bool upper, char32_t c) noexcept
{
    // Unicode's simple mappings (unicode_uppercase_simple, u_toupper).
    return char32_t(upper ? u_toupper(UChar32(c)) : u_tolower(UChar32(c)));
}

}

}
