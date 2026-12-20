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

// The SQL parser (docs/sql-engine-design.md, 6 and 6.1): a script of
// statements into ASTs, each with its own text. A syntax error names the
// token and the place, with PostgreSQL's SQLSTATE 42601.

#pragma once

#include <memoria/sql/ast.hpp>

#include <memoria/core/error.hpp>

#include <string_view>
#include <vector>

namespace memoria::sql {

Expected<std::vector<ast::StmtP>> parse_sql(std::string_view source);

// A statement with a data-modifying CTE in its top-level WITH (PostgreSQL's
// only place for one): WITH x AS (UPDATE ... RETURNING ...) SELECT ... writes
// though its kind is select.
inline bool writes_in_with(const ast::Stmt& s)
{
    auto dml = [](const std::vector<ast::Cte>& with) {
        for (const auto& c: with) if (c.dml) return true;
        return false;
    };
    return dml(s.with) || (s.query && dml(s.query->with));
}

}
