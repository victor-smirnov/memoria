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
#include "json_ops.hpp"

#include <atomic>
#include <mutex>
#include <memoria/sql/ast.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/timezone.hpp>
#include <memoria/sql/value.hpp>

#include <memoria/core/error.hpp>
#include <memoria/store/device/domain_cache.hpp>

#include <deque>
#include <functional>
#include <set>
#include <map>
#include <optional>
#include <memory>
#include <span>
#include <format>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memoria::sql {
namespace plpgsql {
struct Function;
}
struct ParamScope;
struct NativeFunction;

// An error with PostgreSQL's SQLSTATE: "<message> (SQLSTATE <state>)".
Unexpected sql_error(std::string_view state, std::string message);
// It carries one (an SQL error), not only a store's error code.
bool has_sqlstate(const Error& e);

// A regular expression the engine compiles (ECMAScript's, cached): 2201B with
// pg_regerror's text when it does not.
// The pattern compiles under the regex engine's flags (docs/sql-regex-design.md).
Expected<void> check_regex(std::string_view pattern, int cflags);

// The type a name gives, its modifiers checked as PostgreSQL's typmodin
// (numeric(p, s): 1 <= p <= 1000, -1000 <= s <= 1000; a length at least 1):
// 22023; an unknown name 42704.
Expected<SqlType> type_named(const ast::TypeName& t);

// PostgreSQL's check_stack_depth (Q-R9: a query of 1000 nested parentheses,
// or 20000 `1+`, overflowed a server fiber's stack and killed the server).
// An anchor at each entry (prepare, exec, step) marks the stack's top; a
// recursion (the binder's, eval's) past MaxStackDepth below it is 54001. An
// anchor inside another keeps the outer one's top.
// Statements run on fibers: a deep stack is not an option (K-R10). A deeper
// recursion of user functions than this allows wants the calls' frames in a
// structure of their own (docs/fk-functions-review.md, K-R10), not more stack.
constexpr size_t MaxStackDepth = size_t(2) << 20;
// X-R10: and never closer than this to the stack's real end (the fiber's,
// the thread's: a C API caller's thread may have less than MaxStackDepth),
// what a frame of the deepest check's callees needs.
constexpr size_t StackReserve = size_t(256) << 10;
// Calls of user functions nested in a statement (a net under the stack's
// check: a recursion whose frames are off eval's checks still stops).
constexpr int MaxFnDepth = 4000;
class Session;
class Storage;
class SpillCtr;
class SpillFile;
class RowCodec;

// SS6d (docs/session-store-design.md 7.3.4): rows by number (0, 1, ...) in a
// heap table of the session's results store, whose writer is never
// committed; dropped with this object. Used on the thread that made it.
class RowTable {
public:
    virtual ~RowTable() = default;
    // `n` rows appended after the others, row_at(i) giving the i-th's bytes.
    virtual Expected<void> append(size_t n, const std::function<std::span<const uint8_t> (size_t)>& row_at) = 0;
    // The bytes of row `i` into `out`.
    virtual Expected<void> read(uint64_t i, std::string& out) = 0;
    // Rows [from, from + n) in order, each's bytes to `fn` (valid during the call):
    // one walk, where read() descends the tree for each.
    virtual Expected<void> scan(uint64_t from, uint64_t n, const std::function<void (std::span<const uint8_t>)>& fn) = 0;
    virtual uint64_t size() const noexcept = 0;
};
class StackAnchor {
public:
    StackAnchor() noexcept;
    ~StackAnchor() noexcept;
    StackAnchor(const StackAnchor&) = delete;
    StackAnchor& operator=(const StackAnchor&) = delete;
private:
    const char* prev_{};
    const char* prev_low_{};
    bool locked_{};
};
// Around a call out of the statement that may switch fibers (COPY's streams
// in msqld wait on the socket): another session's statement runs on this
// thread meanwhile, and measures from its own anchor (Q-R21: it measured
// from this one's, a fiber stack apart: 54001, or no check).
//
// The thread's statements run one at a time (P4): the outermost anchor takes
// the thread's statement lock (a fiber mutex), its end releases it. A
// statement's state is the thread's (the anchor, the catalog's session, the
// float digits): another session's statement may run only where a statement
// suspends on purpose, here (a wait for the writer, for durability, for a
// COPY's client), which releases the lock and keeps that state aside. A
// suspension inside the store (a block read) keeps the lock.
struct Ctx;
namespace pgre_raw {
struct RegexThreadState {
    Ctx* ctx{};
    std::optional<Error> interrupt;
    uint32_t ticks{};
};
RegexThreadState suspend_regex_state() noexcept;
void resume_regex_state(RegexThreadState&& s) noexcept;
}

class StackSuspend {
public:
    StackSuspend() noexcept;
    ~StackSuspend() noexcept;
    StackSuspend(const StackSuspend&) = delete;
    StackSuspend& operator=(const StackSuspend&) = delete;
private:
    const char* saved_;
    const char* saved_low_;
    const Session* session_;
    Storage* storage_;
    int float_digits_;
    bool locked_;
    pgre_raw::RegexThreadState regex_;
};
std::pair<const Session*, Storage*> session_scope_state() noexcept;
void set_session_scope_state(const Session* s, Storage* st) noexcept;
bool stack_too_deep() noexcept;
Unexpected stack_depth_error();
// The text nests deeper than the parser's stack takes (parentheses,
// brackets, prefix operators): 54001 before it is parsed.
Expected<void> check_nesting(std::string_view source);
// One at a byte offset of the statement's text (S1).
Unexpected sql_error_at(std::string_view state, std::string message, uint32_t pos);
// The SQL error with the position, unless it has one or is not an SQL error.
Error with_position(Error&& e, uint32_t pos);
// The SQL error at the position, its own replaced.
Error repositioned(Error&& e, uint32_t pos);
// The error with a CONTEXT line added after its own (PostgreSQL's error context
// stack, innermost first); its position dropped.
Error with_context(Error&& e, std::string_view context);
// A nested statement's error placed in its text (`shift` bytes before the
// position's start): the text as its internal query, the position as its
// internal position, no position of the outer statement. None placed: as it is.
Error with_query(Error&& e, std::string_view query, int shift = 0);
// An error PostgreSQL reports with no position (a function's, run while the
// plan is made: a cast of a constant): with_position adds none to it.
Error unplaced(Error&& e);

// ---- the catalog

struct Column {
    std::string name;
    SqlType type;
    bool not_null{};
    ast::ExprP default_;
    // PostgreSQL's attnum: given when the column is made, kept when columns
    // before it are dropped (Q-R19: the later columns moved down, a client
    // caching columns by (table, attnum) wrote to another column). 0: its
    // position + 1 (a table not numbered: number_columns()).
    int16_t attnum{};
    // SQ3: an identity column, GENERATED ALWAYS ('a') | BY DEFAULT ('d'); its
    // default (nextval of its sequence) is internal, never shown.
    char identity{};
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
// The relations a query names (schema, name; CTEs' names not), storage.cpp.
std::vector<std::pair<std::string, std::string>> query_relations(const ast::Query& q);
uint64_t key_schema(std::string_view key) noexcept;

// A table's row estimate (P2): a published table is shared by the sessions
// and the workers, its estimate is changed through it by any (an estimate:
// an update lost to a race costs nothing; relaxed, no locked instruction).
class RowEstimate {
public:
    RowEstimate(int64_t v = 1) noexcept: v_(v) {}
    RowEstimate(const RowEstimate& o) noexcept: v_(o.get()) {}
    RowEstimate& operator=(const RowEstimate& o) noexcept { set(o.get()); return *this; }
    const RowEstimate& operator=(int64_t v) const noexcept { set(v); return *this; }
    operator int64_t() const noexcept { return get(); }
    int64_t get() const noexcept { return v_.load(std::memory_order_relaxed); }
    void set(int64_t v) const noexcept { v_.store(v, std::memory_order_relaxed); }
    const RowEstimate& operator+=(int64_t d) const noexcept { set(get() + d); return *this; }
    const RowEstimate& operator-=(int64_t d) const noexcept { set(get() - d); return *this; }
    void operator++(int) const noexcept { set(get() + 1); }
    void operator--(int) const noexcept { set(get() - 1); }
private:
    mutable std::atomic<int64_t> v_;
};

// FK1 (docs/sql-foreign-keys-design.md): a foreign key of a table, a
// catalog object of its own ("fkey"): the tables by OID, the columns by
// attnum, so that renames keep it.
struct ForeignKey {
    std::string name;
    uint64_t oid{};                    // its object in the catalog
    // Columns by attnum (attnum_of(), column_at()): a column dropped before
    // them moves them, not their attnums.
    std::vector<int16_t> cols;         // the child's
    uint64_t parent{};                 // the parent table's OID (the catalog's RID)
    std::vector<int16_t> parent_cols;  // the parent's, a unique key's
    char match{'s'};                   // 's' SIMPLE, 'f' FULL
    char on_delete{'a'}, on_update{'a'};   // 'a' NO ACTION, 'r' RESTRICT, 'c' CASCADE, 'n' SET NULL, 'd' SET DEFAULT
    std::vector<int16_t> delete_set_cols;  // ON DELETE SET NULL | DEFAULT (cols); empty: all of `cols`
    bool deferrable{}, deferred{};
    bool validated{true};
    bool enforced{true};               // NOT ENFORCED (PostgreSQL 18): never checked, no actions
    std::string sql;                   // its ALTER TABLE ... ADD CONSTRAINT as made (names then)
};

// F5 (docs/sql-functions-design.md 7): a trigger, an object of its own
// (kind "trigger", named "<table's RID>:<name>").
struct Function;
struct TriggerWhen {
    std::shared_ptr<const Function> fn;
};
struct Trigger {
    std::string name;
    uint64_t oid{};                    // its object in the catalog
    uint64_t fn{};                     // its function's RID
    char timing{'b'};                  // 'b' BEFORE, 'a' AFTER
    uint8_t events{};                  // ast::TrigInsert | TrigDelete | TrigUpdate | TrigTruncate
    bool row{};                        // FOR EACH ROW
    std::vector<int16_t> update_cols;  // UPDATE OF's columns by attnum
    std::string when;                  // WHEN's condition as written; empty: none
    std::vector<std::string> args;     // the function's arguments (TG_ARGV)
    char enabled{'O'};                 // pg_trigger's tgenabled: 'O', 'D', 'A', 'R'
    // WHEN's condition compiled (a PL/pgSQL expression over NEW and OLD), made
    // at its first firing; shared by the catalog's copies.
    std::shared_ptr<TriggerWhen> when_fn = std::make_shared<TriggerWhen>();
    // Fires in the session: 'O' and 'A' at session_replication_role origin
    // and local, 'R' and 'A' at replica.
    bool fires(bool replica) const noexcept { return enabled == 'A' || enabled == (replica ? 'R' : 'O'); }
};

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
    std::vector<ForeignKey> fkeys;     // FK1: its foreign keys (objects of their own)
    std::vector<Trigger> triggers;     // F5: its triggers, by name
    uint64_t ctr{};                    // the heap's container number
    uint64_t oid{};                    // its object in the catalog (T7)
    RowEstimate size_hint{1};          // the planner's estimate of the rows, plus 1 (a heap's next RID at the load, counted since; the sessions' together, P2); never a RID (P1)
    int cluster{-1};                   // clustered (T1, T-f): the key's column, a row's RID its value
    uint64_t large{};                  // the large-value table's container (T6, T-g); 0: none yet
    std::string sql;
    // The columns ever made (PostgreSQL's relnatts, the dropped ones too):
    // the next one's attnum is natts + 1. Derived from the table's SQL (its
    // CREATE and ALTERs replayed), not stored.
    int16_t natts{};

    int find(std::string_view col) const noexcept;
};

// A table's columns numbered 1.. when they are not (a table made here).
inline void number_columns(Table& t) noexcept
{
    if (t.natts > 0) return;
    for (size_t i = 0; i < t.cols.size(); i++) t.cols[i].attnum = int16_t(i + 1);
    t.natts = int16_t(t.cols.size());
}

// Column i's attnum.
inline int16_t attnum_of(const Table& t, size_t i) noexcept
{
    return t.cols[i].attnum ? t.cols[i].attnum : int16_t(i + 1);
}

// The column of an attnum; -1: none (dropped).
inline int column_at(const Table& t, int16_t attnum) noexcept
{
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (attnum_of(t, i) == attnum) return int(i);
    }
    return -1;
}

// FK1: a foreign key's columns of the table (`parent`: the parent's).
inline std::vector<int> fk_columns(const Table& t, const ForeignKey& fk, bool parent = false)
{
    std::vector<int> r;
    for (int16_t a: parent ? fk.parent_cols : fk.cols) r.push_back(column_at(t, a));
    return r;
}

struct Index {
    std::string name;
    uint64_t schema{};       // its table's
    std::string table;       // its table's key (rel_key)
    std::vector<int> cols;
    bool unique{};
    std::string sql;
    uint64_t ctr{};          // Set<Varchar> of the columns' values and the RID as ordered bytes (T3); 0: none
    uint64_t oid{};          // its object in the catalog (T7)
    // GIN (docs/sql-gin-design.md, G2): one column; the container's keys an entry's
    // (a T3 string) and the RID's.
    bool gin{};
    std::string opclass;     // gin's: jsonb_ops, jsonb_path_ops, array_ops
};

// A table's GIN index, as the planner and the writes see it.
struct GinIndex {
    uint64_t ctr{};
    int col{};
    uint8_t opclass{};       // GinOpclass
    std::string name;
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
    std::vector<Trigger> triggers;   // F5: INSTEAD OF and statement triggers, by name
};

// A sequence's definition (docs/sql-sequences-design.md, SQ1): the catalog's,
// transactional as a table's. Its state (last_value, is_called) is not: the
// store's sessions share it (Storage::nextval).
struct Sequence {
    std::string name;
    uint64_t schema{};               // its schema's OID
    uint64_t oid{};                  // its object in the catalog
    uint64_t ctr{};                  // its state's heap: one row
    TypeId type{TypeId::int8};       // int2, int4 or int8
    int64_t increment{1};
    int64_t min{1};
    int64_t max{INT64_MAX};
    int64_t start{1};
    int64_t cache{1};
    bool cycle{};
    std::string sql;                 // its CREATE SEQUENCE, every option written
    // SQ2 (docs/sql-sequences-design.md, section 5): OWNED BY, the table's
    // object RID and the column's attnum (0: none); the columns whose
    // default is nextval of it (a load makes their defaults again with its
    // name now: a rename of it changes them, PostgreSQL's by OID).
    uint64_t owner{};
    int16_t owner_col{};
    std::vector<std::pair<uint64_t, int16_t>> defaults;
    // SQ3: the owner column's identity sequence (PostgreSQL's internal
    // dependency): dropped with it only; its object's `owner` has a third
    // element 1.
    bool identity{};
};

// A column's default nextval('<name>'::regclass) of a sequence (`shown`: its
// name, qualified when not in public).
ast::ExprP nextval_default(std::string_view shown);
// smallserial, serial, bigserial (serial2, serial4, serial8): the column's
// integer type; none for another name.
std::optional<TypeId> serial_type(std::string_view name) noexcept;

// CREATE SEQUENCE's or ALTER SEQUENCE's options applied to `base` (CREATE's:
// the defaults), PostgreSQL's init_params: their checks (22023, 42601) and its
// defaults by the type and the increment's sign. ALTER's RESTART: `restart`
// set to its value (the start's when none is given), checked against the new
// bounds; `current`: the state's last_value, checked when the bounds change
// (PostgreSQL's "RESTART value (n) cannot be less than MINVALUE (m)").
Expected<Sequence> sequence_of(std::span<const ast::SeqOpt> opts, const Sequence* base,
                               std::optional<int64_t> current, std::optional<int64_t>* restart);
// The definition's CREATE SEQUENCE in `schema`, every option written: the
// catalog object's SQL.
std::string sequence_sql(const Sequence& s, std::string_view schema);
// Its options after AS, every one written (an identity's LIKE copy, SQ3).
std::string sequence_options(const Sequence& s);
// An option as written again (an identity column's in an expanded LIKE, SQ3).
std::string seq_opt_text(const ast::SeqOpt& o);
// A sequence's type's name as PostgreSQL's pg_sequences shows it (smallint, ...).
std::string_view sequence_type_name(TypeId t) noexcept;

class Storage;

// ---- bound expressions

enum class Fn: uint8_t {
    add, sub, mul, div, mod, pow, neg, concat,
    eq, ne, lt, le, gt, ge,
    and_, or_, not_,
    abs, length, lower, upper, substr, coalesce, nullif, round, trunc, sign, greatest, least,
    replace, position, ltrim, rtrim, btrim, char_length, regex, regex_i, ceil, floor, sqrt, power, exp, ln, mod_fn,
    // Q6 (6.5, R6)
    concat_fn, concat_ws, format_fn, quote_literal, quote_nullable, split_part, left, right, repeat, reverse, starts_with, lpad, rpad, initcap,
    md5, to_hex, div_int, log, log_base, pi, chr, ascii, cbrt, degrees, radians, gcd, lcm,
    // J0 (docs/sql-numeric-design.md): numeric's own
    scale, min_scale, trim_scale, factorial, width_bucket,
    // R5 (6.5): dates, times, intervals, bytes
    date_pli, date_mii, date_mi, ts_pl_iv, ts_mi_iv, ts_mi, date_pl_time, time_pl_iv, time_mi_iv, time_mi,
    iv_pl, iv_mi, iv_mul, iv_div, iv_neg, extract, date_part, date_trunc, now_fn, stmt_now, make_date, make_time,
    make_timestamp, to_timestamp, to_timestamp_fmt, to_date_fmt, to_char_fn, age, justify_days, justify_hours, justify_interval,
    bytea_concat, octet_length, encode, decode, get_byte, bytea_substr,
    // T-d: a relation's bytes in the store (args: its name, the part: RelPart)
    relation_size,
    database_size,
    // docs/sql-pg-compat-design.md, P1: arrays
    array_ctor, subscript, array_slice, array_cat, array_append, array_prepend, array_contains, array_overlap,
    array_length, cardinality, array_lower, array_upper, array_ndims, array_position, array_to_string,
    string_to_array,
    // P4: integers' bitwise operators
    bit_and, bit_or, bit_xor, bit_shl, bit_shr, bit_not,
    // P4: the session's facts (args: SessionFact, then the call's), settings
    session_fact, current_setting, set_config,
    // P4: a value to a reg type (the result's), its name or OID looked up
    reg_in, to_reg, quote_ident,
    // P4: the catalog's functions
    format_type, pg_get_indexdef, table_is_visible, type_is_visible, pg_get_constraintdef, pg_get_triggerdef, function_result,
    get_userbyid, get_viewdef, encoding_to_char, function_args, size_pretty, object_visible,
    // P2: ROW(args...) (its shape the type's mod); args[0]'s field args[1] (an int4 constant)
    record_ctor, record_field,
    // J2: json's and jsonb's operators and functions, args[0] the JsonFn (an int4 constant)
    json_fn,
    // PostgreSQL's pg_input_is_valid, pg_input_error_info: args[1]'s type the type
    input_is_valid, input_error_info,
    // V6: GROUPING(args) as bound (regroup replaces it); grouping_bits(gid, i...):
    // the bits of gid's group indexes i, the first the highest
    grouping, grouping_bits,
    // pg_is_other_temp_schema(oid): another session's temporary schema
    is_other_temp_schema,
    // pg_notify(channel, payload); pg_listening_channels()'s array (unnested)
    notify, listening_channels,
    backend_pid,   // pg_backend_pid()
    trigger_depth, // pg_trigger_depth() (F5)
    sleep,         // pg_sleep(float8) (P-R10)
    cancel_backend, terminate_backend,   // pg_cancel_backend(pid), pg_terminate_backend(pid[, timeout]) (P-R10)
    // Sequences (docs/sql-sequences-design.md, SQ1): args[0] the sequence's
    // OID; setval's value and is_called after.
    nextval, currval, lastval, setval, seq_last_value, serial_sequence,
    set_domains,   // msql_set_domains(text) (P3.4)
    backend_thread,   // msql_backend_thread(): the server's thread running the statement (P5d)
    // PostgreSQL's regexp.c (docs/sql-regex-design.md, R2): evaluated by pg_regex.cpp
    regexp_match, regexp_replace, regexp_split, regexp_split_table, regexp_like, regexp_count, regexp_instr, regexp_substr,
    regex_substring,     // substring(text, text): textregexsubstr (R3)
    similar_to_escape,   // similar_to_escape(pattern[, escape]): SIMILAR TO's ARE
    similar_escape,      // similar_escape(pattern, escape): the old one, NULL escape the default
    user,                // a user-defined function (docs/sql-functions-design.md): BExpr::ufn
    functiondef,         // pg_get_functiondef(oid)
    random,              // random(): [0, 1), volatile
};

// Fn::session_fact's first argument.
enum class SessionFact: uint8_t { user, database, schema, schemas, version };

// What pg_*_size counts: the heap, the indexes, both.
enum class RelPart: uint8_t { heap, indexes, total, table, large_count };

// BK::any_array's index: a match's operator, not a comparison's (fn).
constexpr int AnyMatchRegex = 1, AnyMatchLike = 2, AnyMatchFold = 4, AnyMatchNot = 8;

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
    any_array,   // args[0] fn ANY (args[1], an array); negated: ALL; index: AnyMatch* (a match's)
    array_sub,   // ARRAY(sub): the subquery's values; args: correlation
    srf,         // index: the select list's set-returning function (replaced by a slot of
                 // the project_set node, P3)
    // JSON_EXISTS, JSON_VALUE, JSON_QUERY (J4.2): args[0] the context item (jsonb),
    // args[1] the path, args[2..] PASSING's values; lhs ON EMPTY's DEFAULT, else_ ON
    // ERROR's (evaluated when taken); jspec the rest
    json_expr,
};

// Datalog's functors (5.5), as Soufflé evaluates them.
enum class DlFn: uint8_t {
    eq, ne, lt, le, gt, ge,
    add, sub, mul, div, mod, pow, min, max, neg,
    band, bor, bxor, bshl, bshr, bshru, bnot,
    land, lor, lxor, lnot,
    cat, strlen, substr, ord, to_number, to_string, to_unsigned, to_float,
    match, contains, true_, false_, not_, autoinc,
    pack, rec_field,   // V7.2: a record's reference; a record's field (args: the reference, its index)
};

struct Plan;
struct BExpr;
struct GinRead;
struct GinQuery;
using BExprP = std::shared_ptr<BExpr>;
using PlanP = std::shared_ptr<Plan>;

// A SQL/JSON query function's clauses (BK::json_expr, J4.2), PostgreSQL's JsonExpr.
struct JsonExprSpec {
    enum class Op: uint8_t { exists, value, query };
    enum class B: uint8_t { null_, error, default_, empty_array, empty_object, true_, false_, unknown };
    Op op{};
    uint8_t wrapper{};      // 0 none, 1 unconditional, 2 conditional
    bool omit_quotes{};
    B on_empty{B::null_}, on_error{B::null_};
    // A DEFAULT of type jsonb: made the RETURNING type when taken, as an item is.
    bool empty_json{}, error_json{};
    std::vector<std::string> names;   // PASSING's
    std::string column;               // a JSON_TABLE column's name (its messages')
    std::string key;                  // the above as text (BExpr::key's)
};

// docs/sql-functions-design.md: a user-defined function or procedure, as
// the catalog has it (made again from `sql` at a load).
struct Function {
    struct Arg {
        std::string name;              // empty: none
        char mode{'i'};                // 'i' IN, 'o' OUT, 'b' INOUT, 'v' VARIADIC
        SqlType type;
        std::string type_name;         // as PostgreSQL names it (format_type)
        std::string def_sql;           // its DEFAULT's text; empty: none
        uint64_t rowtype{};            // a table's row type: the table's RID
        // F7: a polymorphic pseudo-type ('e' anyelement, 'a' anyarray, 'n'
        // anynonarray, 'c' anycompatible, 'A' anycompatiblearray, 'N'
        // anycompatiblenonarray, '*' "any"); `type` unknown until specialized.
        char poly{};
    };
    std::string name;
    uint64_t schema{};                 // its schema's OID
    uint64_t oid{};                    // its object in the catalog (RID)
    char kind{'f'};                    // 'f' function, 'p' procedure
    std::vector<Arg> args;             // every argument, OUT ones too
    // The result: a type (`ret`), void, a record of columns (RETURNS TABLE, OUT
    // arguments, a table's row type: `cols`), each SETOF or not.
    SqlType ret;
    std::string ret_name;              // the result type's name (format_type)
    bool ret_void{};
    bool setof{};
    bool returns_table{};
    bool trigger{};                    // RETURNS trigger (F5): `ret` an anonymous record
    uint64_t ret_rowtype{};            // RETURNS [SETOF] t: the table's RID (its columns `cols`)
    char ret_poly{};                   // F7: a polymorphic result (Arg::poly's codes)
    // F7: a specialization of a polymorphic function for a call's types (its
    // types concrete): the two families' types and their key (empty: none).
    std::string poly_key;
    SqlType poly_elem, poly_common;
    mutable const void* pl_key{};      // its PL/pgSQL caches' key, found at its first call
    bool polymorphic() const noexcept
    {
        if (ret_poly) return true;
        for (const auto& a: args) {
            if (a.poly) return true;
        }
        return false;
    }
    // The VARIADIC input's element type (none: not variadic).
    const Arg* variadic() const noexcept
    {
        for (const auto& a: args) {
            if (a.mode == 'v') return &a;
        }
        return nullptr;
    }
    std::vector<std::pair<std::string, SqlType>> cols;
    std::string language;              // "sql", "plpgsql", "c"
    std::string body;                  // its text; c: the registry's name
    char body_kind{};                  // 0: AS 'body'; 'r': RETURN expr (body: expr); 'a': BEGIN ATOMIC (body: statements)
    bool window{};                     // WINDOW (refused at CREATE: not supported)
    // A PL/pgSQL body parsed (at CREATE and at load).
    std::shared_ptr<const plpgsql::Function> pl;
    // LANGUAGE c, internal: its registration (null: the program has none of
    // that name; a call is then 42883).
    const NativeFunction* native{};
    // An SQL-standard body's objects (tables, views, sequences, functions: RIDs),
    // PostgreSQL's dependencies of prosqlbody.
    std::vector<uint64_t> refs;
    char volatility{'v'};              // 'i', 's', 'v'
    bool strict{};
    bool definer{};
    bool leakproof{};
    char parallel{'u'};                // 's', 'r', 'u'
    double cost{100}, rows{0};
    std::vector<std::pair<std::string, std::string>> config;   // SET name = value
    std::string sql;                   // its CREATE, canonical

    // The IN, INOUT and VARIADIC arguments (a procedure's OUT ones too): a call's.
    // Its signature's (proargtypes'): IN, INOUT, VARIADIC.
    std::vector<const Arg*> inputs() const
    {
        std::vector<const Arg*> r;
        for (const auto& a: args) {
            if (a.mode == 't' || a.mode == 'o') continue;
            r.push_back(&a);
        }
        return r;
    }
    // A call's: a procedure's OUT arguments too (PostgreSQL 14's CALL; they
    // are not evaluated, their body's parameters are null).
    std::vector<const Arg*> call_args() const
    {
        std::vector<const Arg*> r;
        for (const auto& a: args) {
            if (a.mode == 't' || (a.mode == 'o' && kind != 'p')) continue;
            r.push_back(&a);
        }
        return r;
    }
    // A record of columns: TABLE, OUT arguments, a row type.
    bool returns_record() const noexcept { return !cols.empty(); }
    // The tables whose row types it takes or gives (its dependencies).
    std::vector<uint64_t> rowtypes() const
    {
        std::vector<uint64_t> r;
        if (ret_rowtype) r.push_back(ret_rowtype);
        for (const auto& a: args) {
            if (a.rowtype && std::ranges::find(r, a.rowtype) == r.end()) r.push_back(a.rowtype);
        }
        return r;
    }
};
using FunctionP = std::shared_ptr<const Function>;

// A table's row type, as a function's argument or result type: the table
// named (schema: empty for the search path's) and its schema's name.
struct RowTypeRef {
    std::shared_ptr<const Table> table;
    std::string schema_name;
};
using RowTypeLookup = std::function<std::optional<RowTypeRef> (std::string_view schema, std::string_view name)>;
// functions.cpp: CREATE FUNCTION's definition checked (PostgreSQL's errors);
// its canonical CREATE (`schema_name` empty: unqualified); one made from it.
Expected<std::shared_ptr<Function>> function_of_def(const ast::Stmt& create, const RowTypeLookup& rows);
// A PL/pgSQL body parsed into `f.pl` (its syntax errors placed in the body).
Expected<void> function_compile(Function& f);
// A LANGUAGE c function's declaration against its registration (F-L8): 42883
// none, 42P13 a mismatch.
Expected<void> native_check(const Function& f);
// A PL/pgSQL exception condition's name (pg_errcodes.inc, OTHERS, SQLSTATE 'xxxxx').
bool plpgsql_condition_known(std::string_view name);
// A call of a C++ function (Function::native).
Expected<Value> native_call(const Function& f, std::span<const Value> args, Ctx& ctx);
Expected<std::vector<std::vector<Value>>> native_call_rows(const Function& f, std::span<const Value> args, Ctx& ctx);
std::string function_sql(const Function& f, std::string_view schema_name);
Expected<std::shared_ptr<Function>> function_of_sql(std::string_view sql, const RowTypeLookup& rows);
// Its identity in its schema: name(input types).
std::string function_identity(const Function& f);
// F7 (docs/sql-functions-design.md 8.7): a pseudo-type's code (Function::Arg::poly);
// a polymorphic function specialized for a call's types.
char poly_code(std::string_view n);
std::shared_ptr<Function> specialize(const Function& f, SqlType elem, SqlType common);
// pg_get_function_arguments's (names, defaults, OUT ones) and
// pg_get_function_identity_arguments's text; a message's "f(integer)".
std::string function_args_text(const Function& f, bool with_names, bool with_defaults, bool outs);
// pg_get_functiondef's text (`schema_name` its schema's).
std::string function_definition(const Function& f, std::string_view schema_name);
// An argument's type in DROP | ALTER FUNCTION's list: the type, a row type's table.
Expected<std::pair<SqlType, uint64_t>> function_arg_type(const ast::TypeName& t, const RowTypeLookup& rows);
// plpgsql_exec.cpp: a PL/pgSQL function's call (its value; a SETOF one's rows),
// a DO block's run.
Expected<Value> plpgsql_call(const Function& f, std::span<const Value> args, Ctx& ctx);
Expected<std::vector<std::vector<Value>>> plpgsql_call_rows(const Function& f, std::span<const Value> args, Ctx& ctx);
Expected<void> plpgsql_do(const plpgsql::Function& code, Ctx& ctx);
// F5: a trigger's call of its function: PostgreSQL's TriggerData as the
// variables NEW, OLD and TG_* (pl_comp.c's).
struct TriggerCall {
    std::string_view name;             // TG_NAME
    std::string_view when;             // TG_WHEN: "BEFORE", "AFTER"
    bool row{};                        // TG_LEVEL: ROW | STATEMENT
    std::string_view op;               // TG_OP: "INSERT", "UPDATE", "DELETE", "TRUNCATE"
    uint32_t relid{};                  // TG_RELID
    std::string_view table, schema;    // TG_TABLE_NAME (TG_RELNAME), TG_TABLE_SCHEMA
    const std::vector<std::string>* args{};   // TG_NARGS
    Value argv;                        // TG_ARGV, a text[] (its bytes alive through the call)
    SqlType row_type;                  // the table's row type (a record of its shape)
    Value new_, old_;                  // NULL where the operation has none
};
// Its result: the function's RETURN's (a record, or NULL).
Expected<Value> plpgsql_trigger(const Function& f, const TriggerCall& call, Ctx& ctx);
// pg_get_triggerdef's text of a trigger of table `t` (the names now).
std::string trigger_def(const Storage& st, const Table& t, const Trigger& tr, bool pretty = false);
// F-L10: the function may write (a volatile one whose body has DML, calls
// nextval or setval, or a user function that may); a text calls one that may
// (binder.cpp; msqld's routing of a read).
class Storage;
bool function_may_write(const Storage& st, const Function& f, int depth = 0);
bool calls_writing_function(const Storage& st, std::string_view text, int depth = 0);
// The names a text calls (schema, name; lower case, strings skipped).
std::vector<std::pair<std::string, std::string>> called_names(std::string_view text);
bool implicit_cast(SqlType from, SqlType to) noexcept;
bool preferred_type(TypeId t) noexcept;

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
    std::shared_ptr<const JsonExprSpec> jspec;   // BK::json_expr's
    FunctionP ufn;       // Fn::user's function
};

// SQL's aggregates, and Datalog's (5.5): count and sum of nothing are 0; min,
// max and mean of nothing are NULL (a failure).
enum class AggFn: uint8_t {
    count_star, count, sum, avg, min, max,
    string_agg, bool_and, bool_or, var_samp, var_pop, stddev_samp, stddev_pop,   // Q6 (6.5, R6)
    array_agg,   // docs/sql-pg-compat-design.md, P1
    json_agg, json_object_agg,   // J2.3: json or jsonb by the result's type; arg a JSON text (arg the key, arg2 the value)
    dl_count, dl_sum, dl_min, dl_max, dl_mean,
};

inline constexpr uint8_t JsonAggStrict = 1, JsonAggUnique = 2;   // _strict: NULL values skipped; _unique: keys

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
    uint8_t json_flags{};   // json_agg, json_object_agg: JsonAggStrict, JsonAggUnique
    // json_agg, json_object_agg with DISTINCT: the arguments before to_json,
    // compared and sorted as PostgreSQL's (Q-R23: not their JSON texts).
    BExprP raw, raw2;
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
// JSON_TABLE's plan (J4.3): PostgreSQL's JsonTablePlan, a path's scan (its columns,
// its NESTED plan) or a sibling join (UNION of two).
struct JsonTablePlan {
    bool scan{true};
    Value path;                 // a scan's jsonpath
    std::vector<size_t> cols;   // a scan's columns (JsonTableSpec::cols' indexes)
    std::shared_ptr<const JsonTablePlan> child, left, right;
};
struct JsonTableSpec {
    std::shared_ptr<const JsonTablePlan> root;
    bool error_on_error{};             // the top-level ERROR ON ERROR: the paths' errors raised
    std::vector<std::string> names;    // PASSING's
    // The columns' values over the row [the item, PASSING's values...]: JSON_VALUE's,
    // JSON_QUERY's, JSON_EXISTS's (BK::json_expr); null: FOR ORDINALITY's.
    std::vector<BExprP> cols;
};
// The rows of JSON_TABLE (eval.cpp): `args` its context item (jsonb) and PASSING's values.
Expected<std::vector<std::vector<Value>>> json_table_rows(const JsonTableSpec& spec, std::span<const Value> args, Ctx& ctx);

struct SrfCall {
    enum class Kind: uint8_t {
        series,        // generate_series(from, to[, step]) of integers or numerics
        unnest,        // unnest(array)
        expand_array,  // information_schema._pg_expandarray(array): records (x, n)
        none,          // no rows (pg_partition_ancestors: no partitions here)
        json,          // json(b)_each, _object_keys, _array_elements (J2): `jsrf`'s rows
        regexp_matches,   // regexp_matches(string, pattern[, flags]): a text[] a match
        user,          // a user function's rows (docs/sql-functions-design.md): `ufn`
    };
    Kind kind{};
    JsonSrf jsrf{};
    int col = -1;   // json: the rows' column; -1 a record of them (one column: it)
    std::shared_ptr<const JsonTableSpec> jtable;   // json: JSON_TABLE's rows (J4.3)
    FunctionP ufn;                                 // user: the function (col as json's)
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
    bool with_ties{};   // limit: the rows tied with the last given on `exprs` too (X-R4)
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
    std::shared_ptr<const GinRead> gin;   // scan: by a GIN index (`index` its container)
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
// A scan by a GIN index (docs/sql-gin-design.md, G3): `col op query`, the rows of the
// query's entries; the conjunct stays as the filter above (the recheck).
struct GinRead {
    uint64_t ctr{};
    uint8_t opclass{};    // GinOpclass
    uint8_t strategy{};   // GinStrategy
    uint32_t col{};
    BExprP query;         // over no slots of the table
    std::string index;    // the index's name (EXPLAIN's)
};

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

class HashedSpill;

struct SubResult {
    bool done{};
    Value scalar;               // its string in the statement's pool
    bool exists{};
    RowSet set;                 // IN's values (rows of a row value's IN without NULLs)
    bool has_null{};
    std::vector<Row> partial;   // a row value's IN: the rows with NULLs, their strings in the cache's pool
    // SS4e (docs/session-store-design.md 5.3): IN's values past work_mem, `set` then empty.
    std::shared_ptr<HashedSpill> big;
};

// A subquery's results by its correlation values (6.3): the keys in a RowSet,
// a result per key. SS4e: past work_mem emptied and filled again.
struct SubCache {
    RowSet keys;
    std::vector<std::unique_ptr<SubResult>> results;
    TextPool pool;              // the results' strings
    size_t bytes{};             // the results' (about)
    uint32_t running{};         // results being made (a nested evaluation of the same subquery)
};

// The state of Datalog's functors: autoinc's counter, match's patterns.
struct DlState;

// The session's settings as a statement reads and writes them
// (current_setting, set_config: docs/sql-pg-compat-design.md, P4).
// FK3 (docs/sql-foreign-keys-design.md): a transaction's deferred foreign
// key checks. A key is kept in the parent's key order and types, with the
// subtransaction that made it (ROLLBACK TO drops a savepoint's and later).
struct FkDeferred {
    std::optional<bool> all;                    // SET CONSTRAINTS ALL DEFERRED | IMMEDIATE
    std::unordered_map<uint64_t, bool> modes;   // SET CONSTRAINTS name: by the foreign key's RID
    // (the foreign key's RID, 'c' a child's new key | 'p' a parent's old key, the subtransaction)
    std::map<std::tuple<uint64_t, char, uint64_t>, Rows> pending;

    bool deferred(const ForeignKey& fk) const noexcept
    {
        if (!fk.deferrable) return false;
        if (auto it = modes.find(fk.oid); it != modes.end()) return it->second;
        if (all) return *all;
        return fk.deferred;
    }
    void clear() noexcept
    {
        all.reset();
        modes.clear();
        pending.clear();
    }
};

// A statement of a PL/pgSQL function run by the session (docs/sql-functions-design.md,
// 4): prepared once, run with the variables as its parameters.
struct NestedStmt {
    virtual ~NestedStmt() = default;
    bool bind_failed{};   // its last run's error was its binding's (a plan's error)
    std::string_view writes;   // the word of a statement that writes ("INSERT"), empty if it reads (K-R9)
};
// A nested statement's rows: its Rows, or the one row of a simple expression's
// SELECT (PostgreSQL's simple expressions: no executor, no rows kept). `->` as a
// pointer's, as the Rows' were read.
struct NestedRows {
    const Rows* rows{};
    std::span<const Value> one;
    bool single{};
    size_t size() const noexcept { return single ? 1 : rows ? rows->size() : 0; }
    bool empty() const noexcept { return size() == 0; }
    size_t arity() const noexcept { return single ? one.size() : rows ? rows->arity() : 0; }
    Value cell(size_t i, size_t c) const noexcept { return single ? one[c] : rows->cell(i, c); }
    const NestedRows* operator->() const noexcept { return this; }
};

struct NestedResult {
    NestedRows rows;                    // a query's rows, RETURNING's; valid until it runs again
    std::span<const std::string> names;
    std::span<const SqlType> types;
    uint64_t changes{};                 // INSERT, UPDATE, DELETE: the rows changed
    bool query{};                       // it returns rows (a query, RETURNING)
    bool dml{};                         // INSERT, UPDATE, DELETE (with RETURNING: query too)
};

class Session {
public:
    virtual ~Session() = default;
    // F5: the triggers' functions running (pg_trigger_depth()).
    int trigger_depth{};
    // A nested statement of one SQL text (42601 for none or several).
    virtual Expected<std::shared_ptr<NestedStmt>> nested_prepare(std::string_view sql)
    {
        (void)sql;
        return sql_error("0A000", "nested statements need a session");
    }
    // It run: `scope` the variables' names (none: $1.. only, EXECUTE's), `types`
    // and `params` their slots'; `max_rows` rows kept (0: all).
    virtual Expected<NestedResult> nested_run(NestedStmt& s, const ParamScope* scope, std::span<const SqlType> types,
                                              std::span<const Value> params, Ctx& ctx, size_t max_rows)
    {
        (void)s; (void)scope; (void)types; (void)params; (void)ctx; (void)max_rows;
        return sql_error("0A000", "nested statements need a session");
    }
    // A nested CALL's procedure, bound and not run; its call.
    virtual Expected<std::pair<FunctionP, const ast::Expr*>> nested_callee(NestedStmt& s, const ParamScope* scope, std::span<const SqlType> types)
    {
        (void)s; (void)scope; (void)types;
        return sql_error("0A000", "nested statements need a session");
    }
    // plpgsql.* settings as a call reads them (no name lookup: a call reads them
    // each time); views valid until a setting changes.
    struct PlSettings {
        std::string_view variable_conflict{"error"};
        std::string_view extra_warnings{"none"};
        std::string_view extra_errors{"none"};
        bool print_strict_params{};
        bool check_asserts{true};
    };
    virtual PlSettings pl_settings() const { return {}; }
    // A subtransaction (PL/pgSQL's EXCEPTION block, F4): begun, its number;
    // ended: rolled back or not, then released.
    virtual Expected<uint64_t> sub_begin() { return sql_error("0A000", "subtransactions need a session"); }
    virtual Expected<void> sub_end(uint64_t n, bool rollback)
    {
        (void)n; (void)rollback;
        return sql_error("0A000", "subtransactions need a session");
    }
    // PL/pgSQL's compiled functions of the session, by their code.
    virtual std::unordered_map<const void*, std::shared_ptr<void>>* pl_caches() { return nullptr; }
    // PL/pgSQL's calls running in the session, the innermost last (GET
    // DIAGNOSTICS pg_context's lines, K-R6).
    virtual std::vector<const void*>* pl_frames() { return nullptr; }
    // F6: PL/pgSQL's cursors are the session's (SQL's DECLARE's, pg_cursors'):
    // one opened with a query's rows (42P03 if the name is taken; `scroll` -1
    // NO SCROLL); a FETCH's or MOVE's rows into `out` (its columns' types),
    // their count; closed (34000 if none). A name for an unnamed one.
    virtual Expected<void> cursor_open(const std::string& name, const NestedResult& r, int scroll, std::string_view statement)
    {
        (void)name; (void)r; (void)scroll; (void)statement;
        return sql_error("0A000", "cursors need a session");
    }
    virtual Expected<size_t> cursor_fetch(const std::string& name, const ast::FetchDef& f, Rows* out, std::vector<std::string>* names)
    {
        (void)name; (void)f; (void)out; (void)names;
        return sql_error("0A000", "cursors need a session");
    }
    virtual Expected<void> cursor_close(const std::string& name)
    {
        (void)name;
        return sql_error("0A000", "cursors need a session");
    }
    virtual std::string cursor_unnamed() { return "<unnamed portal>"; }
    // A FOR loop's cursor kept by a COMMIT in its body (PostgreSQL's pinned portal, held).
    virtual void cursor_pin(const std::string& name, bool pin) { (void)name; (void)pin; }
    // F6: COMMIT or ROLLBACK in a procedure (a CALL's or a DO's outside a
    // transaction block, not in a function's): the statement's transaction
    // ended, a new one begun; 2D000 where it may not.
    virtual Expected<void> pl_transaction(bool rollback, bool chain)
    {
        (void)rollback; (void)chain;
        return sql_error("2D000", "invalid transaction termination");
    }
    // The running procedure's transaction control set (EXECUTE's statements
    // are atomic); the previous setting.
    virtual bool set_nonatomic(bool v) { return v && false; }
    // docs/sql-functions-design.md: a user function's call, its arguments of its
    // input types: its value; a set-returning one's rows (each its columns, or
    // one value). Strings in the statement's pool (`ctx.pool`).
    virtual Expected<Value> call_function(const Function& fn, std::span<const Value> args, Ctx& ctx)
    {
        (void)args; (void)ctx;
        return sql_error("0A000", std::format("function {} is called where no session runs it", fn.name));
    }
    virtual Expected<std::vector<std::vector<Value>>> call_function_rows(const Function& fn, std::span<const Value> args, Ctx& ctx)
    {
        (void)args; (void)ctx;
        return sql_error("0A000", std::format("function {} is called where no session runs it", fn.name));
    }
    // FK3: the transaction's deferred checks and the subtransaction now; none: checks are immediate.
    virtual FkDeferred* fk_deferred() { return nullptr; }
    virtual uint64_t subtransaction() const { return 0; }
    virtual Expected<std::string> show(std::string_view name) const = 0;
    virtual Expected<void> set(std::string_view name, std::string_view value) = 0;
    // set_config(name, value, is_local): the value it has after; a local one
    // is the transaction's, as SET LOCAL (outside a transaction block: the
    // statement's, so nothing after it). No value: its default (RESET's).
    virtual Expected<std::string> set_config(std::string_view name, std::optional<std::string_view> value, bool local)
    {
        (void)local;
        if (!value) return sql_error("0A000", "set_config with a NULL value is not supported here");
        LOGOS_TRY_VOID(set(name, *value));
        return show(name);
    }
    // Its SQL cursors (pg_cursors); none: no DECLARE yet.
    virtual const Cursors* cursors() const { return nullptr; }
    // Its prepared statements (pg_prepared_statements).
    struct PreparedInfo {
        std::string name, statement;
        std::vector<SqlType> params, results;
        bool from_sql{};
    };
    virtual std::vector<PreparedInfo> prepared() const { return {}; }
    // pg_notify: a NOTIFY of the transaction; pg_listening_channels.
    virtual Expected<void> notify(std::string_view, std::string_view) { return sql_error("0A000", "no session here"); }
    virtual std::vector<std::string> listening_channels() const { return {}; }
    // pg_stat_activity's sessions (the engine's registry) and pg_backend_pid().
    virtual std::vector<std::shared_ptr<SessionEntry>> activity() const { return {}; }
    // A server's databases (docs/msqld-databases-design.md, D5): each one's
    // name and OID (pg_database), and its sessions (pg_stat_activity: every
    // database's). Empty: the session's database is the only one.
    struct DatabaseActivity {
        std::string name;
        uint32_t oid{};
        std::vector<std::shared_ptr<SessionEntry>> sessions;
        int64_t bytes{};   // pg_database_size: its file's
    };
    virtual std::vector<DatabaseActivity> databases(bool with_sessions) const { (void)with_sessions; return {}; }
    virtual int32_t backend_pid() const { return 0; }
    // pg_cancel_backend, pg_terminate_backend (P-R10): the session `pid`'s
    // statement cancelled, or the session ended; false: no session has it.
    // The calling session's own: its statement's error (57014, 57P01).
    virtual Expected<bool> signal_backend(int32_t, bool) { return sql_error("0A000", "no session here"); }
    // A server's domains (msql_domains, msql_set_domains; P3.4).
    virtual std::vector<Database::DomainRow> domains() const { return {}; }
    virtual std::vector<Database::WorkerRow> workers() const { return {}; }
    virtual std::vector<Database::CacheRow> caches() const { return {}; }
    virtual int32_t thread() const { return -1; }
    virtual Expected<std::string> set_domains(std::string_view) { return sql_error("0A000", "no session here"); }
    virtual std::optional<store::DomainCacheStats> domain_cache_stats(int) const { return std::nullopt; }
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
        // SS6d: an iteration's rows past work_mem, all of the spill's.
        SpillFile* spill{};
        const RowCodec* codec{};
    };
    std::unordered_map<int, WorkTable> worktables;
    DlState* dl{};
    int64_t weight{1};                // the delta row's weight of the derivation being made (8.2)
    bool release_rows{};              // W1: rows given in loops release their consumers' strings (a SELECT's)
    int64_t work_mem{};               // W2: the bytes an operator keeps before it spills (docs/sql-work-mem.md); 0: no bound
    int64_t now{INT64_MIN};           // now(): the statement's first call's clock (a timestamptz)
    // statement_timestamp(): now()'s until a procedure's COMMIT starts another
    // transaction (F6: now() then that one's).
    int64_t stmt_now{INT64_MIN};
    Session* session{};               // none for Datalog
    std::vector<Notice>* notices{};   // the statement's warnings (S2); none: dropped
    // transaction_read_only, read at the statement's first nextval/setval (S-R8:
    // read at each, 60% of a nextval's cost).
    std::optional<bool> read_only;
    // The session's TimeZone (UTC without a session), parsed when first asked for.
    const TimeZone& zone();
    std::optional<TimeZone> zone_;

    // The statement's interrupt (docs/sql-interrupt.md): polled every
    // TICKS rows a source gives. None: never interrupted.
    Interrupt* interrupt{};
    std::chrono::steady_clock::time_point deadline{std::chrono::steady_clock::time_point::max()};
    // P6: when the statement next lets the thread's other fibers run (at a
    // poll); the epoch: not yet started.
    std::chrono::steady_clock::time_point next_yield{};
    uint32_t ticks{};
    static constexpr uint32_t TICKS = 1024;

    // A row given: true every TICKS rows, when the interrupt is to be polled
    // (`if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }`).
    bool due() noexcept { return (++ticks & (TICKS - 1)) == 0; }
    // A row written (P-R4): a write costs some microseconds a row, a read
    // some nanoseconds; polled every WRITE_TICKS so a slice of a few hundred
    // microseconds is seen (at TICKS a long UPDATE kept its thread 13 ms).
    static constexpr uint32_t WRITE_TICKS = 32;
    bool due_write() noexcept { return (++ticks & (WRITE_TICKS - 1)) == 0; }
    Expected<void> poll_interrupt();
};

// A qualified name's parts (regclass input): split at dots outside quotes,
// unquoted parts in lower case.
std::vector<std::string> name_parts(std::string_view text);

// A value to a reg type (CAST, a reg type's input): an OID gets its name, a
// name is looked up in the statement's catalog.
Expected<Value> reg_in(const Value& v, TypeId t, Ctx& ctx);

using Sink = std::function<Expected<bool> (RowRef)>;

// A row given in a loop (docs/sql-work-mem.md, W1): when the statement
// releases (a SELECT's), the strings its consumers made for it are dropped
// after its sink returns; a consumer that keeps a value copies it.
inline Expected<bool> give(const Sink& sink, RowRef r, Ctx& ctx)
{
    if (!ctx.release_rows) return sink(r);
    const size_t m = ctx.pool.mark();
    auto res = sink(r);
    ctx.pool.release(m);
    return res;
}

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
    // `used`: marked with the columns e reads.
    // `clause`: its name in errors (aggregates "are not allowed in WHERE").
    Expected<BExprP> bind_over_table(const ast::Expr& e, const Table& t, const std::string& alias,
                                     std::shared_ptr<std::vector<uint8_t>> used = nullptr, const char* clause = "WHERE");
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
    // `is_default`: a column's DEFAULT checked where it is declared: "default
    // expression" in the message, and a typed constant not converted (its value
    // is the insert's business, PostgreSQL's: `smallint default 100000`).
    Expected<BExprP> coerce_assign(BExprP e, SqlType to, const std::string& col, bool is_default = false);
    // nextval or setval bound: the statement writes (a sequence's state is
    // the snapshot's; docs/sql-sequences-design.md, W).
    bool writes_sequences{};
    std::vector<uint64_t>* used_fns{};   // K-R5: the user functions bound (DROP FUNCTION's dependencies)
    // CALL's procedure (docs/sql-functions-design.md): its call, Fn::user.
    Expected<BExprP> bind_call(const ast::Expr& e);
    // A user function of the name is in the catalog (schema-qualified or not).
    bool user_named(const std::string& name) const;
    bool user_before_catalog(const std::string& name) const;   // K-R4
    // The function may write (F-L10): a volatile one whose body has DML,
    // calls nextval or setval, or calls a user function that may.
    bool function_writes(const Function& f, int depth = 0) const;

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
    std::vector<std::string> view_keys_;   // the views being bound, outermost first (a cycle: 42P17)
    // The string literals' positions (each kept, so that its address is not another's).
    std::unordered_map<const BExpr*, std::pair<BExprP, ast::Pos>> literal_pos_;
    Expected<PlanP> cte_plan(CteDef& c);
    Expected<BExprP> resolve(const std::string& qual, const std::string& name, Scope& s, ast::Pos pos);
    // An expression; its error at its position (S1) unless an inner one gave one.
    Expected<BExprP> expr(const ast::Expr& e, Scope& s);
    Expected<BExprP> expr_body(const ast::Expr& e, Scope& s);
    // A ROW(...)'s x.* items as x's fields, (x).f1, (x).f2, ... (F5: ROW(OLD.*) compared).
    Expected<ast::ExprP> row_stars(const ast::Expr& row, Scope& s);
    Expected<BExprP> column(const ast::Expr& e, Scope& s);
    Expected<BExprP> func(const ast::Expr& e, Scope& s);
    Expected<BExprP> builtin_func(const ast::Expr& e, Scope& s);
    // A user function's call (docs/sql-functions-design.md, F1): PostgreSQL's
    // func_get_detail, simplified; `builtin` the built-in's error when one of
    // the name failed (shown when no user function is of it either).
    Expected<BExprP> user_func(const ast::Expr& e, Scope& s, bool proc_call, Error* builtin = nullptr);
    // A call with named or VARIADIC arguments as one with positional ones (PostgreSQL's
    // parameters' names and defaults); nullopt when it has none.
    Expected<std::optional<ast::Expr>> named_args(const ast::Expr& e, Scope& s);
    Expected<BExprP> window(const ast::Expr& e, Scope& s);
    Expected<void> agg_type(AggSpec& spec, const std::string& name);
    Expected<BExprP> subquery(const ast::Expr& e, Scope& s);
    // `(a, b) op (SELECT x, y ...)`: e a binary comparison, the row on the left or not.
    Expected<BExprP> row_subquery(const ast::Expr& e, bool row_left, Scope& s);
    Expected<BExprP> binop(std::string_view op, BExprP a, BExprP b);
    // Arrays' operators, constructor, subscripts, quantified comparisons, functions.
    Expected<BExprP> array_binop(std::string_view op, BExprP a, BExprP b);
    // json's and jsonb's operators (J2); nullptr when `op` is not one of theirs.
    Expected<BExprP> json_binop(std::string_view op, BExprP a, BExprP b);
    Expected<BExprP> json_func(const std::string& name, std::vector<BExprP>& args, bool& found);
    // jsonb_path_*'s arguments (J3.2): (target, path[, vars[, silent]]) coerced, the
    // defaults ('{}', false) added.
    Expected<std::vector<BExprP>> json_path_args(const std::string& name, std::vector<BExprP> args);
    // A value as its JSON text (to_json's), a key as its text (PostgreSQL's: a scalar's).
    Expected<BExprP> json_value_arg(BExprP e);
    Expected<BExprP> json_key_arg(BExprP e);
    // SQL/JSON's constructors and IS JSON (J4.1): parse_expr.c's transformJson*.
    Expected<BExprP> json_ctor(const ast::Expr& e, Scope& s);
    Expected<BExprP> is_json(const ast::Expr& e, Scope& s);
    // JSON_EXISTS, JSON_VALUE, JSON_QUERY (J4.2): transformJsonFuncExpr's.
    // A JSON_TABLE column's (J4.3): its item and PASSING's values bound already.
    struct JsonColumnCtx {
        BExprP item;
        std::vector<BExprP> passing;
    };
    Expected<BExprP> json_func(const ast::Expr& e, Scope& s, const JsonColumnCtx* col = nullptr);
    Expected<BExprP> json_context(const ast::Expr& x, const ast::JsonFormat& f, Scope& s);
    Expected<PlanP> json_table(const ast::TableRef& t, Scope& fs);
    // transformJsonValueExpr's (isarg false, no target type): a value with FORMAT JSON
    // (`f`) as json; `implicit`: the format the default's (JSON(), JSON_SERIALIZE's).
    Expected<BExprP> json_formatted(BExprP v, const ast::JsonFormat& f, bool implicit, uint32_t pos);
    // coerceJsonFuncExpr: a constructor's JSON as RETURNING's type.
    Expected<BExprP> json_returning(BExprP v, const ast::JsonClause& j);
    Expected<BExprP> array_expr(const ast::Expr& e, Scope& s);
    Expected<BExprP> array_func(const std::string& name, std::vector<BExprP>& args, bool& found);
    Expected<BExprP> coerce(BExprP e, SqlType to);
    Expected<BExprP> boolean(BExprP e, std::string_view ctx);
    // pos: the elements' positions, an error's (Q-R23: PostgreSQL's at the
    // element its common type fails).
    Expected<std::vector<BExprP>> unify(std::vector<BExprP> es, std::string_view ctx, std::span<const uint32_t> pos = {});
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
// A bound table's CHECKs without their columns' qualifiers (Q-R7).
void unqualify_checks(Table& t);
// The expression has a subquery (a CHECK's or DEFAULT's may not; Q-R7).
bool expr_has_subquery(const ast::Expr& e);
// Its first subquery (IN, EXISTS, scalar), or null.
const ast::Expr* first_subquery(const ast::Expr& e);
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

// A session's store (docs/session-store-design.md, SS-1): an OLTP store of
// its own, made at its first temporary relation; storage.cpp's.
struct SessionStore;

// A session's temporary relations (docs/sql-temp-tables-design.md): their
// schema, made on the first, and the ON COMMIT actions of its tables. They
// are in the session's store (docs/session-store-design.md, SS-2), which
// goes with the last holder of this.
struct TempSchema {
    std::string name;   // pg_temp_N; empty until made
    std::shared_ptr<SessionStore> store;
    enum class OnCommit: uint8_t { delete_rows, drop };
    struct Action {
        OnCommit what;
        uint64_t rid;   // the table's: one made again under the name has none
    };
    std::map<std::string, Action, std::less<>> on_commit;   // by the table's key
};

// The engine's live sessions (docs/sql-notify-design.md; the registry of
// docs/sql-system-catalog-design.md 3): in the process's memory.
struct SessionEntry {
    // P3.2: the sessions are of several threads; the entry is written by
    // its session and read by the others (pg_stat_activity, a NOTIFY's
    // delivery) under it. pid and backend_start are set before the entry is
    // registered and do not change.
    mutable std::mutex mutex;
    int32_t pid{};
    std::set<std::string, std::less<>> channels;   // LISTEN's, committed
    std::deque<Notification> inbox;
    // The inbox not empty: read without the lock (a session becoming idle
    // checks it: a wake that came while it was busy found it busy).
    std::atomic<bool> pending{false};
    std::function<void()> wake;
    std::atomic<bool> ended{};
    // pg_stat_activity (docs/sql-system-catalog-design.md, SC3): kept as each
    // statement starts and ends. Times are timestamptz's (0: none).
    enum class State: uint8_t { idle, active, idle_in_transaction, idle_in_transaction_aborted };
    State state{State::idle};
    std::string user, application;   // session_authorization, application_name
    std::string query;                // the running or the last statement's text
    // A server's: the client's text (a Query's whole, an Execute's Parse's), the
    // query shown for each statement it runs (Q-R26: its implicit COMMIT's).
    std::string client_query;
    // Waiting for another session's transaction (a server's lock): "Lock".
    std::string wait_event_type, wait_event;
    // The startup's parameters (a server's): their RESET's, DEFAULT's and RESET
    // ALL's values, PostgreSQL's (Q-R26: the built-in defaults), by lower-case name.
    std::map<std::string, std::string, std::less<>> reset_values;
    int64_t backend_start{}, xact_start{}, query_start{}, state_change{};
};

struct SessionRegistry {
    std::mutex mutex;   // P3.2: sessions of several threads
    std::vector<std::weak_ptr<SessionEntry>> sessions;
    void add(const std::shared_ptr<SessionEntry>& s)
    {
        std::lock_guard lk(mutex);
        sessions.push_back(s);
    }
    // The live ones (the gone pruned).
    std::vector<std::shared_ptr<SessionEntry>> live()
    {
        std::lock_guard lk(mutex);
        std::vector<std::shared_ptr<SessionEntry>> r;
        std::erase_if(sessions, [&](const auto& w) {
            auto s = w.lock();
            if (!s || s->ended) return true;
            r.push_back(std::move(s));
            return false;
        });
        return r;
    }
};

// docs/sql-functions-design.md: the names a function body's statements see
// as its parameters (the binder's, after the columns: PostgreSQL's SQL
// functions' rule): `qual` the function's name (f.a), `names` by the
// parameter's index (empty: none).
struct ParamScope {
    std::string qual;
    std::vector<std::pair<std::string, SqlType>> names;
    // PL/pgSQL's variables visible (innermost first): a block's label or the
    // function's name their qualifier, a slot of the parameters theirs.
    struct Var {
        std::string qual;
        std::string name;
        int index{};
        SqlType type;
    };
    std::vector<Var> vars;
    // plpgsql.variable_conflict: 'e' a name both a column and a variable is an
    // error, 'v' the variable, 'c' the column (an SQL function's: columns first).
    char conflict{'c'};
    std::optional<std::pair<int, SqlType>> find(std::string_view q, std::string_view name) const
    {
        for (const auto& v: vars) {
            if (v.name == name && (q.empty() || q == v.qual)) return std::pair<int, SqlType>{v.index, v.type};
        }
        if (!vars.empty()) return std::nullopt;
        if (!q.empty() && q != qual) return std::nullopt;
        for (size_t i = 0; i < names.size(); i++) {
            if (!names[i].first.empty() && names[i].first == name) return std::pair<int, SqlType>{int(i), names[i].second};
        }
        return std::nullopt;
    }
};

class Storage {
public:
    // The function body being bound, its parameters' names (none: not in one).
    const ParamScope* param_scope{};
    // A new database: in a memory store, or with `oltp_path` an OLTP store
    // made at it (`oltp_temp`: its file removed at the end; P0).
    static Expected<std::unique_ptr<Storage>> create(std::string oltp_path = {}, bool oltp_temp = false);
    // The database of the file (a memory store's image), or a new one written
    // there by save() (T-i).
    // `oltp`: a new file is made an OLTP store (an existing one is opened as
    // the kind it is).
    static Expected<std::unique_ptr<Storage>> open(std::string path, bool oltp = false);
    ~Storage();

    // The store to its file (written aside, then renamed over it); outside a
    // transaction. Nothing to do for a database without a file.
    Expected<void> save();
    const std::string& path() const noexcept;
    // A server's database (docs/msqld-databases-design.md, D2): its name as
    // the server gave it (empty: the file's), its OID among the server's
    // databases (5 until one is written; the database object's datoid,
    // written by a statement of its own, outside a transaction).
    const std::string& name() const noexcept;
    void set_name(std::string name);
    uint32_t database_oid() const noexcept;
    Expected<void> set_database_oid(uint32_t oid);
    bool dirty() const noexcept;
    // Outside a transaction, the committed catalog taken when another
    // session's commit changed it (the version bumped: plans bound again);
    // whether it was.
    Expected<bool> refresh();   // an error: the thread's reads not opened (X-R7)
    // P3.2: the calling thread's read contexts (a thread other than the
    // store's reads the published heads through its own). release: the
    // heads no session reads let go (the writer reuses their blocks);
    // close: the contexts closed (before the thread's runtime ends).
    static void release_thread_reads() noexcept;
    // Database::release_view: the committed snapshot of a session with no
    // transaction let go.
    void release_view() noexcept;
    static void close_thread_reads() noexcept;
    // The calling thread's read context of this store closed (a server's
    // database dropped: its store let go everywhere).
    void close_thread_reads_of() const noexcept;
    // The last commit copied to a new file at `path` (CREATE DATABASE ...
    // TEMPLATE, docs/msqld-databases-design.md, D3); on the store's thread,
    // outside a transaction.
    Expected<void> copy_to(const std::string& path);
    // docs/msqld-cache-budget-design.md: an OLTP store's caches' bounds and
    // device reads (Database's); false / none: a memory store.
    Expected<bool> set_cache_bounds(uint64_t writer, uint64_t domain, uint64_t reader);
    std::optional<uint64_t> device_reads();
    std::optional<uint64_t> cache_resident_bytes();
    static void default_cache_bounds(uint64_t& writer, uint64_t& domain, uint64_t& reader) noexcept;
    // P3.4: a domain's cache of the store's read contexts (msql_domains).
    std::optional<store::DomainCacheStats> domain_cache_stats(int key) const;
    // The directory of the sessions' stores (docs/session-store-design.md,
    // SS-1): msqld's --temp-dir; empty: TMPDIR, else /tmp. Set before the
    // sessions run.
    static void set_temp_dir(std::string dir);
    static std::string temp_dir();
    // The sessions' store files in `dir` of processes that are gone (a crash
    // left them) removed: their number.
    static size_t remove_dead_session_files(const std::string& dir);
    // A spill's container (docs/session-store-design.md, SS6): a Vector<UBigInt>
    // in the session store's writer, not counted as a temporary write (a
    // ROLLBACK TO past it is not refused); removed with the result (SS-L6).
    Expected<std::unique_ptr<SpillCtr>> create_spill();
    // A heap table of the session's results store of this thread (SS6d),
    // made at its first need; and the tables alive.
    Expected<std::unique_ptr<RowTable>> create_row_table();
    uint64_t row_tables_alive() const noexcept;
    void close_thread_results() noexcept;
    // The spills alive (SS-L6: none at a statement's end), and made.
    uint64_t spills_alive() const noexcept;
    uint64_t spills_made() const noexcept;
    // The session's writers (the store's, its session store's) made the
    // current fiber's (W3): a statement's work moved between the session's
    // fiber and its rows' producer (docs/session-store-design.md 7.3.2).
    void adopt_writers() noexcept;
    // A new session over this storage's store: the committed catalog, its own
    // transactions, search path and temporary schema (P1 step 2c).
    std::unique_ptr<Storage> session() const;

    // A statement's bounds: outside a transaction a statement is one (its
    // branch committed at the end, dropped on an error).
    // A statement's start: the committed snapshot read; `write`: a statement
    // that may write, the writer begun (P0.1).
    Expected<void> begin_statement(bool write = false);
    // The writer begun when it is not yet (a write outside a statement that
    // was known to write: ON COMMIT's actions).
    Expected<void> writing();
    // nextval's and setval's: the writer, the transaction marked as writing.
    Expected<void> seq_writing();
    // How long a write waits for the branch's writer (lock_timeout, bounded
    // by statement_timeout; 0: no limit).
    void set_lock_timeout(std::chrono::milliseconds lock, std::chrono::milliseconds statement) noexcept;
    // Called with true when a statement starts waiting for the writer, false
    // when it stops (the session's pg_stat_activity entry).
    void set_wait_hook(std::function<void (bool)> fn);
    // The session's interrupt: a wait for the writer ends at its request (57014).
    void set_interrupt(Interrupt* i) noexcept;
    // The database is in an OLTP store (P0).
    bool oltp() const noexcept;
    Expected<void> end_statement(bool ok, bool wrote = true);
    // A statement of the transaction block may have changed the store: its
    // COMMIT commits the branch (a block that only read drops it).
    void mark_written() noexcept;

    Expected<void> begin();
    Expected<void> commit();
    Expected<void> rollback();
    bool in_transaction() const noexcept { return explicit_; }
    // The transaction block read or wrote a temporary object (a container of
    // the session store): PREPARE TRANSACTION's 0A000.
    bool temp_touched() const noexcept;
    // The session's store is made (SS1): temp_buffers is fixed.
    bool session_store_made() const noexcept;

    // Savepoints (C12, 12.1): a savepoint is the transaction's snapshot
    // committed and branched again; ROLLBACK TO drops the branch and branches
    // the savepoint's snapshot anew. PostgreSQL's errors: 25P01 outside a
    // transaction, 3B001 for a name not there.
    // On OLTP (F4, docs/sql-functions-design.md 6): an undo log of the rows
    // written since, applied backwards by ROLLBACK TO; DDL since it is 0A000 then.
    // `internal`: PL/pgSQL's (an EXCEPTION block), in an implicit transaction too.
    Expected<void> savepoint(std::string_view name, bool internal = false);
    Expected<void> rollback_to(std::string_view name, bool internal = false);
    Expected<void> release(std::string_view name, bool internal = false);
private:
    Expected<void> oltp_rollback_to(std::string_view name);
public:

    // A failed statement in a transaction aborts it (PostgreSQL's): until
    // ROLLBACK or ROLLBACK TO, statements fail with 25P02, and COMMIT rolls back.
    bool aborted() const noexcept { return aborted_; }
    void abort() noexcept { aborted_ = explicit_; }

    // The catalog: changes bump the version (plans bound before rebind). The
    // relations are by key (rel_key): resolve() gives it.
    uint64_t version() const noexcept { return version_; }
    // The catalog relations' derived lookups (catalog_relations.cpp), of one
    // version (Q-R19: rebuilt at each call, a query over pg_class quadratic).
    std::shared_ptr<void>& catalog_cache() const noexcept { return catalog_cache_; }
    std::shared_ptr<Table> table(std::string_view key) const;
    // A table's UNIQUE or PRIMARY KEY of that name in the schema (its index
    // is a relation of the name; Q-R7).
    bool key_named(uint64_t schema, std::string_view name) const;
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
        std::vector<std::shared_ptr<const Sequence>> sequences;
        std::vector<FunctionP> functions;   // docs/sql-functions-design.md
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
    // The session's settings, for "$user" in the search path (its
    // session_authorization; "memoria" when not set): the engine's map, which
    // outlives the storage.
    void set_settings_source(const std::map<std::string, std::string>* settings) noexcept;
    // session_authorization changed: the names resolve anew.
    void user_changed() noexcept { rebind(); }
    // The session's statements bound again, the catalog not changed (a
    // commit after it publishes no version): a user, a search path.
    void rebind() noexcept;
    // The session's temporary schema (null: none yet). Its schema is searched
    // first for relations, unless the path names pg_temp; `pg_temp` names it.
    const std::shared_ptr<TempSchema>& temp() const noexcept;
    void set_temp(std::shared_ptr<TempSchema> t);
    // The session's temporary schema, made when it has none (in the transaction).
    Expected<uint64_t> temp_creation_schema();
    // The relation of `key` (a table, view, index or sequence) is the
    // session's temporary one: in its store (docs/session-store-design.md, SS-2).
    bool temporary(std::string_view key) const;
    // A schema of temporary relations: the session's or another's.
    static bool is_temp_schema(std::string_view name) noexcept { return name.starts_with("pg_temp_"); }
    // Another session's temporary schema.
    bool other_temp(std::string_view schema) const noexcept;
    // The first temporary relation the statement's SQL reads by an unqualified
    // or pg_temp name: its kind ("table", "view") and name; none: nullopt.
    Expected<std::optional<std::pair<std::string, std::string>>> temp_relation_read(const std::string& sql) const;

    // A relation renamed (ALTER TABLE | VIEW | INDEX ... RENAME TO, T-c2): its
    // document and name; the views that read it read it under the new name.
    Expected<void> rename(std::string_view key, std::string_view to);

    Expected<void> create_table(std::shared_ptr<Table> t);
    Expected<void> drop_table(std::string_view key);
    // Every row removed: the table's containers made anew (TRUNCATE).
    Expected<void> truncate(Table& t);
    Expected<void> create_index(Index ix);
    Expected<void> drop_index(std::string_view key);
    // FK1: a foreign key of the table `key` (its object made); one dropped by name.
    Expected<void> create_fkey(std::string_view key, ForeignKey fk);
    Expected<void> drop_fkey(std::string_view key, std::string_view name);
    // F5: a trigger of the table or view `key` made (kept in name order), dropped,
    // replaced (OR REPLACE, ALTER TRIGGER RENAME, ENABLE | DISABLE: its
    // object anew, its PostgreSQL OID kept). The trigger's `oid` is set.
    Expected<void> create_trigger(std::string_view key, Trigger tr, std::string sql);
    Expected<void> drop_trigger(std::string_view key, std::string_view name);
    Expected<void> replace_trigger(std::string_view key, std::string_view name, Trigger tr, std::string sql);
    // FK1: the foreign keys that reference the table of RID `parent`: their
    // tables (a pointer into each: the table's fkeys).
    std::vector<std::pair<std::shared_ptr<const Table>, const ForeignKey*>> referencing(uint64_t parent) const;
    // A view; its SQL's relations are qualified by their schemas here, so that
    // it reads what they named when it was made, whatever the search path.
    Expected<void> create_view(View v);
    // CREATE OR REPLACE VIEW's: the view's definition anew, its object (its OID,
    // the views that read it) kept.
    Expected<void> replace_view(std::string_view key, View v);
    Expected<void> drop_view(std::string_view key);

    // Sequences (docs/sql-sequences-design.md). The definition is the
    // catalog's; the state is a row of the sequence's heap: both the
    // snapshot's, committed and rolled back with the transaction (S2).
    std::shared_ptr<const Sequence> sequence(std::string_view key) const;
    // The sequence of a PostgreSQL OID (regclass); null when it is none.
    std::shared_ptr<const Sequence> sequence_of_pg_oid(uint32_t oid) const;
    // A new sequence: its object, its heap, its state at its start.
    Expected<void> create_sequence(std::shared_ptr<Sequence> s);
    // Functions (docs/sql-functions-design.md): their objects, kept by RID.
    // The functions named `name` (empty: any) in schema `schema` (0: every schema).
    std::vector<FunctionP> functions(uint64_t schema, std::string_view name) const;
    FunctionP function(uint64_t rid) const;
    FunctionP function_of_pg_oid(uint32_t oid) const;
    // A new function (its object; `f->oid` given); CREATE OR REPLACE's and
    // ALTER's: the definition anew, its object kept (`f->oid` the old one's).
    Expected<void> create_function(std::shared_ptr<Function> f);
    Expected<void> replace_function(std::shared_ptr<Function> f);
    Expected<void> drop_function(uint64_t rid);

    // ALTER SEQUENCE: the definition replaced (its object's SQL), the state kept.
    Expected<void> redefine_sequence(std::string_view key, std::shared_ptr<Sequence> s);
    Expected<void> drop_sequence(std::string_view key);
    // OWNED BY and the defaults' columns of a sequence written (SQ2).
    // `identity`: the owner column's identity sequence (SQ3).
    Expected<void> relink_sequence(std::string_view key, uint64_t owner, int16_t owner_col,
                                   std::vector<std::pair<uint64_t, int16_t>> defaults, bool identity = false);
    // The table of an object RID (an owner's); null when none.
    std::shared_ptr<const Table> table_of_rid(uint64_t oid) const;
    // An object of the session's store (temporary).
    static bool is_temp_id(uint64_t rid) noexcept;
    struct SeqValue {
        int64_t last{};
        bool called{};
    };
    // nextval: the next value under the definition (2200H past a bound
    // without CYCLE); the session's currval and lastval. It and setval write:
    // the writer taken (waited for), the transaction's cache of the state
    // written to its row before the commit.
    Expected<int64_t> nextval(const Sequence& s);
    // setval and ALTER ... RESTART: the state set (22003 outside the bounds);
    // `remember`: the session's currval too (setval with is_called).
    Expected<void> setval(const Sequence& s, int64_t v, bool called, bool remember);
    Expected<SeqValue> sequence_value(const Sequence& s);
    // A view calls nextval or setval (its text says): a read of it may write.
    bool views_write_sequences() const;
    // The session's: the value its last nextval(s) gave; the last of any.
    std::optional<int64_t> currval(uint64_t oid) const;
    std::optional<std::pair<uint64_t, int64_t>> lastval() const;
    // DISCARD SEQUENCES | ALL: the session's memory of them.
    void forget_sequences() noexcept;

    // The rows of a table as they are read: fn(rowid, row), the row's strings
    // views into its document, valid during the call; fn must not write to the
    // table. false from fn stops the scan.
    // `used`: the columns decoded (the others NULL); null: all. `from`: the
    // rows from this row number (0: the first, in the table's order) on.
    Expected<void> stream(const Table& t, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                          const std::vector<uint8_t>* used = nullptr, uint64_t from = 0);
    // The rows of `ids` as stream's (an id not in the table skipped).
    Expected<void> fetch(const Table& t, std::span<const int64_t> ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                         const std::vector<uint8_t>* used = nullptr);
    // A table's indexes: (container, columns), the unique keys' first.
    std::vector<std::pair<uint64_t, std::vector<int>>> indexes_of(const Table& t);
    // GIN (docs/sql-gin-design.md): the table's GIN indexes; the RIDs of the rows having
    // all (any) of the entries, ascending.
    std::vector<GinIndex> gin_indexes_of(const Table& t);
    Expected<std::vector<int64_t>> gin_lookup(uint64_t ctr, const GinQuery& q);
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
    // its indexes kept whose columns it still has, the others dropped. The
    // rows keep their RIDs `rids` (increasing), and the table its next RID
    // (T2: stable, never given twice).
    Expected<void> rebuild(std::string_view key, std::shared_ptr<Table> nt, size_t n,
                           const std::function<void (size_t, Row&)>& row_at,
                           std::span<const int64_t> rids);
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
                        const std::vector<uint8_t>* used, uint64_t from = 0);

    Storage() = default;
    friend class Inspection;
    struct Shared;
    struct Impl;
    Expected<int64_t> put(Table& t, std::optional<int64_t> rid, const Row& row, const Row* old);
    std::unique_ptr<Impl> impl_;
    bool explicit_{};
    bool aborted_{};
    uint64_t version_{1};
    mutable std::shared_ptr<void> catalog_cache_;
};

// FK1: what a foreign key reads of its parent: the table, the unique key its
// columns are, and for each of the key's columns the foreign key's position.
struct FkTarget {
    std::shared_ptr<const Table> parent;
    const UniqueKey* key{};
    std::vector<size_t> order;      // order[i]: the fk's position of key column i
    std::vector<int> child_cols;    // the child's columns, in the fk's order
    std::vector<int> parent_cols;   // the parent's, in the fk's order
};
Expected<FkTarget> fk_target(const Storage& st, const Table& child, const ForeignKey& fk);
// PostgreSQL's pg_get_constraintdef of a foreign key, with the names now.
std::string fk_definition(const Storage& st, const Table& child, const ForeignKey& fk);

// lock_timeout's and statement_timeout's text: milliseconds (0: none).
std::chrono::milliseconds timeout_of(std::string_view t);

// A sequence read as a relation (SELECT * FROM s, docs/sql-sequences-design.md):
// one row, last_value, log_cnt (0), is_called, its state when it is read.
Expected<std::shared_ptr<External>> sequence_relation(std::shared_ptr<const Sequence> q);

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
    char kind{};        // r, v, i, S
};
// The catalog's relations (cached for the catalog's version).
const std::vector<RelationRef>& relation_refs(Storage& st);
// One by its OID, by its key (rel_key); null when none.
const RelationRef* relation_ref(Storage& st, uint64_t oid);
const RelationRef* relation_ref_by_key(Storage& st, std::string_view key);
// An attached relation's OID: PostgreSQL's for its catalog's, else one of
// 10000 + its place among the attached.
uint64_t external_oid(std::string_view name, size_t place);

// An SQL cursor (docs/sql-session-messages-design.md, S3): its query's rows
// taken at DECLARE, and a position: 0 before the first row, size + 1 after
// the last.
struct Prepared;   // database.cpp's

struct Cursor {
    std::string name;
    std::string statement;          // its DECLARE's text (pg_cursors)
    std::vector<std::string> names;
    std::vector<SqlType> types;
    // SS6c (docs/session-store-design.md 7.3.2): its query, its rows made by
    // a fiber as FETCH takes them (null: all taken). `rows` holds those taken
    // from position base + 1: a NO SCROLL cursor's given ones are dropped.
    std::shared_ptr<Prepared> source;
    Rows rows;
    // Positions 1..base: a NO SCROLL cursor's dropped; a SCROLL one's in
    // `table` (SS6d: moved there past work_mem), the rest in `rows`.
    int64_t base{};
    std::unique_ptr<RowTable> table;
    int64_t pos{};
    bool hold{}, binary{}, scroll{true};   // scroll: may move backward
    bool in_txn{};                  // declared in the transaction in progress
    bool pinned{};                  // F6: a PL/pgSQL FOR loop's (kept by a COMMIT in it)
    int64_t created{};              // timestamptz: its DECLARE's time
    uint64_t seq{};                 // its DECLARE's number in the session (ROLLBACK TO's)
};

// A session's cursors, by name (Database::Settings::cursors).
struct Cursors {
    std::map<std::string, std::unique_ptr<Cursor>, std::less<>> by_name;
    uint64_t next_seq{};            // the next DECLARE's `seq`
};

// The rows a FETCH (or MOVE) gives, in order (their positions - 1), and the
// cursor moved: PostgreSQL's for each direction; 55000 for a move backward of
// a NO SCROLL cursor. The cursor's rows up to what it reaches are taken
// (cursor_needs()), or all of them.
Expected<std::vector<size_t>> cursor_fetch(Cursor& c, const ast::FetchDef& f);
// The last position a FETCH (or MOVE) reaches: INT64_MAX for the end.
int64_t cursor_needs(const Cursor& c, const ast::FetchDef& f);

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
// pg_roles: its settings) and its storage (pg_class and the others: its
// catalog, P1 step 3: the storage they were attached to was the first
// session's), for the scope's life (run_external's).
class SessionScope {
public:
    SessionScope(const class Session* s, Storage* st) noexcept;
    ~SessionScope();
    SessionScope(const SessionScope&) = delete;
    SessionScope& operator=(const SessionScope&) = delete;

private:
    const class Session* saved_;
    Storage* saved_st_;
};


}
