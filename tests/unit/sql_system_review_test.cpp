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

// Series 9 of the adversarial review (docs/system-review.md): the defects it
// found in the SQL engine, each a case here.

#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/scheduler.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <thread>

using namespace memoria;
using namespace memoria::sql;

namespace {

std::string repeat(std::string_view s, int n)
{
    std::string r;
    r.reserve(s.size() * size_t(n));
    for (int i = 0; i < n; i++) r += s;
    return r;
}

// The first row's first column, or the error's SQL state.
std::string run(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) return "error " + sqlstate(st.error());
    auto more = st->step();
    if (!more) return "error " + sqlstate(more.error());
    if (!*more) return "no rows";
    return format(st->column(0)).value_or("NULL");
}

// The nesting that fits: a sanitizer's frames are four to five times larger
// (docs/system-review.md X-R10), its build takes less.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr int Fits = 10, FitsSmall = 1;
#else
constexpr int Fits = 100, FitsSmall = 5;
#endif

}

TEST_CASE("X-R10: nesting the parser and the lowering did not count is 54001, not a crash", "[sql][system-review]")
{
    auto db = Database::open();
    REQUIRE(db);
    // CASE ... END without a parenthesis: no level counted, 3000 overflowed
    // the parser's recursion (a server fiber's 8 MiB).
    CHECK(run(*db, "SELECT " + repeat("CASE WHEN true THEN ", 3000) + "1" + repeat(" END", 3000)) == "error 54001");
    // 199 CASEs, each with a parenthesis: under the count, 49 kB a level.
    CHECK(run(*db, "SELECT " + repeat("CASE WHEN true THEN (", 199) + "1" + repeat(") END", 199)) == "error 54001");
    // A chain of UNIONs: the lowering's recursion over set operations.
    CHECK(run(*db, "SELECT 1" + repeat(" UNION SELECT 1", 20000)) == "error 54001");
    // What fits is taken, and the session goes on.
    CHECK(run(*db, "SELECT " + repeat("CASE WHEN true THEN ", Fits / 3) + "7" + repeat(" END", Fits / 3)) == "7");
    CHECK(run(*db, "SELECT " + repeat("(", Fits) + "1" + repeat(")", Fits)) == "1");
    CHECK(run(*db, "SELECT count(*) FROM (SELECT 1" + repeat(" UNION ALL SELECT 1", 2 * Fits) + ") t") == std::to_string(2 * Fits + 1));
}

TEST_CASE("X-R10: a statement on a small stack: its end, not MaxStackDepth, bounds the recursion", "[sql][system-review]")
{
    // A caller's fiber (or thread) of 1 MiB: the nesting the parser takes on
    // 8 MiB fails with 54001 here, and the engine's 2 MiB budget gives way to
    // the stack's end.
    std::string deep, chain, small;
    std::thread t([&] {
        fibers::Scheduler scheduler;
        fibers::fiber f(fibers::attributes{"small stack", 1u << 20}, [&] {
            auto db = Database::open();
            if (!db) return;
            deep = run(*db, "SELECT " + repeat("(", 100) + "1" + repeat(")", 100));
            chain = run(*db, "SELECT 1" + repeat(" + 1", 20000));
            small = run(*db, "SELECT " + repeat("(", FitsSmall) + "1" + repeat(")", FitsSmall));
        });
        f.join();
    });
    t.join();
    CHECK(deep == "error 54001");
    CHECK(chain == "error 54001");
    CHECK(small == "1");
}
