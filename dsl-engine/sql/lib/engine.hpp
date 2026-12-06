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

// The SQL engine's insides (docs/sql-engine-design.md, 6.1): the catalog and the
// tables over a Memoria store, bound expressions, plans and their interpreter.
// Private to MemoriaSql.

#pragma once

#include "rows.hpp"

#include <memoria/sql/ast.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <memoria/core/error.hpp>

#include <functional>
#include <map>
#include <optional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memoria::sql {

// An error with PostgreSQL's SQLSTATE: "<message> (SQLSTATE <state>)".
Unexpected sql_error(std::string_view state, std::string message);
// One at a byte offset of the statement's text (S1).
Unexpected sql_error_at(std::string_view state, std::string message, uint32_t pos);
// The SQL error with the position, unless it has one or is not an SQL error.
Error with_position(Error&& e, uint32_t pos);

// ---- the catalog

struct Column {
    std::string name;
    SqlType type;
    bool not_null{};
    ast::ExprP default_;
};

struct UniqueKey {
    std::string name;        // the constraint's or the index's name
    std::vector<int> cols;
    uint64_t ctr{};          // its index's container; 0: none (a key of several columns, C10);
                             // the table's own when the table is clustered by it (T1, T-f)
    bool primary{};          // the PRIMARY KEY
};

// A relation's key in the engine's catalog: its schema's OID and its name
// (docs/sql-tables-design.md, T-c3); never shown. The system schemas' OIDs.
inline constexpr uint64_t PgCatalogOid = 3;
inline constexpr uint64_t PublicOid = 4;
inline constexpr uint64_t InformationSchemaOid = 5;
std::string rel_key(uint64_t schema, std::string_view name);
uint64_t key_schema(std::string_view key) noexcept;

struct Table {
    std::string name;
    uint64_t schema{};                 // its schema's OID
    std::vector<Column> cols;
    std::vector<UniqueKey> uniques;   // the primary key first
    struct Check {
        std::string name;
        ast::ExprP expr;              // over the table's row, bound per statement
    };
    std::vector<Check> checks;        // CHECK constraints (docs 6.6)
    uint64_t ctr{};                    // the heap's container number
    uint64_t oid{};                    // its object in the catalog (T7)
    int64_t next_rowid{1};             // the heap's next_rid(): the next row's RID (T2); clustered: rows + 1
    int cluster{-1};                   // clustered (T1, T-f): the key's column, a row's RID its value
    uint64_t large{};                  // the large-value table's container (T6, T-g); 0: none yet
    std::string sql;

    int find(std::string_view col) const noexcept;
};

struct Index {
    std::string name;
    uint64_t schema{};       // its table's
    std::string table;       // its table's key (rel_key)
    std::vector<int> cols;
    bool unique{};
    std::string sql;
    uint64_t ctr{};          // Set<Varchar> of the columns' values and the RID as ordered bytes (T3); 0: none
    uint64_t oid{};          // its object in the catalog (T7)
};

// Columns that can have an index container: any (T3: every type has ordered bytes).
bool indexable(const Table& t, const std::vector<int>& cols);

struct View {
    std::string name;
    uint64_t schema{};               // its schema's OID
    std::vector<std::string> cols;
    ast::QueryP query;
    std::string sql;                 // its relations qualified by their schemas (T-c3)
    uint64_t oid{};                  // its object in the catalog (T7)
};

class Storage;

// ---- bound expressions

enum class Fn: uint8_t {
    add, sub, mul, div, mod, pow, neg, concat,
    eq, ne, lt, le, gt, ge,
    and_, or_, not_,
    abs, length, lower, upper, substr, coalesce, nullif, round, trunc, sign, greatest, least,
    replace, position, ltrim, rtrim, btrim, char_length, regex, regex_i, ceil, floor, sqrt, power, exp, ln, mod_fn,
    // Q6 (6.5, R6)
    concat_fn, concat_ws, split_part, left, right, repeat, reverse, starts_with, lpad, rpad, initcap,
    md5, to_hex, div_int, log, log_base, pi, chr, ascii, cbrt, degrees, radians, gcd, lcm,
    // R5 (6.5): dates, times, intervals, bytes
    date_pli, date_mii, date_mi, ts_pl_iv, ts_mi_iv, ts_mi, date_pl_time, time_pl_iv, time_mi_iv, time_mi,
    iv_pl, iv_mi, iv_mul, iv_div, iv_neg, extract, date_part, date_trunc, now_fn, make_date, make_time,
    make_timestamp, to_timestamp, age, justify_days, justify_hours, justify_interval,
    bytea_concat, octet_length, encode, decode, get_byte, bytea_substr,
    // T-d: a relation's bytes in the store (args: its name, the part: RelPart)
    relation_size,
    // docs/sql-pg-compat-design.md, P1: arrays
    array_ctor, subscript, array_slice, array_cat, array_append, array_prepend, array_contains, array_overlap,
    array_length, cardinality, array_lower, array_upper, array_ndims, array_position, array_to_string,
    string_to_array,
    // P4: integers' bitwise operators
    bit_and, bit_or, bit_xor, bit_shl, bit_shr, bit_not,
    // P4: the session's facts (args: SessionFact, then the call's), settings
    session_fact, current_setting, set_config,
    // P4: a value to a reg type (the result's), its name or OID looked up
    reg_in,
    // P4: the catalog's functions
    format_type, pg_get_indexdef, table_is_visible, type_is_visible, pg_get_constraintdef, function_result,
    get_userbyid, get_viewdef, encoding_to_char, function_args, size_pretty, object_visible,
    // P2: ROW(args...) (its shape the type's mod); args[0]'s field args[1] (an int4 constant)
    record_ctor, record_field,
};

// Fn::session_fact's first argument.
enum class SessionFact: uint8_t { user, database, schema, schemas, version };

// What pg_*_size counts: the heap, the indexes, both.
enum class RelPart: uint8_t { heap, indexes, total, table, large_count };

enum class BK: uint8_t {
    constant,
    column,      // index: the slot of the current row
    outer,       // index: the slot of the innermost correlation frame
    param,       // index: 0-based
    call,        // fn, args
    case_,       // args: [operand?] when/then pairs; else_; flag: has an operand
    cast,        // args[0] to type
    is_null,     // args[0]; negated
    is_bool,     // args[0]; flag: true or false; negated
    is_distinct, // args[0..1]; negated
    in_list,     // args[0] in args[1..]; negated
    like,        // args[0..2]; negated; flag: ilike
    exists,      // sub; args: correlation
    scalar_sub,  // sub; args: correlation
    in_sub,      // lhs in sub; args: correlation; negated
    agg,         // index: the aggregate of the query being bound (replaced by a slot)
    dl,          // a Datalog functor (5.5): dl, args; Soufflé's semantics, NULL a failure
    window,      // index: the window function of the query being bound (replaced by a slot)
    // docs/sql-pg-compat-design.md
    any_array,   // args[0] fn ANY (args[1], an array); negated: ALL
    array_sub,   // ARRAY(sub): the subquery's values; args: correlation
    srf,         // index: the select list's set-returning function (replaced by a slot of
                 // the project_set node, P3)
};

// Datalog's functors (5.5), as Soufflé evaluates them.
enum class DlFn: uint8_t {
    eq, ne, lt, le, gt, ge,
    add, sub, mul, div, mod, pow, min, max, neg,
    band, bor, bxor, bshl, bshr, bshru, bnot,
    land, lor, lxor, lnot,
    cat, strlen, substr, ord, to_number, to_string, to_unsigned, to_float,
    match, contains, true_, false_, not_, autoinc,
};

struct Plan;
struct BExpr;
using BExprP = std::shared_ptr<BExpr>;
using PlanP = std::shared_ptr<Plan>;

struct BExpr {
    BK kind{};
    SqlType type{};
    Value val;
    int index{};
    Fn fn{};
    DlFn dl{};
    bool negated{};
    bool flag{};
    std::vector<BExprP> args;
    BExprP else_;
    BExprP lhs;
    std::vector<BExprP> items;   // in_sub of a row value: its items (lhs empty)
    PlanP sub;
    std::string key;     // a canonical text: equal keys, equal expressions
    std::string name;    // a column's qualified name, for messages
};

// SQL's aggregates, and Datalog's (5.5): count and sum of nothing are 0; min,
// max and mean of nothing are NULL (a failure).
enum class AggFn: uint8_t {
    count_star, count, sum, avg, min, max,
    string_agg, bool_and, bool_or, var_samp, var_pop, stddev_samp, stddev_pop,   // Q6 (6.5, R6)
    array_agg,   // docs/sql-pg-compat-design.md, P1
    dl_count, dl_sum, dl_min, dl_max, dl_mean,
};

// SQL's aggregates by name (count(*) is count's).
std::optional<AggFn> sql_agg_of(std::string_view name);

struct AggSpec {
    AggFn fn{};
    bool distinct{};
    BExprP arg;
    BExprP arg2;    // string_agg's delimiter
    std::vector<BExprP> order;   // ORDER BY in the call: the rows accumulated in its order
    std::vector<bool> desc, nulls_first;
    BExprP filter;  // FILTER (WHERE ...): rows it is not true for are not accumulated
    SqlType type;   // the result's
    // dl_min, dl_max: values of the extremum's row, output after the aggregate's.
    std::vector<BExprP> witnesses;
};

class Relation;

// A relation of the table model (3.2) attached by name (6.5, R3): read by queries
// as a table, through its access patterns.
struct External {
    std::string name;
    std::shared_ptr<const tables::Relation> rel;
    std::vector<SqlType> types;
    std::vector<std::string> cols;
};

// The plan's tree, a line a node (EXPLAIN).
std::vector<std::string> explain(const struct Plan& p);

Expected<std::shared_ptr<External>> make_external(std::string name, std::shared_ptr<const tables::Relation> rel);
struct Plan;
struct Ctx;
Expected<bool> run_external(const Plan& p, std::span<const Value> row, Ctx& ctx,
                            const std::function<Expected<bool> (std::span<const Value>)>& sink);
// The access pattern with nothing bound, or -1.
int32_t scan_pattern_of(const External& e);

// Window functions (Q6): ranking, offsets, values of the frame, aggregates.
enum class WinFn: uint8_t {
    row_number, rank, dense_rank, percent_rank, cume_dist, ntile,
    lag, lead, first_value, last_value, nth_value, aggregate,
};

struct WinBound {
    ast::BoundKind kind{ast::BoundKind::current};
    BExprP n;   // preceding, following: an offset (rows)
};

struct WinSpec {
    WinFn fn{};
    std::vector<BExprP> args;
    AggSpec agg;                       // fn == aggregate
    std::vector<BExprP> partition;
    std::vector<BExprP> order;
    std::vector<bool> desc, nulls_first;
    ast::FrameMode mode{ast::FrameMode::none};
    WinBound start{ast::BoundKind::unbounded_preceding, nullptr};
    WinBound end{ast::BoundKind::current, nullptr};
    SqlType type;
};

// ---- plans

enum class PK: uint8_t {
    one,        // one row of no columns
    scan,       // table; with `index`: the rows whose index's leading columns bind_cols
                // equal exprs (over no slots, or over the input row in a bind_join)
    values,     // rows
    filter,     // in; pred
    project,    // in; exprs
    join,       // in, in2; join; pred (on the joined row); exprs/exprs2: hash keys of the left and right
    aggregate,  // in; exprs: the groups; aggs
    sort,       // in; exprs: keys; desc; nulls_first
    limit,      // in; limit, offset
    distinct,   // in; ndistinct: the leading columns that decide (DISTINCT ON), 0 all
    setop,      // in, in2; setop, all
    recursive,  // in: the anchor, in2: the recursive term; cte; all
    worktable,  // cte
    // Datalog's (5.5):
    lookup,     // in; rel, read; exprs: the key's values of key_cols; take: columns appended;
                // equal: pairs of the relation's columns that must be equal; mode
    extend,     // in; exprs appended (a NULL drops the row)
    range,      // in; exprs: from, to[, step]; a row per value, appended (Soufflé's,
                // `to` excluded; with `series`, SQL's generate_series: included)
    apply,      // in; in2 per input row, its rows appended (a NULL drops the row); the
                // input row is the correlation frame
    window,     // in; wins: a column appended per window function
    external,   // ext opened with `pattern`, its columns bind_cols equal to exprs (no slots)
    bind_join,  // in; in2 an external, or a scan by an index, whose exprs are over in's
                // row, read per row; pred
    project_set,  // in; srfs: a column appended each, their rows side by side per input row,
                  // the shorter padded with NULL (PostgreSQL's ProjectSet, P3)
    lateral,    // in; in2 run per input row, exprs (over in's row) its correlation frame;
                // join inner or left (no rows: NULLs); pred over the joined row.
                // The binder's unit: in empty, exprs over the FROM's canonical slots
};

// count: the input row once with ctx.weight times the number of matches (a
// counting term's semi-join, 8.2: the derivations counted, not listed).
enum class LookupMode: uint8_t { join, semi, anti, count };
// Which rows of the relation a lookup reads (8.2): the present state (NEW,
// also the only one out of a step), the state before the step (OLD), the
// step's changes (each with its weight in ctx.weight), or the changes of a
// negated literal's truth (the keys whose presence changed, weight negated).
enum class LookupView: uint8_t { cur, old, delta, neg_delta };

// A compiled push fragment (9.1, J2): its input's plan and its function.
struct JitFragment;

// A set-returning function of a select list (docs/sql-pg-compat-design.md, P3).
struct SrfCall {
    enum class Kind: uint8_t {
        series,        // generate_series(from, to[, step]) of integers or numerics
        unnest,        // unnest(array)
        expand_array,  // information_schema._pg_expandarray(array): records (x, n)
        none,          // no rows (pg_partition_ancestors: no partitions here)
    };
    Kind kind{};
    std::vector<BExprP> args;
    SqlType type;
};

struct Plan {
    PK kind{};
    std::vector<SqlType> types;
    std::vector<std::string> names;
    std::vector<ColumnOrigin> origins;   // a SELECT's: its columns' (empty: none)
    PlanP in, in2;
    std::shared_ptr<Table> table;
    // A table scan's columns the query reads (the binder marks them as it
    // resolves names); the others are not decoded. Null: all.
    std::shared_ptr<std::vector<uint8_t>> cols_used;
    bool series{};   // range: generate_series (to included, step 1, a zero step an error)
    bool unnest{};    // PK::range: unnest(exprs[0]), the array's elements (docs/sql-pg-compat-design.md, P1)
    std::vector<SrfCall> srfs;   // project_set's
    std::vector<std::vector<BExprP>> rows;
    BExprP pred;
    std::vector<BExprP> exprs, exprs2;
    std::vector<AggSpec> aggs;
    std::vector<bool> desc;
    std::vector<bool> nulls_first;
    ast::JoinKind join{};
    ast::SetOp setop{};
    bool all{};
    BExprP limit, offset;
    int ndistinct{};
    int cte{};
    // lookup
    Relation* rel{};
    bool delta{};                   // the rows [mark, hi), else [0, hi)
    LookupMode mode{};
    std::vector<uint32_t> key_cols;
    std::vector<uint32_t> take;
    std::vector<std::pair<uint32_t, uint32_t>> equal;
    std::vector<WinSpec> wins;
    std::shared_ptr<const External> ext;
    int32_t pattern{-1};
    std::vector<uint32_t> bind_cols;
    uint64_t index{};                 // scan: the index container (C5), 0 none
    BExprP lo, hi;                    // scan by an index: the range of the column after bind_cols
    bool lo_strict{}, hi_strict{};
    std::vector<BExprP> in_items;     // scan by an index: or that column's values (IN)
    // Set by jit_compile: this node is the top of a compiled fragment.
    std::shared_ptr<JitFragment> jit;
    mutable int64_t index_slot{-1};   // lookup: the relation's index of key_cols
    LookupView view{};
    int8_t sign{1};                   // delta: the weight's sign (a negated literal's -1)
    std::vector<uint32_t> neg_cols;   // neg_delta: the columns whose values decide presence
};

// ---- reads by an index (C5, 12.1)

// An index's leading columns bound by equalities: the index, the columns, their
// values, and the rows estimated. ctr 0: none.
struct IndexRead {
    uint64_t ctr{};
    std::vector<uint32_t> cols;   // bound by equalities; then the range's column, when lo or hi
    std::vector<BExprP> vals;
    BExprP lo, hi;                // the range of the column after the equalities
    bool lo_strict{}, hi_strict{};
    std::vector<BExprP> in_items; // or its values (IN): a lookup each
    int64_t est{};
};

// A conjunct `column op value` (op: eq, lt, le, gt, ge; the column on the
// left), or `column IN (items)` (op eq, items).
struct ColumnBound {
    uint32_t col{};
    Fn op{};
    BExprP val;
    std::vector<BExprP> items;
};

// Whether a value of `val`'s type keys an index of a `col` column alike: the
// same type, or integers.
bool key_compatible(SqlType col, SqlType val);
// The index of `t` whose leading columns the (column, value) equalities bind
// with the fewest rows estimated (a unique key bound whole: 1); with
// `need_from` < eqs.size(), one of eqs[need_from..] must be among them.
IndexRead choose_index(Storage& st, const Table& t, const std::vector<std::pair<uint32_t, BExprP>>& eqs, size_t need_from,
                       const std::vector<ColumnBound>& ranges = {});
// The conjuncts `column < value` (<=, >, >=) and `column IN (values)` of a
// predicate over a table's row, the values over no column, as ColumnBounds.
// `values_ok(slots)`: whether a bound over those slots is taken (by default,
// one over none: a constant or a parameter).
std::vector<ColumnBound> column_ranges(const BExprP& pred,
                                       const std::function<bool (const std::vector<int>&)>& values_ok = {});
// The conjuncts `column = value` of a predicate over a table's row, the value
// over no column.
std::vector<std::pair<uint32_t, BExprP>> column_equalities(const BExprP& pred);

// ---- execution

// The row ids an index read finds (C5): the leading columns equal to `eq`'s
// values, then the next column within [lo, hi] or one of `in_items`; over
// `outer`; sorted, without repeats.
Expected<std::vector<int64_t>> index_row_ids(Storage& st, uint64_t ctr, const std::vector<BExprP>& eq,
                                             const BExprP& lo, bool lo_strict, const BExprP& hi, bool hi_strict,
                                             const std::vector<BExprP>& in_items, RowRef outer, Ctx& ctx);

struct SubResult {
    bool done{};
    Value scalar;               // its string in the statement's pool
    bool exists{};
    RowSet set;                 // IN's values (rows of a row value's IN without NULLs)
    bool has_null{};
    std::vector<Row> partial;   // a row value's IN: the rows with NULLs, their strings in the cache's pool
};

// A subquery's results by its correlation values (6.3): the keys in a RowSet,
// a result per key.
struct SubCache {
    RowSet keys;
    std::vector<std::unique_ptr<SubResult>> results;
    TextPool pool;              // the results' strings
};

// The state of Datalog's functors: autoinc's counter, match's patterns.
struct DlState;

// The session's settings as a statement reads and writes them
// (current_setting, set_config: docs/sql-pg-compat-design.md, P4).
class Session {
public:
    virtual ~Session() = default;
    virtual Expected<std::string> show(std::string_view name) const = 0;
    virtual Expected<void> set(std::string_view name, std::string_view value) = 0;
    // Its SQL cursors (pg_cursors); none: no DECLARE yet.
    virtual const Cursors* cursors() const { return nullptr; }
    // Its prepared statements (pg_prepared_statements).
    struct PreparedInfo {
        std::string name, statement;
        std::vector<SqlType> params, results;
        bool from_sql{};
    };
    virtual std::vector<PreparedInfo> prepared() const { return {}; }
};

struct Ctx {
    Storage* st;                      // none for Datalog (5.5)
    TextPool& pool;
    const std::vector<Value>& params;
    std::vector<const Value*> corr;   // the correlation frames' values
    std::unordered_map<const BExpr*, SubCache> subs;
    // A recursive CTE's work table: rows [from, to) of its log.
    struct WorkTable {
        const Rows* rows{};
        size_t from{}, to{};
    };
    std::unordered_map<int, WorkTable> worktables;
    DlState* dl{};
    int64_t weight{1};                // the delta row's weight of the derivation being made (8.2)
    int64_t now{INT64_MIN};           // now(): the statement's first call's clock (a timestamptz)
    Session* session{};               // none for Datalog
};

using Sink = std::function<Expected<bool> (RowRef)>;

// Pushes the plan's rows into the sink; false when the sink stopped it.
Expected<bool> run(const Plan& p, Ctx& ctx, const Sink& sink);
Expected<Value> eval(const BExpr& e, RowRef row, Ctx& ctx);
// A predicate's value: true only for a true (NULL is false).
Expected<bool> eval_pred(const BExpr& e, RowRef row, Ctx& ctx);
// ---- the JIT (9.1)

enum class JitMode: uint8_t { off, on, auto_ };
// MEMORIA_SQL_JIT: off, on or auto (the default; also when the build has no JIT: off).
JitMode jit_mode_from_env() noexcept;
bool jit_available() noexcept;
// Compiles the fragments of a plan's tree (the nodes' `jit`); false when
// nothing was compiled (no JIT in the build, or no fragment worth it).
bool jit_compile(Plan& root);
// The same for several plans, in one module (cheaper per plan).
bool jit_compile(std::span<Plan* const> roots);
// Runs a node whose `jit` is set.
Expected<bool> jit_run(const Plan& p, Ctx& ctx, const Sink& sink);

// A Datalog functor (BK::dl).
Expected<Value> eval_dl(const BExpr& e, RowRef row, Ctx& ctx);

// The value as a string kept in the pool (a view into a scan's leaf, a
// parameter's text).
Value own(const Value& v, TextPool& pool);

// ---- the binder

struct Bound {
    PlanP plan;
};

class Binder {
public:
    Binder(Storage& st, TextPool& pool, std::vector<SqlType>& params): st_(st), pool_(pool), params_(params) {}

    Expected<PlanP> bind_query(const ast::Query& q);
    // An expression over no tables (a DEFAULT, VALUES of an INSERT).
    Expected<BExprP> bind_scalar(const ast::Expr& e);
    // An expression over one table's row (UPDATE's SET and WHERE, DELETE's WHERE).
    Expected<BExprP> bind_over_table(const ast::Expr& e, const Table& t, const std::string& alias);
    // An expression over the table's row followed by a row of its columns named
    // `alias2` (ON CONFLICT's `excluded`, docs 6.6).
    Expected<BExprP> bind_over_tables(const ast::Expr& e, const Table& t, const std::string& alias, const std::string& alias2);
    // A RETURNING list over the table's row: its expressions, names, types.
    struct Returning {
        std::vector<BExprP> exprs;
        std::vector<std::string> names;
        std::vector<SqlType> types;
    };
    Expected<Returning> bind_returning(std::span<const ast::SelectItem> items, const Table& t, const std::string& alias);
    // A table's CHECK constraints over its row: (name, boolean expression).
    using Checks = std::vector<std::pair<std::string, BExprP>>;
    Expected<Checks> bind_checks(const Table& t);
    // The expression converted to a column's type, PostgreSQL's assignment.
    Expected<BExprP> coerce_assign(BExprP e, SqlType to, const std::string& col);

    struct Scope;
    struct CteDef;

private:
    Expected<PlanP> query(const ast::Query& q, Scope* parent, std::vector<BExprP>* corr);
    Expected<PlanP> set_query(const ast::Query& q, Scope* parent, std::vector<BExprP>* corr);
    Expected<PlanP> select(const ast::Query& q, Scope* parent, std::vector<BExprP>* corr);
    Expected<PlanP> from_clause(const ast::Query& q, Scope& s);
    Expected<PlanP> from_item(const ast::TableRef& t, Scope& s, std::vector<BExprP>& conjuncts, bool flatten,
                              std::vector<struct Unit>* units);
    Expected<PlanP> relation(const ast::TableRef& t, Scope& s);
    Expected<PlanP> relation_body(const ast::TableRef& t, Scope& s);
    int view_depth_ = 0;   // binding a view's query: its positions are its own text's
    // The string literals' positions (each kept, so that its address is not another's).
    std::unordered_map<const BExpr*, std::pair<BExprP, ast::Pos>> literal_pos_;
    Expected<PlanP> cte_plan(CteDef& c);
    Expected<BExprP> resolve(const std::string& qual, const std::string& name, Scope& s, ast::Pos pos);
    // An expression; its error at its position (S1) unless an inner one gave one.
    Expected<BExprP> expr(const ast::Expr& e, Scope& s);
    Expected<BExprP> expr_body(const ast::Expr& e, Scope& s);
    Expected<BExprP> column(const ast::Expr& e, Scope& s);
    Expected<BExprP> func(const ast::Expr& e, Scope& s);
    Expected<BExprP> window(const ast::Expr& e, Scope& s);
    Expected<void> agg_type(AggSpec& spec, const std::string& name);
    Expected<BExprP> subquery(const ast::Expr& e, Scope& s);
    Expected<BExprP> binop(std::string_view op, BExprP a, BExprP b);
    // Arrays' operators, constructor, subscripts, quantified comparisons, functions.
    Expected<BExprP> array_binop(std::string_view op, BExprP a, BExprP b);
    Expected<BExprP> array_expr(const ast::Expr& e, Scope& s);
    Expected<BExprP> array_func(const std::string& name, std::vector<BExprP>& args, bool& found);
    Expected<BExprP> coerce(BExprP e, SqlType to);
    Expected<BExprP> boolean(BExprP e, std::string_view ctx);
    Expected<std::vector<BExprP>> unify(std::vector<BExprP> es, std::string_view ctx);
    // A subquery's or a CTE's columns of type unknown as text (PostgreSQL's
    // resolveTargetListUnknowns).
    Expected<PlanP> unknowns_as_text(PlanP p);

    Storage& st_;
    TextPool& pool_;
    std::vector<SqlType>& params_;
    int next_cte_{1};
    std::vector<CteDef*> cte_env_;
};

// The declared table of a CREATE TABLE.
Expected<std::shared_ptr<Table>> table_of(const ast::Stmt& s);
// An ALTER TABLE's change of a table's definition (T-h): applied when it runs
// and when the catalog is read (a table's SQL is its CREATE TABLE and the
// ALTERs since, applied in turn). The SQL is appended to t.sql.
Expected<void> apply_alter(Table& t, const ast::Stmt& s);

// Rebuilds the key of an expression from its parts.
void set_key(BExpr& e);
// A copy of the expression whose slots are mapped by `map` (slot -> new slot).
BExprP remap(const BExprP& e, const std::vector<int>& map);
// The slots of the current row the expression reads.
void slots_of(const BExpr& e, std::vector<int>& out);

// ---- storage

class Storage {
public:
    static Expected<std::unique_ptr<Storage>> create();
    // The database of the file (a memory store's image), or a new one written
    // there by save() (T-i).
    static Expected<std::unique_ptr<Storage>> open(std::string path);
    ~Storage();

    // The store to its file (written aside, then renamed over it); outside a
    // transaction. Nothing to do for a database without a file.
    Expected<void> save();
    const std::string& path() const noexcept { return path_; }
    bool dirty() const noexcept { return dirty_; }

    // A statement's bounds: outside a transaction a statement is one (its
    // branch committed at the end, dropped on an error).
    Expected<void> begin_statement();
    Expected<void> end_statement(bool ok, bool wrote = true);

    Expected<void> begin();
    Expected<void> commit();
    Expected<void> rollback();
    bool in_transaction() const noexcept { return explicit_; }

    // Savepoints (C12, 12.1): a savepoint is the transaction's snapshot
    // committed and branched again; ROLLBACK TO drops the branch and branches
    // the savepoint's snapshot anew. PostgreSQL's errors: 25P01 outside a
    // transaction, 3B001 for a name not there.
    Expected<void> savepoint(std::string_view name);
    Expected<void> rollback_to(std::string_view name);
    Expected<void> release(std::string_view name);

    // A failed statement in a transaction aborts it (PostgreSQL's): until
    // ROLLBACK or ROLLBACK TO, statements fail with 25P02, and COMMIT rolls back.
    bool aborted() const noexcept { return aborted_; }
    void abort() noexcept { aborted_ = explicit_; }

    // The catalog: changes bump the version (plans bound before rebind). The
    // relations are by key (rel_key): resolve() gives it.
    uint64_t version() const noexcept { return version_; }
    std::shared_ptr<Table> table(std::string_view key) const;
    const View* view(std::string_view key) const;
    std::shared_ptr<const External> external(std::string_view key) const;
    // An external relation, in pg_catalog (or `schema`): the database's for its life.
    Expected<void> attach(std::shared_ptr<const External> e, uint64_t schema = PgCatalogOid);

    // The catalog as it is, for pg_catalog's and information_schema's
    // relations (T-c4); valid while the catalog does not change.
    struct Contents {
        std::vector<std::pair<std::string, uint64_t>> schemas;   // name, OID
        std::vector<std::shared_ptr<const Table>> tables;
        std::vector<const View*> views;
        std::vector<const Index*> indexes;
        std::vector<std::pair<uint64_t, std::shared_ptr<const External>>> externals;   // schema, relation
    };
    Contents contents() const;
    const Index* index(std::string_view key) const;
    // The views that read the relation (a table or a view), by the catalog's
    // reverse references (T7): their keys and OIDs.
    Expected<std::vector<std::pair<std::string, uint64_t>>> dependents(std::string_view key) const;

    // Schemas (T-c3). The search path is the session's (SET search_path), its
    // changes undone by ROLLBACK as PostgreSQL's; pg_catalog is searched
    // first unless the path names it.
    std::optional<uint64_t> schema_oid(std::string_view name) const;
    std::string schema_name(uint64_t oid) const;

    // PostgreSQL's OIDs (docs/sql-pg-compat-design.md, P4): an object's, 32
    // bits, apart from its RID (the catalog's key, the `oid` members here). 0: none.
    uint32_t pg_oid(uint64_t rid) const;
    std::optional<uint64_t> rid_of_pg_oid(uint32_t oid) const;
    // The OID of a thing of a relation that has no object of its own: given on
    // the first ask, for the session. `kind`: 'i' a unique key's index (a
    // clustered table's primary key, a key of several columns), 'c' a
    // constraint, 'd' a column's default, 't' the row type, 'a' its array.
    uint32_t key_pg_oid(uint64_t rel, char kind, std::string_view name = {}) const;
    // The key of `schema.name`, or of `name` by the search path; empty: none.
    std::string resolve(std::string_view schema, std::string_view name) const;
    // The schemas an unqualified name is looked up in, in order (pg_catalog first
    // unless the path names it).
    std::vector<uint64_t> search_schema_oids() const;
    // A relation's name as PostgreSQL's messages show it: qualified when written so.
    static std::string shown(std::string_view schema, std::string_view name);
    // The schema a relation is made in: the named one, or the first of the
    // search path that exists (3F000 when none).
    Expected<uint64_t> creation_schema(std::string_view schema) const;
    Expected<void> create_schema(std::string_view name);
    // The schema's object removed; its relations are the caller's to drop first.
    Expected<void> drop_schema(std::string_view name);
    // The bytes of a relation's blocks (pg_relation_size and its kin): of its
    // heap, of its indexes (the unique keys' too), or both; an index's own.
    Expected<int64_t> relation_size(std::string_view key, RelPart part);
    // The keys of a schema's tables and views.
    std::vector<std::string> relations_in(uint64_t schema) const;
    const std::vector<std::string>& search_path() const noexcept;
    void set_search_path(std::vector<std::string> path);

    // A relation renamed (ALTER TABLE | VIEW | INDEX ... RENAME TO, T-c2): its
    // document and name; the views that read it read it under the new name.
    Expected<void> rename(std::string_view key, std::string_view to);

    Expected<void> create_table(std::shared_ptr<Table> t);
    Expected<void> drop_table(std::string_view key);
    // Every row removed: the table's containers made anew (TRUNCATE).
    Expected<void> truncate(Table& t);
    Expected<void> create_index(Index ix);
    Expected<void> drop_index(std::string_view key);
    // A view; its SQL's relations are qualified by their schemas here, so that
    // it reads what they named when it was made, whatever the search path.
    Expected<void> create_view(View v);
    // CREATE OR REPLACE VIEW's: the view's definition anew, its object (its OID,
    // the views that read it) kept.
    Expected<void> replace_view(std::string_view key, View v);
    Expected<void> drop_view(std::string_view key);

    // The rows of a table as they are read: fn(rowid, row), the row's strings
    // views into its document, valid during the call; fn must not write to the
    // table. false from fn stops the scan.
    // `used`: the columns decoded (the others NULL); null: all.
    Expected<void> stream(const Table& t, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                          const std::vector<uint8_t>* used = nullptr);
    // The rows of `ids` as stream's (an id not in the table skipped).
    Expected<void> fetch(const Table& t, std::span<const int64_t> ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                         const std::vector<uint8_t>* used = nullptr);
    // A table's indexes: (container, columns), the unique keys' first.
    std::vector<std::pair<uint64_t, std::vector<int>>> indexes_of(const Table& t);
    // The rows of a table read whole into batches (6.3), and their ids: for a
    // statement that writes to the table it reads.
    Expected<std::pair<Rows, std::vector<int64_t>>> read(const Table& t);
    // Those of `ids` only (in increasing order).
    Expected<std::pair<Rows, std::vector<int64_t>>> read(const Table& t, std::span<const int64_t> ids);
    // A row inserted: its RID (a heap's next, a clustered table's key); the
    // indexes follow.
    Expected<int64_t> insert(Table& t, const Row& row);
    // ALTER TABLE (T-h): the table's definition replaced, its rows as they are
    // (a column renamed, one added that the rows read as NULL).
    Expected<void> redefine(std::string_view key, std::shared_ptr<Table> nt);
    // The table made again of the new definition and rows: its containers new,
    // its indexes kept whose columns it still has, the others dropped.
    Expected<void> rebuild(std::string_view key, std::shared_ptr<Table> nt, size_t n,
                           const std::function<void (size_t, Row&)>& row_at);
    // The row of `rid` replaced by `row`: its RID after (a clustered table's
    // row whose key changes moves: removed, then inserted).
    Expected<int64_t> update(Table& t, int64_t rid, const Row& row, const Row& old);
    // Whether an update of `old` to `row` changes the row's RID (a clustered
    // table's key): such updates of a statement remove all their rows first.
    bool moves(const Table& t, const Row& old, const Row& row) const;
    // n rows under new row ids (C15, 12.1): the heap's entries one append,
    // each index's keys sorted and merged (ctr::upsert_sorted). row_at(i, row)
    // is called twice a row, `row` of the table's columns.
    Expected<void> append_rows(Table& t, size_t n, const std::function<void (size_t, Row&)>& row_at);
    Expected<void> remove(const Table& t, int64_t rowid, const Row& old);
    // The row ids whose columns of the index are `key` (none when a value is NULL).
    Expected<std::vector<int64_t>> lookup(uint64_t ctr, std::span<const Value> key);
    // The row ids whose leading columns of the index are `eq` and whose next
    // column is within the bounds (nullptr: unbounded; a NULL bound: none).
    Expected<std::vector<int64_t>> lookup(uint64_t ctr, std::span<const Value> eq, const Value* lo, bool lo_strict,
                                          const Value* hi, bool hi_strict);

private:
    Expected<void> scan(const Table& t, const std::span<const int64_t>* ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                        const std::vector<uint8_t>* used);

    Storage() = default;
    friend class Inspection;
    std::string path_;
    bool dirty_{};
    struct Impl;
    Expected<int64_t> put(Table& t, std::optional<int64_t> rid, const Row& row, const Row* old);
    std::unique_ptr<Impl> impl_;
    bool explicit_{};
    bool aborted_{};
    uint64_t version_{1};
};

// pg_catalog's and information_schema's relations over the catalog (T-c4),
// attached when a store is made.
Expected<void> attach_catalog_relations(Storage& st);

// The relations as the catalog numbers them (pg_class.oid, regclass:
// docs/sql-pg-compat-design.md, P4): tables, views, indexes (a unique key's
// too) and the attached relations, PostgreSQL's OIDs for its system ones.
struct RelationRef {
    uint64_t oid{};
    uint64_t schema{};
    std::string name;
    char kind{};        // r, v, i
};
std::vector<RelationRef> relation_refs(Storage& st);
// An attached relation's OID: PostgreSQL's for its catalog's, else one of
// 10000 + its place among the attached.
uint64_t external_oid(std::string_view name, size_t place);

// An SQL cursor (docs/sql-session-messages-design.md, S3): its query's rows
// taken at DECLARE, and a position: 0 before the first row, size + 1 after
// the last.
struct Cursor {
    std::string name;
    std::string statement;          // its DECLARE's text (pg_cursors)
    std::vector<std::string> names;
    std::vector<SqlType> types;
    Rows rows;
    int64_t pos{};
    bool hold{}, binary{}, scroll{true};   // scroll: may move backward
    bool in_txn{};                  // declared in the transaction in progress
    int64_t created{};              // timestamptz: its DECLARE's time
};

// A session's cursors, by name (Database::Settings::cursors).
struct Cursors {
    std::map<std::string, std::unique_ptr<Cursor>, std::less<>> by_name;
};

// The rows a FETCH (or MOVE) gives, in order, and the cursor moved: PostgreSQL's
// for each direction; 55000 for a move backward of a NO SCROLL cursor.
Expected<std::vector<size_t>> cursor_fetch(Cursor& c, const ast::FetchDef& f);

// The end of a transaction for the session's cursors: WITHOUT HOLD ones closed;
// at a rollback, the WITH HOLD ones declared in it too.
void cursors_at_end(Cursors& cs, bool commit);

// pg_get_keywords()'s rows: the grammar's keywords, 'U' unreserved (names too) or
// 'R' reserved.
struct SqlKeyword {
    std::string_view word;
    char catcode;
    bool bare = false;   // a column label without AS
};
const std::vector<SqlKeyword>& sql_keywords();
// pg_get_indexdef(oid[, column]): CREATE INDEX's text, or a column's name (1-based);
// nothing for an OID of no index.
std::optional<std::string> index_definition(Storage& st, uint64_t oid, int column);
// pg_get_constraintdef(oid): PRIMARY KEY (a), UNIQUE (a, b), CHECK ((expr)).
std::optional<std::string> constraint_definition(Storage& st, uint64_t oid);
// pg_get_viewdef: a view's query as its SQL has it (by its PostgreSQL OID).
std::optional<std::string> view_definition_of(Storage& st, uint64_t oid);
// current_database(), pg_database's: the file's name without its extension, memory in memory.
std::string database_name(const Storage& st);

// The session of the statement that opens the catalog's relations (pg_settings,
// pg_roles: its settings), for the scope's life (run_external's).
class SessionScope {
public:
    explicit SessionScope(const class Session* s) noexcept;
    ~SessionScope();
    SessionScope(const SessionScope&) = delete;
    SessionScope& operator=(const SessionScope&) = delete;

private:
    const class Session* saved_;
};


}
