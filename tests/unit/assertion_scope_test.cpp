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

// The assertion mode of core/tools/assert.hpp: inside an AssertionScope a failed
// MEMORIA_ASSERT throws AssertionFailure; outside one it terminates the process,
// which the death tests check by running memoria_assert_helper as a child.

#include <memoria/core/tools/assert.hpp>
#include <memoria/core/tools/child_process.hpp>
#include <memoria/introspect/catalog.hpp>
#include <memoria/introspect/sqlite.hpp>

#include "expected_checks.hpp"
#include <catch2/catch_test_macros.hpp>

#include <csignal>
#include <string>
#include <thread>
#include <vector>

using namespace memoria;

namespace {

constexpr int assert_line = __LINE__ + 3;   // the MEMORIA_ASSERT below

int checked_div(int a, int b) {
    MEMORIA_ASSERT(b, !=, 0);
    return a / b;
}

struct HelperRun {
    ExitStatus status;
    std::string out;
};

HelperRun run_helper(const std::string& mode) {
    std::vector<std::string> args{mode};
    auto child = memoria::tests::require_ok(ChildProcess::spawn(MEMORIA_ASSERT_HELPER, args,
                                     {.std_out = stdio::Pipe{}, .std_err = stdio::Null{}}));
    std::string out;
    char buf[512];
    while (std::size_t n = memoria::tests::require_ok(child.read_stdout(buf))) out.append(buf, n);
    return HelperRun{memoria::tests::require_ok(child.wait()), out};
}

}

TEST_CASE("A failed assertion inside a scope throws AssertionFailure", "[assert]") {
    AssertionScope scope;
    REQUIRE(assertions_throw());
    CHECK(checked_div(6, 3) == 2);
    int line = assert_line;
    try {
        checked_div(1, 0);
        FAIL("no exception");
    }
    catch (const AssertionFailure& e) {
        CHECK(e.expression() == "b != 0");
        CHECK(e.message() == "ASSERT FAILURE: b != 0 Values: 0 0");
        CHECK(e.file() == "tests/unit/assertion_scope_test.cpp");
        CHECK(e.line() == line);
        CHECK(e.function().find("checked_div") != std::string::npos);
        CHECK(std::string(e.what()) == "ASSERT FAILURE: b != 0 Values: 0 0 at tests/unit/assertion_scope_test.cpp:" + std::to_string(line));
        CHECK(!e.trace().empty());
    }
}

TEST_CASE("AssertionScope nests and restores the mode", "[assert]") {
    CHECK(!assertions_throw());
    {
        AssertionScope a;
        CHECK(assertions_throw());
        {
            AssertionScope b;
            CHECK(assertions_throw());
        }
        CHECK(assertions_throw());
    }
    CHECK(!assertions_throw());
}

TEST_CASE("The assertion mode is per thread", "[assert]") {
    AssertionScope scope;
    bool other = true;
    std::thread([&] { other = assertions_throw(); }).join();
    CHECK(!other);
    CHECK(assertions_throw());
}

TEST_CASE("memoria::terminate() inside a scope throws AssertionFailure", "[assert]") {
    AssertionScope scope;
    try {
        memoria::terminate("broken invariant");
        FAIL("no exception");
    }
    catch (const AssertionFailure& e) {
        CHECK(e.message() == "broken invariant");
        CHECK(std::string(e.what()) == "broken invariant");
    }
}

TEST_CASE("A failed assertion outside a scope terminates the process", "[assert]") {
    for (std::string mode: {"plain", "after-scope"}) {
        INFO(mode);
        auto r = run_helper(mode);
        REQUIRE(r.status.is_signaled());
        CHECK(r.status.signal() == SIGABRT);
        // The failure is printed before std::terminate(), as before the scope existed.
        CHECK(r.out.find("ASSERT FAILURE: a == b") != std::string::npos);
        CHECK(r.out.find("assert_helper.cpp") != std::string::npos);
    }
    auto t = run_helper("terminate");
    REQUIRE(t.status.is_signaled());
    CHECK(t.status.signal() == SIGABRT);
    CHECK(t.out.find("helper terminate") != std::string::npos);
}

TEST_CASE("A relation's cursor runs inside an AssertionScope", "[assert]") {
    using namespace memoria::introspect;
    // Rows 0 and 1, then a failed assertion in next(), as a relation that does
    // not catch it would give.
    struct Boom {
        int row = -1;
        bool next() {
            row++;
            if (row == 2) checked_div(1, 0);
            return true;
        }
        Value column(std::size_t) const { return Value(std::int64_t{row}); }
    };
    bool opened_in_scope = false;
    Catalog catalog;
    catalog.add(std::make_shared<Relation>(
        RelationInfo{"boom", "Fails an assertion on the third row.", {{"x", ValueType::integer, "Row number."}}, {{{}, 3, 3}}},
        [&](const Bindings&) {
            opened_in_scope = assertions_throw();
            return make_cursor(Boom{});
        }));
    sqlite::Database db(catalog);

    std::string error;
    try {
        db.run("SELECT x FROM boom");
    }
    catch (const std::exception& e) {
        error = e.what();
    }
    INFO(error);
    CHECK(opened_in_scope);
    CHECK(error.find("ASSERT FAILURE: b != 0") != std::string::npos);
    CHECK(!assertions_throw());

    // The failed query does not break the next one.
    auto r = db.run("SELECT x FROM boom LIMIT 2");
    REQUIRE(r.size() == 1);
    CHECK(r[0].rows.size() == 2);
}

TEST_CASE("The helper catches the failure inside a scope and exits normally", "[assert]") {
    auto r = run_helper("scoped");
    CHECK(r.status.is_success());
    CHECK(r.out.find("caught: ASSERT FAILURE: a == b Values: 5 6 at tests/unit/assert_helper.cpp:") == 0);
}
