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

// memoria::meta: the list operations (core/meta/list.hpp) are pack
// expansions with no run-time part, so they are checked with static_assert;
// the message builder (core/meta/message.hpp) is a constexpr algorithm and
// runs here at run time on the inputs the list operations give it at compile
// time. meta_errors.cpp holds the error cases (ctest: unit.meta.error.*).

#include <memoria/core/meta/list.hpp>
#include <memoria/core/meta/message.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <limits>
#include <string>
#include <tuple>
#include <type_traits>

using namespace memoria;

namespace {

using L = TypeList<int, char, long>;

template <typename T>
using Ptr = T*;

static_assert(meta::size<L> == 3);
static_assert(meta::size<TypeList<>> == 0);
static_assert(meta::size<std::tuple<int, int>> == 2);
static_assert(meta::size<IntList<1, 2, 3, 4>> == 4);

static_assert(std::is_same_v<meta::at<0, L>, int>);
static_assert(std::is_same_v<meta::at<2, L>, long>);
static_assert(std::is_same_v<meta::at<1, std::tuple<double, float>>, float>);
static_assert(meta::value_at<1, IntList<4, 5, 6>> == 5);
static_assert(meta::value_at<0, ValueList<uint64_t, 7>> == 7);

// concat splices TypeLists and appends anything else as one element; a
// ValueList is an element too.
static_assert(std::is_same_v<meta::concat<>, TypeList<>>);
static_assert(std::is_same_v<meta::concat<L>, L>);
static_assert(std::is_same_v<meta::concat<int>, TypeList<int>>);
static_assert(std::is_same_v<
    meta::concat<L, short, TypeList<>, TypeList<bool, L>>,
    TypeList<int, char, long, short, bool, L>
>);
static_assert(std::is_same_v<meta::concat<IntList<0>, TypeList<int>>, TypeList<IntList<0>, int>>);

static_assert(std::is_same_v<meta::concat_values<IntList<>>, IntList<>>);
static_assert(std::is_same_v<
    meta::concat_values<IntList<1>, ConstValue<int32_t, 2>, IntList<>, IntList<3, 4>>,
    IntList<1, 2, 3, 4>
>);
static_assert(std::is_same_v<meta::concat_values<ConstValue<int32_t, 5>>, IntList<5>>);

static_assert(std::is_same_v<meta::take<0, L>, TypeList<>>);
static_assert(std::is_same_v<meta::take<2, L>, TypeList<int, char>>);
static_assert(std::is_same_v<meta::take<3, L>, L>);
static_assert(std::is_same_v<meta::drop<0, L>, L>);
static_assert(std::is_same_v<meta::drop<2, L>, TypeList<long>>);
static_assert(std::is_same_v<meta::drop<3, L>, TypeList<>>);
static_assert(std::is_same_v<meta::sublist<L, 1, 3>, TypeList<char, long>>);
static_assert(std::is_same_v<meta::sublist<L, 1, 1>, TypeList<>>);

static_assert(std::is_same_v<meta::replace<L, bool, 0>, TypeList<bool, char, long>>);
static_assert(std::is_same_v<meta::replace<L, bool, 2>, TypeList<int, char, bool>>);

static_assert(std::is_same_v<meta::pick<L, IntList<2, 0, 2>>, TypeList<long, int, long>>);
static_assert(std::is_same_v<meta::pick<L, IntList<>>, TypeList<>>);

static_assert(std::is_same_v<meta::transform<Ptr, L>, TypeList<int*, char*, long*>>);
static_assert(std::is_same_v<meta::transform<Ptr, TypeList<>>, TypeList<>>);

static_assert(std::is_same_v<meta::to_tuple<L>, std::tuple<int, char, long>>);
static_assert(std::is_same_v<meta::to_tuple<std::tuple<int>>, std::tuple<int>>);

static_assert(std::is_same_v<meta::as_tuple<int>, int>);
static_assert(std::is_same_v<
    meta::as_tuple<TypeList<int, TypeList<char, TypeList<>>>>,
    std::tuple<int, std::tuple<char, std::tuple<>>>
>);

// The messages the list operations compute, at compile time.
static_assert(meta::detail::index_message("at", 3, 3).view() ==
              "meta::at: index 3 is out of range for a list of 3 elements");

std::string runtime_view(const meta::Message& msg) {
    return std::string(msg.data(), msg.size());
}

}

TEST_CASE("meta::message joins strings, integers, chars and bools", "[meta]")
{
    volatile int64_t neg = -42;
    volatile uint64_t big = std::numeric_limits<uint64_t>::max();
    volatile int64_t min = std::numeric_limits<int64_t>::min();
    volatile uint8_t small = 7;

    CHECK(runtime_view(meta::message("a ", int64_t(neg), ' ', true, ' ', false)) == "a -42 true false");
    CHECK(runtime_view(meta::message(uint64_t(big))) == "18446744073709551615");
    CHECK(runtime_view(meta::message(int64_t(min))) == "-9223372036854775808");
    CHECK(runtime_view(meta::message(uint8_t(small), 0, std::string_view("|"))) == "70|");
    CHECK(meta::message().size() == 0);
}

TEST_CASE("meta::message cuts text at its capacity", "[meta]")
{
    std::string text(meta::Message::capacity + 10, 'x');
    meta::Message msg;
    msg.append(std::string_view(text));
    CHECK(msg.size() == meta::Message::capacity);
    msg.append(12345);
    CHECK(msg.size() == meta::Message::capacity);
}

TEST_CASE("meta list messages at run time", "[meta]")
{
    volatile size_t idx = 5;
    volatile size_t size = 2;
    CHECK(runtime_view(meta::detail::index_message("at", idx, size)) ==
          "meta::at: index 5 is out of range for a list of 2 elements");
    CHECK(runtime_view(meta::detail::count_message("take", idx, size)) ==
          "meta::take: 5 elements asked from a list of 2 elements");
}
