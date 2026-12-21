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

// Polymorphic functions and VARIADIC, F7 (docs/sql-functions-design.md 8.7): a
// reopen of a memory and an OLTP file store keeps polymorphic and VARIADIC
// signatures (their identity, pg_proc's pseudo-types); one statement calls a
// function at several types (each specialization's compiled statements its
// own); the errors' messages. PostgreSQL's behaviour of the rest:
// tests/pgdiff/inputs/functions_polymorphic.sql, polymorphism.sql.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <string>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
}

std::string rows(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) FAIL(std::string(sql) + ": " + to_string(st.error()));
    std::string out;
    while (true) {
        auto r = st->step();
        if (!r) FAIL(std::string(sql) + ": " + to_string(r.error()));
        if (!*r) break;
        std::string line;
        for (size_t i = 0; i < st->column_count(); i++) {
            auto t = format(st->column(i));
            line += (i ? "|" : "") + (t ? std::string(*t) : std::string("null"));
        }
        out += (out.empty() ? "" : "\n") + line;
    }
    return out;
}

// A statement's notices: "SEVERITY: message", a line each (its context after '@').
std::string notices(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) FAIL(std::string(sql) + ": " + to_string(st.error()));
    while (true) {
        auto r = st->step();
        if (!r) FAIL(std::string(sql) + ": " + to_string(r.error()));
        if (!*r) break;
    }
    std::string out;
    for (const auto& n: st->notices()) {
        out += (out.empty() ? "" : "\n") + n.severity + ": " + n.message;
        if (!n.detail.empty()) out += " [" + n.detail + "]";
        if (!n.hint.empty()) out += " {" + n.hint + "}";
    }
    return out;
}

std::string error_of(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    if (r) return "none";
    std::string s = sqlstate(r.error()) + ": " + sql_message(r.error());
    if (auto d = sql_detail(r.error()); !d.empty()) s += "\nDETAIL: " + d;
    if (auto h = sql_hint(r.error()); !h.empty()) s += "\nHINT: " + h;
    if (auto c = sql_context(r.error()); !c.empty()) s += "\nCONTEXT: " + c;
    return s;
}

int position_of(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    return r ? -1 : sql_position(r.error());
}

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-poly-{}-{}.db", tag, ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ~TempFile()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

}


namespace {

const char* const Setup[] = {
    "CREATE FUNCTION first_of(a anyarray) RETURNS anyelement LANGUAGE sql AS 'SELECT a[1]'",
    "CREATE FUNCTION first_of(a anycompatible, b anycompatible) RETURNS anycompatible LANGUAGE sql AS 'SELECT a'",
    R"(CREATE FUNCTION twice(x anyelement) RETURNS anyarray LANGUAGE plpgsql AS $$
        DECLARE y x%TYPE := x;
        BEGIN RETURN array[x, y]; END $$)",
    "CREATE FUNCTION total(VARIADIC xs numeric[]) RETURNS numeric LANGUAGE sql AS 'SELECT sum(x) FROM unnest(xs) x'",
};

}

TEST_CASE("polymorphic functions: a reopen of a file store", "[sql][fn][poly]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(kind == StoreKind::oltp ? "oltp" : "mem");
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            for (const char* s: Setup) exec(*db, s);
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            CHECK(rows(*db, "SELECT first_of(array[3, 4]), first_of(array['x']), first_of(1, 2.5)") == "3|x|1");
            CHECK(rows(*db, "SELECT twice(1), twice('a'::text), twice(2.5), twice(true)") == "{1,1}|{a,a}|{2.5,2.5}|{t,t}");
            CHECK(rows(*db, "SELECT total(1, 2.5, 3), total(VARIADIC array[1.5])") == "6.5|1.5");
            CHECK(rows(*db, "SELECT pg_get_function_arguments(oid), prorettype::regtype, provariadic::regtype FROM pg_proc "
                            "WHERE proname IN ('first_of', 'total') ORDER BY pronargs, 1")
                  == "VARIADIC xs numeric[]|numeric|numeric\na anyarray|anyelement|-\na anycompatible, b anycompatible|anycompatible|-");
            // Dropped by its pseudo-types' names; the other of the name stays.
            exec(*db, "DROP FUNCTION first_of(anyarray)");
            exec(*db, "DROP FUNCTION total(VARIADIC numeric[])");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            CHECK(rows(*db, "SELECT proname FROM pg_proc WHERE proname IN ('first_of', 'total', 'twice') ORDER BY 1") == "first_of\ntwice");
            CHECK(rows(*db, "SELECT first_of('a', 'b')") == "a");
        }
    }
}

TEST_CASE("polymorphic functions: the errors' messages", "[sql][fn][poly]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    for (const char* s: Setup) exec(db, s);
    CHECK(error_of(db, "SELECT twice('x')") == "42804: could not determine polymorphic type because input has type unknown");
    CHECK(error_of(db, "SELECT first_of(1)").starts_with("42883: function first_of(integer) does not exist"));
    CHECK(error_of(db, "SELECT first_of(1, 'x'::text)").starts_with("42883: function first_of(integer, text) does not exist"));
    CHECK(error_of(db, "SELECT total()").starts_with("42883: function total() does not exist"));
    CHECK(error_of(db, "SELECT total(xs => array[1])")
          == "42883: function total(xs => integer[]) does not exist\nHINT: This call would be correct if the variadic array were labeled "
             "VARIADIC and placed last.");
    CHECK(error_of(db, "CREATE FUNCTION r() RETURNS anyelement LANGUAGE sql AS 'SELECT 1'")
          == "42P13: cannot determine result data type\nDETAIL: A result of type anyelement requires at least one input of type anyelement, "
             "anyarray, anynonarray, anyenum, anyrange, or anymultirange.");
    CHECK(error_of(db, "CREATE FUNCTION r(a int) RETURNS anycompatiblearray LANGUAGE sql AS 'SELECT 1'").starts_with(
          "42P13: cannot determine result data type\nDETAIL: A result of type anycompatiblearray requires at least one input of type anycompatible"));
    CHECK(error_of(db, "CREATE FUNCTION r(VARIADIC a int) RETURNS int LANGUAGE sql AS 'SELECT 1'") == "42P13: VARIADIC parameter must be an array");
    CHECK(error_of(db, "CREATE FUNCTION r(VARIADIC a int[], b int) RETURNS int LANGUAGE sql AS 'SELECT 1'")
          == "42P13: VARIADIC parameter must be the last input parameter");
    CHECK(position_of(db, "CREATE FUNCTION r(VARIADIC a int[], b int) RETURNS int LANGUAGE sql AS 'SELECT 1'") == 37);
    CHECK(error_of(db, "CREATE FUNCTION r(a anyelement) RETURNS int LANGUAGE plpgsql AS $$ DECLARE v anyelement; BEGIN RETURN 1; END $$")
          == "0A000: variable \"v\" has pseudo-type anyelement\nCONTEXT: compilation of PL/pgSQL function \"r\" near line 1");
    CHECK(error_of(db, "CREATE FUNCTION r(a \"any\") RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN 1; END $$")
          == "0A000: PL/pgSQL functions cannot accept type \"any\"");
    // G14: anyrange is taken; its result needs a range's input.
    CHECK(error_of(db, "CREATE FUNCTION r(a anyelement) RETURNS anyrange LANGUAGE sql AS 'SELECT NULL'")
          == "42P13: cannot determine result data type\nDETAIL: A result of type anyrange requires at least one input of type anyrange or anymultirange.");
    CHECK(error_of(db, "CREATE FUNCTION r(a anyelement) RETURNS anyelement RETURN a")
          == "42P13: SQL function with unquoted function body cannot have polymorphic arguments");
}
