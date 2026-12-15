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

// C++ functions of the examples and tests (docs/sql-functions-design.md, 5):
// linked into msqld, msql and the unit tests. Declared in SQL by
// CREATE FUNCTION ... LANGUAGE c AS 'name'.

#include <memoria/sql/functions.hpp>

#include <cctype>
#include <format>

namespace {

namespace sql = memoria::sql;

// int4, text -> text; STRICT (no std::optional parameter).
std::string repeat_upper(int32_t n, std::string_view s)
{
    std::string r;
    for (int32_t i = 0; i < n; i++) {
        for (char c: s) r += char(std::toupper(static_cast<unsigned char>(c)));
    }
    return r;
}
MEMORIA_SQL_FUNCTION("repeat_upper", repeat_upper);

int64_t cxx_add(int64_t a, int64_t b) { return a + b; }
MEMORIA_SQL_FUNCTION("cxx_add", cxx_add, sql::immutable);

// NULLs given: std::optional parameters; NULL returned: an empty result.
std::optional<std::string> cxx_coalesce(std::optional<std::string_view> a, std::optional<std::string_view> b)
{
    if (a) return std::string(*a);
    if (b) return std::string(*b);
    return std::nullopt;
}
MEMORIA_SQL_FUNCTION("cxx_coalesce", cxx_coalesce);

// Any type: the declaration's.
sql::Value cxx_identity(sql::Value v) { return v; }
MEMORIA_SQL_FUNCTION("cxx_identity", cxx_identity);

int32_t cxx_bytes(std::span<const uint8_t> b) { return int32_t(b.size()); }
MEMORIA_SQL_FUNCTION("cxx_bytes", cxx_bytes);

sql::Date cxx_next_day(sql::Date d) { return sql::Date{d.days + 1}; }
MEMORIA_SQL_FUNCTION("cxx_next_day", cxx_next_day);

double cxx_half(double x) { return x / 2; }
MEMORIA_SQL_FUNCTION("cxx_half", cxx_half);

// An error: Expected's, the SQL error.
sql::Expected<int32_t> cxx_checked_div(int32_t a, int32_t b)
{
    if (b == 0) return sql::sql_error_detail("22012", "division by zero in a C++ function", "cxx_checked_div");
    return a / b;
}
MEMORIA_SQL_FUNCTION("cxx_checked_div", cxx_checked_div);

// The context: notices, queries of the session.
void cxx_notice(sql::FunctionContext& c, std::string_view text) { c.notice("notice", text); }
MEMORIA_SQL_FUNCTION("cxx_notice", cxx_notice);

sql::Expected<std::optional<int64_t>> lookup(sql::FunctionContext& c, std::optional<std::string_view> key)
{
    if (!key) return std::nullopt;
    const sql::Value arg = sql::Value::of_text(sql::TypeId::text, *key);
    LOGOS_TRY(auto rows, c.query("SELECT v FROM kv WHERE k = $1", std::span(&arg, 1)));
    if (rows.empty() || rows[0][0].null) return std::nullopt;
    return rows[0][0].i;
}
MEMORIA_SQL_FUNCTION("lookup", lookup, sql::stable);

sql::Expected<int64_t> cxx_put(sql::FunctionContext& c, std::string_view key, int64_t v)
{
    const sql::Value args[] = {sql::Value::of_text(sql::TypeId::text, key), sql::Value::of_int(sql::TypeId::int8, v)};
    LOGOS_TRY(auto rows, c.query("INSERT INTO kv VALUES ($1, $2) RETURNING v", args));
    return int64_t(rows.size());
}
MEMORIA_SQL_FUNCTION("cxx_put", cxx_put, sql::writes);

// Set-returning: rows to a sink.
sql::Expected<void> series(sql::FunctionContext& c, int64_t from, int64_t to, sql::RowSink<int64_t>& out)
{
    for (int64_t i = from; i <= to; i++) {
        if ((i & 1023) == 0) {
            LOGOS_TRY_VOID(c.check_interrupt());
        }
        LOGOS_TRY_VOID(out(i));
    }
    return {};
}
MEMORIA_SQL_FUNCTION("cxx_series", series);

sql::Expected<void> cxx_pairs(int32_t n, sql::RowSink<int32_t, std::optional<std::string>>& out)
{
    for (int32_t i = 1; i <= n; i++) {
        LOGOS_TRY_VOID(out(i, i % 2 ? std::optional<std::string>(std::format("odd {}", i)) : std::nullopt));
    }
    return {};
}
MEMORIA_SQL_FUNCTION("cxx_pairs", cxx_pairs);

}   // namespace
