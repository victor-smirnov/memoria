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

// Compile-fail tests of MEMORIA_SQL_FUNCTION's diagnostics
// (docs/sql-functions-design.md, 5): with SQL_FUNCTION_ERROR=n this file must
// fail with the message tests/sql_functions/CMakeLists.txt names; without it,
// it compiles and registers its functions.

#include <memoria/sql/functions.hpp>

namespace sql = memoria::sql;

namespace {

int64_t fine(sql::FunctionContext&, std::optional<int64_t> x, sql::RowSink<int32_t, std::string>& out)
{
    (void)out;
    return x.value_or(0) * 0;
}

[[maybe_unused]] sql::Expected<void> fine_set(sql::FunctionContext&, int32_t n, sql::RowSink<int32_t, std::string>& out)
{
    for (int32_t i = 0; i < n; i++) {
        LOGOS_TRY_VOID(out(i, "x"));
    }
    return {};
}

struct Point { int x, y; };

#if SQL_FUNCTION_ERROR == 1
// A parameter of a type with no SQL type.
int32_t bad(int32_t a, Point p) { return a + p.x; }
MEMORIA_SQL_FUNCTION("bad", bad);
#elif SQL_FUNCTION_ERROR == 2
// A result of a type with no SQL type.
Point bad(int32_t a) { return {a, a}; }
MEMORIA_SQL_FUNCTION("bad", bad);
#elif SQL_FUNCTION_ERROR == 3
// A sink's column of a type with no SQL type.
void bad(sql::RowSink<int32_t, Point>& out) { (void)out; }
MEMORIA_SQL_FUNCTION("bad", bad);
#elif SQL_FUNCTION_ERROR == 4
// The context not first.
int32_t bad(int32_t a, sql::FunctionContext& c) { (void)c; return a; }
MEMORIA_SQL_FUNCTION("bad", bad);
#elif SQL_FUNCTION_ERROR == 5
// A sink not last.
void bad(sql::RowSink<int32_t>& out, int32_t a) { (void)out; (void)a; }
MEMORIA_SQL_FUNCTION("bad", bad);
#elif SQL_FUNCTION_ERROR == 6
// A sink and a result.
int32_t bad(sql::RowSink<int32_t>& out) { (void)out; return 0; }
MEMORIA_SQL_FUNCTION("bad", bad);
#elif SQL_FUNCTION_ERROR == 7
// Writes and immutable.
int32_t bad(int32_t a) { return a; }
MEMORIA_SQL_FUNCTION("bad", bad, sql::writes, sql::immutable);
#elif SQL_FUNCTION_ERROR == 8
// Immutable and stable.
int32_t bad(int32_t a) { return a; }
MEMORIA_SQL_FUNCTION("bad", bad, sql::immutable, sql::stable);
#elif SQL_FUNCTION_ERROR == 9
// Two sinks.
void bad(sql::RowSink<int32_t>& a, sql::RowSink<int32_t>& b) { (void)a; (void)b; }
MEMORIA_SQL_FUNCTION("bad", bad);
#endif

}   // namespace

MEMORIA_SQL_FUNCTION("compile_test_fine_set", fine_set);

int main()
{
    (void)&fine;
    return sql::find_native_function("compile_test_fine_set") ? 0 : 1;
}
