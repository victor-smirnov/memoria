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

#include <memoria/datascope/sql.hpp>

namespace memoria::datascope {

bool is_complete(std::string_view sql)
{
    // The last token outside quotes and comments is ';'.
    bool done = false;
    for (std::size_t i = 0; i < sql.size(); i++) {
        const char c = sql[i];
        if (c == '\'' || c == '"') {
            done = false;
            const char q = c;
            for (i++; i < sql.size(); i++) {
                if (sql[i] == q) {
                    if (i + 1 < sql.size() && sql[i + 1] == q) i++;
                    else break;
                }
            }
            if (i >= sql.size()) return false;
        }
        else if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
            while (i < sql.size() && sql[i] != '\n') i++;
        }
        else if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
            const auto e = sql.find("*/", i + 2);
            if (e == std::string_view::npos) return false;
            i = e + 1;
        }
        else if (c == ';') {
            done = true;
        }
        else if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
            done = false;
        }
    }
    return done;
}

std::vector<ResultSet> SqlDatabase::run(std::string_view sql, std::size_t limit)
{
    std::vector<ResultSet> out;
    stream(sql,
        [&](std::vector<std::string> names) {
            out.emplace_back();
            out.back().columns = std::move(names);
        },
        [&](std::vector<introspect::Value> row) {
            auto& rs = out.back();
            if (rs.rows.size() >= limit) {
                rs.truncated = true;
                return false;
            }
            rs.rows.push_back(std::move(row));
            return true;
        });
    return out;
}

}
