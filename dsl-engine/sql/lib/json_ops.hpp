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

// json's and jsonb's operators and functions (docs/sql-json-design.md, J2):
// one Fn of the engine (Fn::json_fn), its first argument the operation.

#pragma once

#include <memoria/sql/json.hpp>
#include <memoria/sql/record.hpp>
#include <memoria/sql/value.hpp>

#include "jsonpath.hpp"

#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace memoria::sql {

class TimeZone;
struct Notice;

enum class JsonFn: uint8_t {
    // -> ->> #> #>> of json or jsonb (the first argument's type), a key or an index
    field, field_text, element, element_text, path, path_text,
    // jsonb's
    contains, contained, exists, exists_any, exists_all,
    concat, delete_key, delete_index, delete_keys, delete_path,
    // json's or jsonb's
    typeof_, array_length,
    // J2.2: jsonb_set(target, path, new, create), jsonb_set_lax(..., create, treatment)
    // (not strict), jsonb_insert(target, path, new, after), json(b)_strip_nulls(v, in_arrays),
    // jsonb_pretty(v)
    set, set_lax, insert, strip_nulls, pretty,
    // J3.2: jsonb_path_exists, _match, _query_array, _query_first (target, path, vars,
    // silent); the operators @? and @@ the first two of (target, path)
    path_exists, path_match, path_query_array, path_query_first,
    // J2.3, json or jsonb by the result's type. to_json(v, mod): v's JSON (mod its
    // type's, a record's shape); row_to_json, array_to_json(v, mod, pretty);
    // build_object(k1, v1, ...): keys texts, values JSON texts (to_json's), not
    // strict; build_array(v...): not strict; object(text[] [, text[]])
    to_json, row_to_json, build_object, build_array, object,
    // J4.1, SQL/JSON's: sql_object(absent, unique, k1, v1, ...) and sql_array(absent,
    // v...) json_build_object_worker's and json_build_array_worker's (not strict); parse(text,
    // unique) JSON()'s; is_json(text | json | jsonb, kind, unique) IS JSON's (kind 0 VALUE,
    // 1 SCALAR, 2 ARRAY, 3 OBJECT); to_bytes(text) convert_to's of UTF8, from_bytes(bytea)
    // convert_from's
    sql_object, sql_array, parse, is_json, to_bytes, from_bytes,
    // PB1: json[b]_populate_record(base, json) (not strict): a record of the
    // result's shape, absent keys the base's
    populate_record,
};

// datum_to_json: a value's JSON text, PostgreSQL's (`t` its type, a record's
// field names its shape's). `pretty`: the top level's elements a line each.
Expected<void> json_text_of(std::string& out, const Value& v, SqlType t, bool pretty = false);

// The aggregates' texts: json_agg's and json_object_agg's, from their elements.
// `structured`: the elements arrays or records (a line each after the first);
// `strict`: NULL values skipped (the _strict aggregates').
void json_agg_step(std::string& acc, const Value& v, bool structured, bool strict);
// `skipped`: the keys of the NULL values a strict one skips, NUL-separated (the
// _unique_strict aggregates' check them too, PostgreSQL's); null: not kept.
Expected<void> json_object_agg_step(std::string& acc, const Value& key, const Value& v, bool strict, bool jsonb,
                                    std::string* skipped = nullptr);
// `unique`: a key twice an error (the _unique aggregates'), jsonb's naming no key.
Expected<Value> json_agg_result(std::string_view acc, bool object, bool unique, TypeId t, TextPool& pool,
                                std::string_view skipped = {});

// The session's state a path needs (J3.3): its time zone (the *_tz functions'),
// a sink of its warnings.
struct JsonEnv {
    const TimeZone* zone{};
    std::vector<Notice>* notices{};
};

// JSON_EXISTS, JSON_VALUE, JSON_QUERY's run (J4.2, ExecEvalJsonExprPath): a value (of
// `ret`, NULL too), no item (ON EMPTY's case) or an error ON ERROR replaces (`error`;
// with ON ERROR ERROR the call fails instead).
struct JsonExprOut {
    enum class K: uint8_t { value, empty, error };
    K k{K::value};
    Value v;
    std::optional<Error> error;
};
// `op`: 0 exists, 1 value, 2 query; `wrapper`: 0 none, 1 unconditional, 2 conditional.
Expected<JsonExprOut> json_expr_run(uint8_t op, uint8_t wrapper, bool omit_quotes, bool throw_errors, const Value& item,
                                    const Value& path, std::span<const std::string> names, std::span<const Value> vars,
                                    SqlType ret, TextPool& pool, const JsonEnv& env, std::string_view column = {});
// PASSING's values as a path's variables: datetimes items of their own, the others a
// jsonb object of their JSON.
struct JsonPathVars {
    std::vector<jsonpath::DatetimeVar> datetimes;
    std::string image;
};
Expected<JsonPathVars> json_path_vars(std::span<const std::string> names, std::span<const Value> vars);
// A jsonb (JSON_QUERY's result, a jsonb DEFAULT, EMPTY ARRAY's '[]') as `ret`
// (PostgreSQL's json_populate_type); its failure an error ON ERROR replaces.
// A boolean (JSON_EXISTS', TRUE, FALSE ON ERROR's) as `ret`; a failure soft.
JsonExprOut json_bool_as(bool b, SqlType ret, TextPool& pool);
Expected<JsonExprOut> json_expr_coerce(std::string_view image, bool omit_quotes, SqlType ret, TextPool& pool);

// The operation over its arguments (after the operation's code); `result` the
// call's type. Strict: a NULL argument gives NULL.
Expected<Value> json_call(JsonFn fn, std::span<const Value> args, SqlType result, TextPool& pool, const JsonEnv& env = {});

// The set-returning functions' rows: json(b)_each(_text), json(b)_object_keys,
// json(b)_array_elements(_text), jsonb_path_query(target, path, vars, silent) (J3.2).
// A row is its values (one, or key and value).
enum class JsonSrf: uint8_t { each, each_text, object_keys, array_elements, array_elements_text, path_query };
Expected<std::vector<std::vector<Value>>> json_rows(JsonSrf fn, std::span<const Value> args, TextPool& pool,
                                                   const JsonEnv& env = {});

// PB1 (docs/sql-pgboss-design.md): json[b]_populate_record[set]'s and
// json[b]_to_record[set]'s rows of the columns `fields`: `json` an object
// (`set` false) or an array of objects; `base` the values of absent keys (a
// populate's base row) or null; `fname` the function's name (errors).
Expected<std::vector<std::vector<Value>>> json_populate(const Value& json, std::span<const RecordField> fields, const std::vector<Value>* base,
                                                        bool set, std::string_view fname, TextPool& pool);

// PB1: a base record's fields against a column definition list (execSRF.c's
// tupledesc_match: 42804).
Expected<void> row_shape_matched(std::span<const RecordField> got, std::span<const RecordField> want);

// PB1: a record of no type's fields as its value has them (a column of
// ROW(...)s of several shapes): the static shape's where they agree, else f1, f2, ...
std::vector<RecordField> record_value_fields(std::span<const Value> values, int32_t shape);

// PB1: json_to_record 0, jsonb_ +1, _recordset +2, json_populate_ +4; -1: another name.
int json_record_fn(std::string_view name) noexcept;
std::string_view json_record_fn_name(int code) noexcept;

// PostgreSQL's name of the function a JsonSrf is for the type (errors).
std::string_view json_srf_name(JsonSrf fn, TypeId t) noexcept;

// The set-returning function of a name, and whether it is jsonb's.
std::optional<std::pair<JsonSrf, bool>> json_srf_of(std::string_view name) noexcept;

// Its rows' columns, PostgreSQL's names (a function of one column: its own name).
std::vector<RecordField> json_srf_columns(JsonSrf fn, SqlType jt);

}
