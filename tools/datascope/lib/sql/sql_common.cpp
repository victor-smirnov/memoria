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

namespace {

bool ident_char(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'
        || static_cast<unsigned char>(c) >= 0x80;
}

}

bool is_complete(std::string_view sql)
{
    // The last token outside quotes and comments is ';'. PostgreSQL's
    // lexing (M-R20, M-R10's open item: a ';' in $$..$$ or after \' in
    // E'..' ended the statement): dollar quotes $tag$..$tag$, E'..' with
    // backslash escapes, nested block comments.
    bool done = false;
    const std::size_t n = sql.size();
    for (std::size_t i = 0; i < n; i++) {
        const char c = sql[i];
        const bool word_before = i > 0 && ident_char(sql[i - 1]);
        if ((c == 'E' || c == 'e') && !word_before && i + 1 < n && sql[i + 1] == '\'') {
            done = false;
            for (i += 2; i < n; i++) {
                if (sql[i] == '\\') i++;
                else if (sql[i] == '\'') {
                    if (i + 1 < n && sql[i + 1] == '\'') i++;
                    else break;
                }
            }
            if (i >= n) return false;
        }
        else if (c == '\'' || c == '"') {
            done = false;
            const char q = c;
            for (i++; i < n; i++) {
                if (sql[i] == q) {
                    if (i + 1 < n && sql[i + 1] == q) i++;
                    else break;
                }
            }
            if (i >= n) return false;
        }
        else if (c == '$' && !word_before) {
            // $tag$: a tag of identifier characters, not starting with a
            // digit ($1 is a parameter).
            std::size_t e = i + 1;
            while (e < n && ident_char(sql[e]) && !(e == i + 1 && sql[e] >= '0' && sql[e] <= '9')) e++;
            done = false;
            if (e < n && sql[e] == '$') {
                const std::string_view tag = sql.substr(i, e - i + 1);
                const auto close = sql.find(tag, e + 1);
                if (close == std::string_view::npos) return false;
                i = close + tag.size() - 1;
            }
            else {
                i = e - 1;
            }
        }
        else if (c == '-' && i + 1 < n && sql[i + 1] == '-') {
            while (i < n && sql[i] != '\n') i++;
        }
        else if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
            std::size_t depth = 1;
            for (i += 2; i < n && depth > 0; i++) {
                if (sql[i] == '/' && i + 1 < n && sql[i + 1] == '*') {
                    depth++;
                    i++;
                }
                else if (sql[i] == '*' && i + 1 < n && sql[i + 1] == '/') {
                    depth--;
                    i++;
                }
            }
            if (depth > 0) return false;
            i--;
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
