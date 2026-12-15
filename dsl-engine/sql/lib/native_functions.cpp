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

// The registry of C++ functions (docs/sql-functions-design.md, 5): filled by
// MEMORIA_SQL_FUNCTION's static objects before main(), read after.

#include <memoria/sql/functions.hpp>

#include <cstdio>
#include <cstdlib>
#include <map>

namespace memoria::sql {

namespace {

std::map<std::string_view, const NativeFunction*>& registry()
{
    static std::map<std::string_view, const NativeFunction*> r;
    return r;
}

}   // namespace

void register_native_function(const NativeFunction* f) noexcept
{
    auto [it, fresh] = registry().emplace(f->name, f);
    if (!fresh) {
        // Two registrations of a name: the program's own error, found at its start.
        std::fprintf(stderr, "memoria::sql: two C++ functions registered as \"%.*s\" (MEMORIA_SQL_FUNCTION)\n", int(f->name.size()),
                     f->name.data());
        std::abort();
    }
}

const NativeFunction* find_native_function(std::string_view name) noexcept
{
    const auto& r = registry();
    auto it = r.find(name);
    return it == r.end() ? nullptr : it->second;
}

std::vector<const NativeFunction*> native_functions()
{
    std::vector<const NativeFunction*> out;
    for (const auto& [n, f]: registry()) out.push_back(f);
    return out;
}

}   // namespace memoria::sql
