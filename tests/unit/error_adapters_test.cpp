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

// The temporary Expected <-> exception adapters (core/error_adapters.hpp).

#include <memoria/core/error.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/exceptions/exceptions.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <new>
#include <stdexcept>
#include <string>
#include <system_error>

using namespace memoria;
using memoria::tests::require_ok;

namespace {

Expected<int> parse_number(std::string_view text) {
    int value = 0;
    for (char c: text) {
        if (c < '0' || c > '9') {
            return make_error(ErrorCode::PARSE_ERROR, "'{}' is not a digit", c);
        }
        value = value * 10 + (c - '0');
    }
    return value;
}

Expected<void> check_number(std::string_view text) {
    MEMORIA_TRY_VOID_CONTEXT(parse_number(text), "while checking");
    return {};
}

}

TEST_CASE("value_or_throw() throws the error as ErrorException", "[error][adapter]")
{
    CHECK(value_or_throw(parse_number("5")) == 5);
    value_or_throw(check_number("5"));

    try {
        value_or_throw(check_number("5y"));
        FAIL("no exception");
    }
    catch (const MemoriaThrowable& ex) {
        // Legacy handlers catch it as before.
        CHECK(std::string(ex.what()) == "while checking: 'y' is not a digit");
        auto* ee = dynamic_cast<const ErrorException*>(&ex);
        REQUIRE(ee);
        CHECK(error_code(ee->error()) == ErrorCode::PARSE_ERROR);
        CHECK(ee->message().find("PARSE_ERROR: while checking") == 0);
    }

    CHECK_THROWS_AS(value_or_throw(parse_number("z")), std::exception);
    CHECK_THROWS_AS(value_or_throw(parse_number("z")), Exception);
}

TEST_CASE("catch_as_error() turns exceptions into errors", "[error][adapter]")
{
    auto ok = catch_as_error([] { return 3; });
    CHECK(require_ok(std::move(ok)) == 3);
    REQUIRE_OK(catch_as_error([] {}));

    // An ErrorException gives its error back, chain and all.
    auto back = catch_as_error([] { return value_or_throw(check_number("1q")); });
    REQUIRE(!back);
    CHECK(error_code(back.error()) == ErrorCode::PARSE_ERROR);
    CHECK(to_string(back.error()) == "while checking: 'q' is not a digit");

    auto std_ex = catch_as_error([]() -> int { throw std::runtime_error("boom"); });
    REQUIRE(!std_ex);
    CHECK(error_code(std_ex.error()) == ErrorCode::EXCEPTION);
    CHECK(to_string(std_ex.error()) == "boom");

    auto sys = catch_as_error([] { throw std::system_error(ENOENT, std::system_category(), "open"); });
    REQUIRE(!sys);
    CHECK(error_code(sys.error()) == ErrorCode::IO);

    auto legacy = catch_as_error([] { MMA_THROW(Exception()) << WhatCInfo("legacy failure"); });
    REQUIRE(!legacy);
    CHECK(error_code(legacy.error()) == ErrorCode::EXCEPTION);
    CHECK(to_string(legacy.error()).find("legacy failure") != std::string::npos);

    auto unknown = catch_as_error([] { throw 5; });
    REQUIRE(!unknown);
    CHECK(to_string(unknown.error()) == "unknown exception");

    CHECK_THROWS_AS(catch_as_error([] { throw std::bad_alloc(); }), std::bad_alloc);
}

// ER1, L6: no room on the medium is OUT_OF_SPACE; other errnos are IO.
TEST_CASE("make_io_error: ENOSPC and EDQUOT are OUT_OF_SPACE", "[unit]")
{
    auto full = [](int err) -> memoria::Expected<void> { return memoria::make_io_error(err, "a write of {} bytes", 4096); };
    CHECK(memoria::error_code(full(ENOSPC).error()) == memoria::ErrorCode::OUT_OF_SPACE);
    CHECK(memoria::error_code(full(EDQUOT).error()) == memoria::ErrorCode::OUT_OF_SPACE);
    CHECK(memoria::error_code(full(EIO).error()) == memoria::ErrorCode::IO);
}
