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

// SQL's numeric (docs/sql-engine-design.md, 6.1): a decimal of a 128-bit
// coefficient and a scale, with PostgreSQL's scales of the results (its
// select_div_scale for a division) and its text. A result that does not fit
// 38 digits is an error ("numeric field overflow"), never a wrong digit.

#pragma once

#include <memoria/core/error.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace memoria::sql {

using i128 = __int128;

struct Numeric {
    i128 coef{};
    int32_t scale{};   // digits after the point, 0..38

    static constexpr int32_t MAX_DIGITS = 38;

    static Numeric of_int(int64_t v) noexcept { return Numeric{v, 0}; }
    static std::optional<Numeric> parse(std::string_view text);
    static Expected<Numeric> of_double(double v);

    std::string text() const;
    double to_double() const noexcept;
    // Rounded half away from zero, as PostgreSQL's numeric to integer casts.
    Expected<int64_t> to_int64() const;

    // The same value at `scale` digits (rounded half away from zero).
    Expected<Numeric> rescale(int32_t scale) const;
    // Without trailing zeros of the fraction.
    Numeric normalized() const noexcept;

    int sign() const noexcept { return coef < 0 ? -1 : coef > 0; }
};

Expected<Numeric> add(Numeric a, Numeric b);
Expected<Numeric> sub(Numeric a, Numeric b);
Expected<Numeric> mul(Numeric a, Numeric b);
Expected<Numeric> div(Numeric a, Numeric b);       // PostgreSQL's scale; division by zero an error
Expected<Numeric> mod(Numeric a, Numeric b);
Numeric neg(Numeric a) noexcept;
Numeric abs(Numeric a) noexcept;
int compare(Numeric a, Numeric b) noexcept;
uint64_t hash(Numeric a) noexcept;                  // equal values (1.0 = 1.00) hash equal

}
