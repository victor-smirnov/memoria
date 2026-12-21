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

// The errors of memoria::meta (core/meta/list.hpp). Not part of a program:
// each ctest test unit.meta.error.N compiles this file with -DMETA_ERROR=N,
// expects the compile to fail, and matches the message in the diagnostic
// (tests/unit/CMakeLists.txt). Without META_ERROR the file compiles.

#include <memoria/core/meta/list.hpp>

#include <tuple>

using namespace memoria;

using L = TypeList<int, char, long>;

template <typename T>
using Ptr = T*;

#if META_ERROR == 1
using E = meta::at<3, L>;
#elif META_ERROR == 2
constexpr int e = meta::value_at<2, IntList<1, 2>>;
#elif META_ERROR == 3
using E = meta::take<4, L>;
#elif META_ERROR == 4
using E = meta::drop<4, L>;
#elif META_ERROR == 5
using E = meta::sublist<L, 2, 1>;
#elif META_ERROR == 6
using E = meta::replace<L, bool, 3>;
#elif META_ERROR == 7
constexpr size_t e = meta::size<int>;
#elif META_ERROR == 8
using E = meta::at<0, int>;
#elif META_ERROR == 9
constexpr int e = meta::value_at<0, L>;
#elif META_ERROR == 10
using E = meta::concat_values<IntList<1>, L>;
#elif META_ERROR == 11
using E = meta::take<1, std::tuple<int>>;
#elif META_ERROR == 12
using E = meta::transform<Ptr, std::tuple<int>>;
#elif META_ERROR == 13
using E = meta::to_tuple<int>;
#elif META_ERROR == 14
using E = meta::pick<L, IntList<0, 5>>;
#endif
