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

// The port of PostgreSQL's regular expressions (docs/sql-regex-design.md, 4):
// PostgreSQL's own corpus, src/test/modules/test_regex (from Tcl's reg.test),
// its expected output the law. test_regex() is test_regex.c's, ported here
// over the port's raw interface; its arguments are evaluated by the engine.

#include "../../dsl-engine/sql/lib/pg_regex_raw.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>
#include <memoria/fibers/fiber.hpp>

#include <cctype>
#include <cstdio>
#include <format>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;
namespace raw = memoria::sql::pgre_raw;

namespace {

std::u32string decode(std::string_view s)
{
    std::u32string out;
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        char32_t cp;
        size_t n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
        else { cp = c & 0x07; n = 4; }
        for (size_t k = 1; k < n && i + k < s.size(); k++) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        out.push_back(cp);
        i += n;
    }
    return out;
}

std::string encode(std::u32string_view s)
{
    std::string out;
    for (char32_t c: s) {
        if (c < 0x80) out.push_back(char(c));
        else if (c < 0x800) { out.push_back(char(0xC0 | (c >> 6))); out.push_back(char(0x80 | (c & 0x3F))); }
        else if (c < 0x10000) {
            out.push_back(char(0xE0 | (c >> 12))); out.push_back(char(0x80 | ((c >> 6) & 0x3F))); out.push_back(char(0x80 | (c & 0x3F)));
        }
        else {
            out.push_back(char(0xF0 | (c >> 18))); out.push_back(char(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(char(0x80 | ((c >> 6) & 0x3F))); out.push_back(char(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

// array_out's text of a text[] (std::nullopt: NULL).
std::string array_text(const std::vector<std::optional<std::string>>& elems)
{
    std::string r = "{";
    for (size_t i = 0; i < elems.size(); i++) {
        if (i) r += ',';
        if (!elems[i]) {
            r += "NULL";
            continue;
        }
        const auto& e = *elems[i];
        bool quote = e.empty();
        std::string lower;
        for (char c: e) lower += char(std::tolower(static_cast<unsigned char>(c)));
        if (lower == "null") quote = true;
        for (char c: e) {
            if (c == '"' || c == '\\' || c == '{' || c == '}' || c == ',' || std::isspace(static_cast<unsigned char>(c))) quote = true;
        }
        if (!quote) {
            r += e;
            continue;
        }
        r += '"';
        for (char c: e) {
            if (c == '"' || c == '\\') r += '\\';
            r += c;
        }
        r += '"';
    }
    return r + "}";
}

struct Flags {
    int cflags = raw::ADVANCED;
    int eflags = 0;
    long info = 0;
    bool glob = false, indices = false, partial = false;
};

// test_regex.c's parse_test_flags; an unknown option: its error.
std::optional<std::string> parse_flags(std::string_view opts, Flags& f)
{
    for (char c: opts) {
        switch (c) {
            case '-': case '*': break;
            case '!': f.partial = true; break;
            case '0': f.indices = true; break;
            case 'g': f.glob = true; break;
            case 'i': f.cflags |= raw::ICASE; break;
            case 'n': f.cflags |= raw::NEWLINE; break;
            case 'p': f.cflags |= raw::NLSTOP; f.cflags &= ~raw::NLANCH; break;
            case 'w': f.cflags &= ~raw::NLSTOP; f.cflags |= raw::NLANCH; break;
            case 'x': f.cflags |= raw::EXPANDED; break;
            case 'a': f.cflags |= raw::ADVF; break;
            case 'b': f.cflags &= ~raw::ADVANCED; break;
            case 'c': f.cflags |= raw::EXPECT; f.partial = true; f.indices = true; break;
            case 'e': f.cflags &= ~raw::ADVANCED; f.cflags |= raw::EXTENDED; break;
            case 'q': f.cflags &= ~raw::ADVANCED; f.cflags |= raw::QUOTE; break;
            case 'o': f.cflags |= raw::NOSUB; break;
            case 's': f.cflags |= raw::BOSONLY; break;
            case '+': f.cflags |= raw::FAKE; break;
            case ',': f.cflags |= raw::PROGRESS; break;
            case '.': f.cflags |= raw::DUMP; break;
            case ':': f.eflags |= raw::MTRACE; break;
            case ';': f.eflags |= raw::FTRACE; break;
            case '^': f.eflags |= raw::NOTBOL; break;
            case '$': f.eflags |= raw::NOTEOL; break;
            case 't': f.cflags |= raw::EXPECT; break;
            case '%': f.eflags |= raw::SMALL; break;
            case 'A': f.info |= raw::UBSALNUM; break;
            case 'B': f.info |= raw::UBRACES; break;
            case 'E': f.info |= raw::UBBS; break;
            case 'H': f.info |= raw::ULOOKAROUND; break;
            case 'I': f.info |= raw::UIMPOSSIBLE; break;
            case 'L': f.info |= raw::ULOCALE; break;
            case 'M': f.info |= raw::UUNPORT; break;
            case 'N': f.info |= raw::UEMPTYMATCH; break;
            case 'P': f.info |= raw::UNONPOSIX; break;
            case 'Q': f.info |= raw::UBOUNDS; break;
            case 'R': f.info |= raw::UBACKREF; break;
            case 'S': f.info |= raw::UUNSPEC; break;
            case 'T': f.info |= raw::USHORTEST; break;
            case 'U': f.info |= raw::UPBOTCH; break;
            default: return std::format("invalid regular expression test option: \"{}\"", c);
        }
    }
    return std::nullopt;
}

// test_regex(pattern, string, flags)'s rows, or its error's message.
struct Result {
    std::vector<std::string> rows;
    std::string error;
};

Result test_regex(std::string_view pattern, std::string_view string, std::string_view opts)
{
    Result res;
    Flags f;
    if (auto e = parse_flags(opts, f)) {
        res.error = *e;
        return res;
    }
    const auto wp = decode(pattern);
    raw::Regex* re = nullptr;
    if (const int rc = raw::compile(wp.data(), wp.size(), f.cflags, raw::CtypeC, re); rc != raw::OKAY) {
        res.error = "invalid regular expression: " + raw::error_text(rc, nullptr);
        return res;
    }
    // build_test_info_result
    static constexpr std::pair<long, const char*> names[] = {
        {raw::UBACKREF, "REG_UBACKREF"},       {raw::ULOOKAROUND, "REG_ULOOKAROUND"}, {raw::UBOUNDS, "REG_UBOUNDS"},
        {raw::UBRACES, "REG_UBRACES"},         {raw::UBSALNUM, "REG_UBSALNUM"},       {raw::UPBOTCH, "REG_UPBOTCH"},
        {raw::UBBS, "REG_UBBS"},               {raw::UNONPOSIX, "REG_UNONPOSIX"},     {raw::UUNSPEC, "REG_UUNSPEC"},
        {raw::UUNPORT, "REG_UUNPORT"},         {raw::ULOCALE, "REG_ULOCALE"},         {raw::UEMPTYMATCH, "REG_UEMPTYMATCH"},
        {raw::UIMPOSSIBLE, "REG_UIMPOSSIBLE"}, {raw::USHORTEST, "REG_USHORTEST"},
    };
    std::vector<std::optional<std::string>> info{std::to_string(raw::groups(*re))};
    for (auto [bit, name]: names) {
        const bool has = (raw::info(*re) & bit) != 0, want = (f.info & bit) != 0;
        if (has) info.push_back(want ? std::string(name) : std::format("unexpected {}!", name));
        else if (want) info.push_back(std::format("missing {}!", name));
    }
    res.rows.push_back(array_text(info));

    // setup_test_matches
    const auto ws = decode(string);
    const size_t npatterns = raw::groups(*re) > 0 ? raw::groups(*re) + 1 : 1;
    std::vector<raw::Span> pmatch(npatterns);
    std::vector<std::vector<raw::Span>> matches;
    raw::Span extend{-1, -1};
    size_t start = 0;
    while (true) {
        for (auto& p: pmatch) p = {-1, -1};
        const int rc = raw::exec(*re, ws.data(), ws.size(), start, npatterns, pmatch.data(), f.eflags, &extend);
        if (rc != raw::OKAY && rc != raw::NOMATCH) {
            res.rows.clear();
            res.error = "regular expression failed: " + raw::error_text(rc, re);
            raw::release(re);
            return res;
        }
        if (rc != raw::OKAY) break;
        matches.push_back(pmatch);
        if (!f.glob) break;
        start = size_t(pmatch[0].eo);
        if (pmatch[0].so == pmatch[0].eo) start++;
        if (start > ws.size()) break;
    }
    if (matches.empty() && f.partial && f.indices) {
        std::vector<raw::Span> m(npatterns, raw::Span{-1, -1});
        m[0] = extend;
        matches.push_back(m);
    }
    // build_test_match_result
    for (const auto& m: matches) {
        std::vector<std::optional<std::string>> elems;
        for (const auto& [so, eo]: m) {
            if (f.indices) elems.push_back(std::format("{} {}", so, so < 0 ? eo : eo - 1));
            else if (so < 0 || eo < 0) elems.push_back(std::nullopt);
            else elems.push_back(encode(std::u32string_view(ws).substr(size_t(so), size_t(eo - so))));
        }
        if (f.indices && (f.cflags & raw::EXPECT)) {
            elems.push_back(std::format("{} {}", extend.so, extend.so < 0 ? extend.eo : extend.eo - 1));
        }
        res.rows.push_back(array_text(elems));
    }
    raw::release(re);
    return res;
}

std::string rstrip(std::string s)
{
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    return s;
}

// A value as psql shows it (pg_wcsformat): a tab to the next column of 8, a
// control character as \xNN, \r as \r; its lines' trailing blanks dropped
// (psql pads them).
std::string shown(const std::string& v)
{
    std::string r, line;
    std::istringstream in(v);
    bool first = true;
    while (std::getline(in, line)) {
        std::string out;
        size_t col = 0;
        for (char c: line) {
            if (c == '\t') {
                do {
                    out += ' ';
                    col++;
                } while (col % 8);
            }
            else if (c == '\r') {
                out += "\\r";
                col += 2;
            }
            else if ((static_cast<unsigned char>(c) < 0x20) || c == 0x7F) {
                out += std::format("\\x{:02X}", static_cast<unsigned char>(c));
                col += 4;
            }
            else {
                out += c;
                if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) col++;
            }
        }
        r += (first ? "" : "\n") + rstrip(out);
        first = false;
    }
    if (!v.empty() && v.back() == '\n') r += "\n";
    return r;
}

}

TEST_CASE("PostgreSQL's test_regex corpus", "[sql][regex]")
{
    std::ifstream in(std::string(MEMORIA_UNIT_DATA_DIR) + "/pg_regex/test_regex.out");
    REQUIRE(in);
    std::vector<std::string> lines;
    for (std::string l; std::getline(in, l);) lines.push_back(l);

    auto db = Database::open();
    REQUIRE(db);

    size_t cases = 0, failed = 0;
    for (size_t i = 0; i < lines.size(); i++) {
        if (!lines[i].starts_with("select * from test_regex(")) continue;
        // The statement, to its line ending in ");".
        std::string stmt = lines[i];
        while (!rstrip(stmt).ends_with(");") && i + 1 < lines.size()) stmt += "\n" + lines[++i];
        const size_t open = stmt.find('(');
        const std::string args = rstrip(stmt).substr(open + 1, rstrip(stmt).size() - open - 3);
        auto st = db->prepare("SELECT " + args);
        REQUIRE(st);
        auto more = st->step();
        REQUIRE(more);
        REQUIRE(*more);
        const auto p = format(st->column(0)), s = format(st->column(1)), o = format(st->column(2));
        REQUIRE((p && s && o));

        // The expected: an ERROR line, or the rows between the header and "(N rows)".
        Result want;
        size_t j = i + 1;
        if (j < lines.size() && lines[j].starts_with("ERROR:  ")) {
            want.error = lines[j].substr(8);
        }
        else {
            REQUIRE(j + 1 < lines.size());
            j += 2;   // " test_regex ", "------------"
            std::string value;
            for (; j < lines.size() && !lines[j].starts_with("("); j++) {
                std::string l = lines[j].starts_with(" ") ? lines[j].substr(1) : lines[j];
                const std::string r = rstrip(l);
                if (r.ends_with("+")) {
                    value += rstrip(r.substr(0, r.size() - 1)) + "\n";
                    continue;
                }
                value += r;
                want.rows.push_back(std::move(value));
                value.clear();
            }
        }
        cases++;
        const Result got = test_regex(*p, *s, *o);
        std::vector<std::string> got_rows;
        for (const auto& r: got.rows) got_rows.push_back(shown(r));
        if (got.error != want.error || got_rows != want.rows) {
            failed++;
            std::string g, w;
            for (const auto& r: got_rows) g += "\n    " + r;
            for (const auto& r: want.rows) w += "\n    " + r;
            std::fprintf(stderr, "%s\n", std::format("{}\n  got: {}{}\n  want: {}{}", stmt, got.error, g, want.error, w).c_str());
        }
    }
    INFO(std::format("{} of {} cases differ", failed, cases));
    CHECK(cases == 669);   // every case the corpus runs (the rest are commented out in it)
    CHECK(failed == 0);
}

TEST_CASE("A regex's long match ends with its statement's interrupt", "[sql][regex]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("SET statement_timeout = '100ms'"));
    // The regex primality test: a back-reference's quadratic dissection.
    auto r = db->exec("SELECT repeat('a', 40009) ~ '^(aa+)\\1+$'");
    REQUIRE_FALSE(r);
    CHECK(sqlstate(r.error()) == "57014");
    // The next statement runs (the port's state reset).
    REQUIRE(db->exec("SELECT 'ab' ~ '^(a)b$'"));
}

// P-R1 (docs/parallelism-review.md): with statements yielding (P6), two long
// regex matches of one thread interleave; each polls its own statement's
// interrupt (the regex engine's thread-local statement was the last one's: a
// cancel of the first went unseen, its end left the other unpolled).
TEST_CASE("Two regex matches of one thread's fibers each see their own interrupt (P-R1)", "[sql][regex]")
{
    struct Slice {
        Slice() { set_statement_slice(std::chrono::microseconds(50)); }
        ~Slice() { set_statement_slice(std::chrono::microseconds(0)); }
    } slice;
    auto db = Database::open();
    REQUIRE(db);
    auto a = db->session();
    auto b = db->session();
    const auto slow = "SELECT repeat('a', 40009) ~ '^(aa+)\\1+$'";
    std::optional<Expected<void>> ra;
    std::string rb_state = "none";
    bool b_done = false;
    fibers::fiber fa([&] { ra.emplace(a.exec(slow)); });
    fibers::fiber fb([&] {
        // b runs its match beside a's, both yielding; b is bounded by its own
        // timeout, a by a cancel asked while b runs.
        REQUIRE(b.exec("SET statement_timeout = '300ms'"));
        auto r = b.exec(slow);
        rb_state = r ? std::string("ok") : std::string(sqlstate(r.error())) + " " + sql_message(r.error());
        b_done = true;
    });
    fibers::fiber canceller([&] {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
        while (std::chrono::steady_clock::now() < end) fibers::this_fiber::yield();
        a.interrupt()->request();
    });
    canceller.join();
    fa.join();
    fb.join();
    REQUIRE(ra);
    REQUIRE_FALSE(*ra);
    CHECK(sqlstate(ra->error()) == "57014");
    CHECK(sql_message(ra->error()) == "canceling statement due to user request");
    CHECK(rb_state == "57014 canceling statement due to statement timeout");
    CHECK(b_done);
    // Both sessions run their next statements.
    CHECK(a.exec("SELECT 'ab' ~ '^(a)b$'"));
    CHECK(b.exec("SELECT 'ab' ~ '^(a)b$'"));
}

// P-R1: a match suspended in its yield keeps its subject and its regex while
// another statement of the thread matches other texts and compiles more
// patterns than the cache holds (the thread's subject buffer was overwritten,
// the evicted regex freed under the match).
TEST_CASE("A regex match suspended in its yield keeps its text and regex (P-R1)", "[sql][regex]")
{
    struct Slice {
        Slice() { set_statement_slice(std::chrono::microseconds(20)); }
        ~Slice() { set_statement_slice(std::chrono::microseconds(0)); }
    } slice;
    auto db = Database::open();
    REQUIRE(db);
    auto a = db->session();
    auto b = db->session();
    // 3001 is prime: the back-reference dissection finds no factor (false);
    // 3003 is not (true).
    std::vector<std::string> got;
    std::string error;
    fibers::fiber fa([&] {
        for (int n: {3001, 3003}) {
            auto st = a.prepare(std::format("SELECT repeat('a', {}) ~ '^(aa+)\\1+$'", n));
            if (!st) { error = to_string(st.error()); return; }
            auto r = st->step();
            if (!r || !*r) { error = r ? "no row" : to_string(r.error()); return; }
            got.push_back(st->column(0).b ? "t" : "f");
        }
    });
    fibers::fiber fb([&] {
        for (int i = 0; i < 30; i++) {
            auto r = b.exec(std::format("SELECT count(*) FROM generate_series(1, 40) g WHERE repeat('b', 5000 + {} * 1000) ~ ('b{{' || g || '}}c')", i));
            if (!r) { error = to_string(r.error()); return; }
            fibers::this_fiber::yield();
        }
    });
    fa.join();
    fb.join();
    INFO(error);
    CHECK(error.empty());
    CHECK(got == std::vector<std::string>{"f", "t"});
}
