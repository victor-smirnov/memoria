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

// Catch2 checks for Expected<T> (docs/error-model.md).
//
//   auto uid = require_ok(UID256::parse(text));      // the value, or fail with the error chain
//   REQUIRE_OK(store->flush());                      // no value needed
//   CHECK_OK(snp->check());
//   REQUIRE_ERROR(UID256::parse("{9|}"), ErrorCode::PARSE_ERROR);   // fails, with this code in its chain

#include <memoria/core/error.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_tostring.hpp>

#include <expected>
#include <string>
#include <type_traits>
#include <utility>

namespace Catch {

template <>
struct StringMaker<logos::Err> {
    static std::string convert(const logos::Err& error) {
        return memoria::to_string(error);
    }
};

}

namespace memoria::tests {

// The value of `result`; the test fails, with the error's chain, if it is an error.
template <typename T>
T require_ok(std::expected<T, Error>&& result)
{
    if (!result) {
        FAIL("unexpected error: " << describe(result.error()));
    }
    if constexpr (!std::is_void_v<T>) {
        return std::move(*result);
    }
}

}

#define MEMORIA_EXPECTED_CHECK_OK_(macro, expr)                                     \
    do {                                                                            \
        auto&& memoria_check_result_ = (expr);                                      \
        if (!memoria_check_result_) {                                               \
            UNSCOPED_INFO("error: " << ::memoria::describe(memoria_check_result_.error())); \
        }                                                                           \
        macro(memoria_check_result_.has_value());                                   \
    } while (0)

// The expression's Expected holds a value.
#define REQUIRE_OK(expr) MEMORIA_EXPECTED_CHECK_OK_(REQUIRE, expr)
#define CHECK_OK(expr)   MEMORIA_EXPECTED_CHECK_OK_(CHECK, expr)

#define MEMORIA_EXPECTED_CHECK_ERROR_(macro, expr, code)                            \
    do {                                                                            \
        auto&& memoria_check_result_ = (expr);                                      \
        macro(!memoria_check_result_.has_value());                                  \
        if (!memoria_check_result_) {                                               \
            UNSCOPED_INFO("error: " << ::memoria::describe(memoria_check_result_.error())); \
            macro(::memoria::has_error_code(memoria_check_result_.error(), code));  \
        }                                                                           \
    } while (0)

// The expression's Expected is an error with `code` somewhere in its chain.
#define REQUIRE_ERROR(expr, code) MEMORIA_EXPECTED_CHECK_ERROR_(REQUIRE, expr, code)
#define CHECK_ERROR(expr, code)   MEMORIA_EXPECTED_CHECK_ERROR_(CHECK, expr, code)
