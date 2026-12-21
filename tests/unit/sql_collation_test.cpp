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

// G15 (docs/sql-pg-gaps-design.md): collations. The laws: a collation's order
// is collate_compare's (ICU's, ties by the bytes for a deterministic one); a
// nondeterministic collation's equality is collate_compare's 0 in grouping,
// DISTINCT, IN, LIKE and the substring searches; the derivation's errors are
// PostgreSQL's; CREATE / ALTER / DROP COLLATION's misuses fail in its words.

#include <memoria/sql/collation.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

Database open_db()
{
    auto db = Database::open();
    REQUIRE(db);
    return std::move(*db);
}

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
}

std::vector<std::vector<std::string>> rows(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(std::string(text) + ": " + to_string(st.error()));
    std::vector<std::vector<std::string>> r;
    while (true) {
        auto more = st->step();
        if (!more) FAIL(std::string(text) + ": " + to_string(more.error()));
        if (!*more) break;
        std::vector<std::string> line;
        for (size_t c = 0; c < st->column_count(); c++) line.push_back(format(st->column(c)).value_or("NULL"));
        r.push_back(std::move(line));
    }
    return r;
}

std::vector<std::string> column(Database& db, std::string_view text)
{
    std::vector<std::string> r;
    for (auto& l: rows(db, text)) r.push_back(std::move(l[0]));
    return r;
}

std::string state_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    return r ? std::string("none") : sqlstate(r.error());
}

// Random words of letters that differ by case and accents.
std::vector<std::string> words(uint32_t seed, size_t n)
{
    static const char* const letters[] = {"a", "A", "b", "B", "c", "\xC3\xA4", "\xC3\x84", "o", "\xC3\xB6", "e", "\xC3\xA9", "E"};
    std::mt19937 rng(seed);
    std::vector<std::string> r;
    for (size_t i = 0; i < n; i++) {
        std::string w;
        const size_t len = 1 + rng() % 4;
        for (size_t k = 0; k < len; k++) w += letters[rng() % std::size(letters)];
        r.push_back(std::move(w));
    }
    return r;
}

void fill(Database& db, const std::vector<std::string>& ws, std::string_view collation)
{
    exec(db, std::format("CREATE TABLE w (i int, x text COLLATE {})", collation));
    std::string ins = "INSERT INTO w VALUES ";
    for (size_t i = 0; i < ws.size(); i++) ins += std::format("{}({}, '{}')", i ? ", " : "", i, ws[i]);
    exec(db, ins);
}

uint16_t coll_id(std::string_view name)
{
    auto c = builtin_collation(name);
    REQUIRE(c);
    return *c;
}

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-coll-{}-{}.db", tag, ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ~TempFile()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

constexpr std::string_view CaseInsensitive =
    "CREATE COLLATION ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false)";

}

TEST_CASE("G15: ORDER BY under an ICU collation is collate_compare's order", "[sql][collation]")
{
    auto db = open_db();
    const auto ws = words(1, 120);
    fill(db, ws, "\"en-x-icu\"");
    auto expect = ws;
    const uint16_t en = coll_id("en-x-icu");
    std::ranges::stable_sort(expect, [&](const std::string& a, const std::string& b) { return collate_compare(en, a, b) < 0; });
    CHECK(column(db, "SELECT x FROM w ORDER BY x") == expect);
    // Its index: an equality's keys are bytes (deterministic); a range is a filter.
    exec(db, "CREATE INDEX ON w (x)");
    CHECK(column(db, "SELECT x FROM w ORDER BY x") == expect);
    std::vector<std::string> ge;
    for (const auto& w: expect) {
        if (collate_compare(en, w, "b") >= 0) ge.push_back(w);
    }
    CHECK(column(db, "SELECT x FROM w WHERE x >= 'b' ORDER BY x") == ge);
    // "C"'s: the bytes'.
    auto bytes = ws;
    std::ranges::stable_sort(bytes);
    CHECK(column(db, "SELECT x FROM w ORDER BY x COLLATE \"C\"") == bytes);
    // The law of the order: antisymmetric and transitive on the words.
    for (size_t i = 0; i + 2 < ws.size(); i += 3) {
        const int ab = collate_compare(en, ws[i], ws[i + 1]), ba = collate_compare(en, ws[i + 1], ws[i]);
        CHECK((ab > 0) - (ab < 0) == -((ba > 0) - (ba < 0)));
        if (ab <= 0 && collate_compare(en, ws[i + 1], ws[i + 2]) <= 0) CHECK(collate_compare(en, ws[i], ws[i + 2]) <= 0);
    }
}

TEST_CASE("G15b: a nondeterministic collation's equality groups, dedups and matches", "[sql][collation]")
{
    auto db = open_db();
    exec(db, CaseInsensitive);
    const auto ws = words(2, 150);
    fill(db, ws, "ci");
    // The classes of equal words under the collation.
    const auto rs = rows(db, "SELECT count(DISTINCT x), count(*) FROM (SELECT x FROM w GROUP BY x) g");
    // Case-insensitive, accent-sensitive (level 2): lower-cased words' classes.
    std::set<std::string> classes;
    for (const auto& w: ws) classes.insert(collate_case(coll_id("und-x-icu"), w, 'l'));
    CHECK(rs[0][0] == std::to_string(classes.size()));
    CHECK(rs[0][1] == std::to_string(classes.size()));
    CHECK(column(db, "SELECT count(*) FROM (SELECT DISTINCT x FROM w) d")[0] == std::to_string(classes.size()));
    CHECK(column(db, "SELECT count(*) FROM (SELECT x FROM w UNION SELECT x FROM w) u")[0] == std::to_string(classes.size()));
    // = and IN (a subquery's set) by the collation; an index is not used for them.
    exec(db, "CREATE INDEX ON w (x)");
    size_t eq = 0;
    for (const auto& w: ws) eq += collate_case(coll_id("und-x-icu"), w, 'l') == "ab";
    CHECK(column(db, "SELECT count(*) FROM w WHERE x = 'AB'")[0] == std::to_string(eq));
    CHECK(column(db, "SELECT count(*) FROM w WHERE x IN (SELECT 'aB'::text)")[0] == std::to_string(eq));
    CHECK(column(db, "SELECT count(*) FROM w WHERE x COLLATE ci IN (SELECT 'aB'::text COLLATE \"C\")")[0] == std::to_string(eq));
    // A join's equality.
    exec(db, "CREATE TABLE v (y text COLLATE ci)");
    exec(db, "INSERT INTO v VALUES ('AB')");
    CHECK(column(db, "SELECT count(*) FROM w JOIN v ON x = y")[0] == std::to_string(eq));
}

TEST_CASE("G15b: LIKE and the substring searches under a nondeterministic collation", "[sql][collation]")
{
    auto db = open_db();
    exec(db, CaseInsensitive);
    exec(db, "CREATE COLLATION ia (provider = icu, locale = 'und-u-ks-level1', deterministic = false)");
    CHECK(rows(db, "SELECT 'xAbCx' LIKE '%abc%' COLLATE ci, 'AB' LIKE 'a_' COLLATE ci, 'AB' LIKE 'a\\b' COLLATE ci, 'ab' LIKE 'ac' COLLATE ci")[0]
          == std::vector<std::string>{"t", "t", "t", "f"});
    // A pattern's literal run matches a substring of another length (PostgreSQL's example).
    CHECK(column(db, "SELECT U&'\\0061\\0308bc' LIKE U&'\\00E4_c' COLLATE ia")[0] == "t");
    CHECK(rows(db, "SELECT replace('testX' COLLATE ci, 'x', 'er'), split_part('aXbxc' COLLATE ci, 'x', 2), strpos('abcABC' COLLATE ci, 'C'),"
                   " string_to_array('ABC,DEF' COLLATE ci, ',', 'abc')::text")[0]
          == std::vector<std::string>{"tester", "b", "3", "{NULL,DEF}"});
    CHECK(state_of(db, "SELECT 'a' ILIKE 'A' COLLATE ci") == "0A000");
    CHECK(state_of(db, "SELECT starts_with('ab' COLLATE ci, 'A')") == "0A000");
    CHECK(state_of(db, "SELECT 'ab' ~ 'A' COLLATE ci") == "0A000");
    CHECK(column(db, "SELECT array_sort('{b,A,a,B}'::text[] COLLATE ci)::text")[0] == "{A,a,b,B}");
}

TEST_CASE("G15b: keys of a nondeterministic collation", "[sql][collation]")
{
    auto db = open_db();
    exec(db, CaseInsensitive);
    // A unique key compares bytes: refused, in the user's terms.
    CHECK(state_of(db, "CREATE TABLE u (x text COLLATE ci PRIMARY KEY)") == "0A000");
    exec(db, "CREATE TABLE u (x text COLLATE ci)");
    CHECK(state_of(db, "CREATE UNIQUE INDEX ON u (x)") == "0A000");
    CHECK(state_of(db, "CREATE UNIQUE INDEX ON u ((x || '') COLLATE ci)") == "0A000");
    CHECK(state_of(db, "CREATE INDEX ON u (x text_pattern_ops)") == "0A000");
    exec(db, "CREATE UNIQUE INDEX ON u (lower(x) COLLATE \"C\")");
    // A foreign key's collations: the same when either is nondeterministic.
    exec(db, "CREATE TABLE p (x text PRIMARY KEY)");
    CHECK(state_of(db, "CREATE TABLE f (x text COLLATE ci REFERENCES p (x))") == "42804");
}

TEST_CASE("G15: the case mappings and regular expressions follow the collation", "[sql][collation]")
{
    auto db = open_db();
    CHECK(rows(db, "SELECT upper('i' COLLATE \"tr-x-icu\"), upper('i' COLLATE \"en-x-icu\"), lower('I' COLLATE \"tr-x-icu\")")[0]
          == std::vector<std::string>{"\xC4\xB0", "I", "\xC4\xB1"});
    CHECK(rows(db, "SELECT upper('\xC3\x9F' COLLATE pg_unicode_fast), upper('\xC3\x9F' COLLATE pg_c_utf8), casefold('\xC3\x9F' COLLATE pg_unicode_fast)")[0]
          == std::vector<std::string>{"SS", "\xC3\x9F", "ss"});
    // \d: Unicode's digits under pg_unicode_fast, ASCII's under pg_c_utf8.
    CHECK(rows(db, "SELECT U&'\\0D67' ~ '\\d' COLLATE pg_unicode_fast, U&'\\0D67' ~ '\\d' COLLATE pg_c_utf8")[0]
          == std::vector<std::string>{"t", "f"});
    CHECK(column(db, "SELECT 'I' ILIKE '\xC4\xB1' COLLATE \"tr-x-icu\"")[0] == "t");
    CHECK(column(db, "SELECT normalize(U&'\\0061\\0308', nfc) = U&'\\00E4'")[0] == "t");
}

TEST_CASE("G15: U& strings", "[sql][collation]")
{
    auto db = open_db();
    CHECK(rows(db, "SELECT U&'d\\0061t\\+000061', U&'\\D83D\\DE00' = U&'\\+01F600', U&'a''b\\\\c'")[0]
          == std::vector<std::string>{"data", "t", "a'b\\c"});
    CHECK(state_of(db, "SELECT U&'\\00'") == "42601");
    CHECK(state_of(db, "SELECT U&'\\D83D'") == "42601");
}

TEST_CASE("G15: the derivation's errors are PostgreSQL's", "[sql][collation]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE t (a text COLLATE \"C\", b text COLLATE \"en-x-icu\")");
    exec(db, "INSERT INTO t VALUES ('b', 'a')");   // (a comparison fails where it runs)
    CHECK(state_of(db, "SELECT a < b FROM t") == "42P22");
    CHECK(state_of(db, "SELECT a FROM t ORDER BY a || b") == "42P21");
    CHECK(state_of(db, "SELECT a COLLATE \"C\" < b COLLATE \"POSIX\" FROM t") == "42P21");
    CHECK(state_of(db, "SELECT 1 COLLATE \"C\"") == "42804");
    CHECK(state_of(db, "SELECT 'a' COLLATE nonesuch") == "42704");
    CHECK(column(db, "SELECT a < b COLLATE \"C\" FROM t")[0] == "f");
    CHECK(column(db, "SELECT collation for (a || 'x') FROM t")[0] == "\"C\"");
    CHECK(column(db, "SELECT collation for (b) FROM t")[0] == "\"en-x-icu\"");
}

TEST_CASE("G15: CREATE, ALTER, COMMENT and DROP COLLATION", "[sql][collation]")
{
    auto db = open_db();
    exec(db, "CREATE COLLATION mine (provider = icu, locale = 'sv-SE')");
    CHECK(rows(db, "SELECT collprovider, colllocale, collisdeterministic FROM pg_collation WHERE collname = 'mine'")
          == std::vector<std::vector<std::string>>{{"i", "sv-SE", "t"}});
    CHECK(column(db, "SELECT x FROM (VALUES ('\xC3\xA4'), ('z'), ('a')) v(x) ORDER BY x COLLATE mine")
          == std::vector<std::string>{"a", "z", "\xC3\xA4"});
    CHECK(state_of(db, "CREATE COLLATION mine FROM \"C\"") == "42710");
    exec(db, "CREATE COLLATION IF NOT EXISTS mine FROM \"C\"");
    CHECK(state_of(db, "CREATE COLLATION x1 (bogus = 'a')") == "42601");
    CHECK(state_of(db, "CREATE COLLATION x2 (provider = nope, locale = 'C')") == "42P17");
    CHECK(state_of(db, "CREATE COLLATION x3 (provider = builtin, locale = 'en_US')") == "42809");
    CHECK(state_of(db, "CREATE COLLATION x4 FROM \"default\"") == "42P17");
    CHECK(state_of(db, "CREATE COLLATION x5 (locale = 'C', deterministic = false)") == "0A000");
    CHECK(state_of(db, "CREATE COLLATION x6 (provider = icu, locale = '', rules = '!!wrong!!')") != "none");
    exec(db, "COMMENT ON COLLATION mine IS 'Swedish'");
    CHECK(column(db, "SELECT obj_description(oid, 'pg_collation') FROM pg_collation WHERE collname = 'mine'")[0] == "Swedish");
    exec(db, "CREATE TABLE s (x text COLLATE mine)");
    CHECK(state_of(db, "DROP COLLATION mine") == "2BP01");
    CHECK(state_of(db, "ALTER COLLATION mine RENAME TO yours") == "0A000");
    CHECK(state_of(db, "DROP COLLATION \"C\"") == "2BP01");
    exec(db, "DROP TABLE s");
    exec(db, "ALTER COLLATION mine RENAME TO yours");
    exec(db, "ALTER COLLATION yours REFRESH VERSION");
    exec(db, "DROP COLLATION yours");
    exec(db, "DROP COLLATION IF EXISTS yours");
    CHECK(state_of(db, "DROP COLLATION yours") == "42704");
}

TEST_CASE("G15: user collations and the columns of them survive a reopen", "[sql][collation]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(kind == StoreKind::oltp ? "oltp" : "mem");
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            exec(*db, CaseInsensitive);
            exec(*db, "CREATE SCHEMA s");
            exec(*db, "CREATE COLLATION s.sv (provider = icu, locale = 'sv-SE')");
            exec(*db, "CREATE TABLE t (x text COLLATE ci, y text COLLATE s.sv)");
            exec(*db, "INSERT INTO t VALUES ('ab', '\xC3\xA4'), ('AB', 'z'), ('b', 'a')");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            CHECK(column(*db, "SELECT count(DISTINCT x) FROM t")[0] == "2");
            CHECK(column(*db, "SELECT y FROM t ORDER BY y") == std::vector<std::string>{"a", "z", "\xC3\xA4"});
            CHECK(rows(*db, "SELECT collname, collnamespace::regnamespace::text FROM pg_collation WHERE collname IN ('ci', 'sv') ORDER BY 1")
                  == std::vector<std::vector<std::string>>{{"ci", "public"}, {"sv", "s"}});
            CHECK(state_of(*db, "DROP COLLATION s.sv") == "2BP01");
            REQUIRE(db->close());
        }
    }
}
