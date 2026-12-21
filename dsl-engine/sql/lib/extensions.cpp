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

// E1 (docs/sql-fts-extensions-design.md): the built-in extensions, as
// PostgreSQL 19's control files and scripts describe them.

#include "engine.hpp"

namespace memoria::sql {

namespace {

constexpr std::string_view plpgsql_versions[] = {"1.0"};
// pg_trgm--1.3.sql installs 1.3; the updates reach 1.6 (1.0 to 1.2 have no
// installation script).
constexpr std::string_view pg_trgm_versions[] = {"1.3", "1.4", "1.5", "1.6"};

constexpr BuiltinExtension extensions[] = {
    {"pg_trgm", "1.6", pg_trgm_versions, "text similarity measurement and index searching based on trigrams", true, true, true},
    {"plpgsql", "1.0", plpgsql_versions, "PL/pgSQL procedural language", false, false, true},
};

}

std::span<const BuiltinExtension> builtin_extensions()
{
    return extensions;
}

const BuiltinExtension* builtin_extension(std::string_view name)
{
    for (const auto& x: extensions) {
        if (x.name == name) return &x;
    }
    return nullptr;
}

}
