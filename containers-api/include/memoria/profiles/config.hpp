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

// Profile descriptions need C++26 reflection (GCC 16, -freflection).

#pragma once

#include <algorithm>
#include <cstddef>
#include <string_view>

#if !defined(__cpp_impl_reflection)
#error "Memoria's profile descriptions need C++26 reflection: GCC 16 with -std=c++26 -freflection (MEMORIA_REFLECTION)"
#endif

namespace memoria::profiles {

// A string usable as a template argument: profile_type<P, "store.type">.
template <std::size_t N>
struct fixed_string {
    char data[N]{};
    consteval fixed_string(const char (&s)[N]) { std::copy_n(s, N, data); }
    constexpr std::string_view view() const { return {data, N - 1}; }
};

}
