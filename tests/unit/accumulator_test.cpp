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

#include <memoria/core/integer/big_accumulator.hpp>

#include <catch2/catch_test_macros.hpp>

#include <sstream>
#include <string>

using memoria::UnsignedAccumulator;

namespace {

template <size_t Bits>
std::string to_string(const UnsignedAccumulator<Bits>& acc) {
    std::ostringstream out;
    out << acc;
    return out.str();
}

// 2^200 + 12345: has non-zero limbs above the lowest one.
const std::string Big = "1606938044258990275541962092341162602522202993782792835313721";

}

TEST_CASE("UnsignedAccumulator brace initialization from another one copies all limbs", "[accumulator]")
{
    const UnsignedAccumulator<256> acc{Big};

    UnsignedAccumulator<256> braced{acc};
    UnsignedAccumulator<256> parens(acc);
    UnsignedAccumulator<256> assigned = acc;

    CHECK(to_string(braced) == Big);
    CHECK(to_string(parens) == Big);
    CHECK(to_string(assigned) == Big);
    CHECK(braced - acc == UnsignedAccumulator<256>{0});
}

TEST_CASE("UnsignedAccumulator is constructed from limbs, lowest first", "[accumulator]")
{
    constexpr UnsignedAccumulator<256> acc{1ull, 2ull};
    // 2 * 2^64 + 1
    CHECK(to_string(acc) == "36893488147419103233");
}

TEST_CASE("UnsignedAccumulator subtraction wraps modulo 2^N", "[accumulator]")
{
    const UnsignedAccumulator<256> acc{Big};
    UnsignedAccumulator<256> value{acc};

    value -= acc;
    CHECK(value == UnsignedAccumulator<256>{0});

    value -= acc;
    value += acc;
    CHECK(value == UnsignedAccumulator<256>{0});
}
