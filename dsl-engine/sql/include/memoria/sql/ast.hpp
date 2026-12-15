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

// The SQL AST (docs/sql-engine-design.md, 6 and 6.1): close to PostgreSQL's
// parse tree in shape, so the binder follows its analysis node for node.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace memoria::sql::ast {

struct Expr;
struct JsonClause;
struct Query;
struct TableRef;
using ExprP = std::shared_ptr<Expr>;
using QueryP = std::shared_ptr<Query>;
using TableRefP = std::shared_ptr<TableRef>;

// A position in the statement's text: a byte offset.
using Pos = uint32_t;

// A type modifier not given (a scale may be negative: numeric(5, -2)).
inline constexpr int32_t NoMod = INT32_MIN;

struct TypeName {
    std::string name;   // lower case, words joined by one space ("double precision")
    int32_t m1{-1};       // -1: none
    int32_t m2{NoMod};
};

enum class EK: uint8_t {
    literal,      // lit, text
    column,       // qual (may be empty), name
    param,        // param ($1 or ?)
    unary,        // op ("-", "+", "not"), args[0]
    binary,       // op ("+", "||", "=", "and", ...), args[0..1]
    func,         // name, args, distinct, star (count(*))
    case_,        // args[0] the operand or null; whens: args[1..] pairs (when, then); else_
    cast,         // args[0], type
    is,           // args[0]; what: "null", "true", "false", "unknown", "distinct" (args[1]); negated
    between,      // args[0..2]; negated; symmetric
    in_list,      // args[0], args[1..]; negated
    in_query,     // args[0], query; negated; a quantified comparison: op (=, <, ...), text "any" or "all"
    like,         // args[0..1] (args[2] the escape); negated; op "like" or "ilike"
    exists,       // query
    subquery,     // query: a scalar subquery
    row,          // args: a row value, (a, b, ...) or ROW(...), compared or listed
    // docs/sql-pg-compat-design.md
    array,        // ARRAY[args...], or ARRAY(query)
    subscript,    // args[0][args[1]]; star: a slice args[0][args[1]:args[2]] (a bound null: open)
    any_array,    // args[0] op ANY | ALL (args[1], an array): op, text "any" or "all"
    field,        // args[0]'s field text: (expr).name (P2)
    collate,      // args[0] COLLATE text (a collation's name; its schema's dropped)
    default_,     // DEFAULT: an INSERT's VALUES item or an UPDATE's SET value, the column's default
    // SQL/JSON (J4.1): a constructor, json: its clauses, json->form (json, json_scalar,
    // json_serialize, json_object, json_array, json_objectagg, json_arrayagg; J4.2's
    // json_exists, json_value, json_query; format_json
    // the binder's own: args[0] as FORMAT JSON makes it); args its values (json_object's,
    // json_objectagg's keys and values alternating), query JSON_ARRAY(query)'s;
    // agg_order, filter, over the aggregates'
    json_ctor,
    // args[0] IS [NOT] JSON [json->form: value | scalar | array | object] [WITH UNIQUE KEYS]; negated
    is_json,
};

enum class Lit: uint8_t { null, integer, decimal, string, boolean };

struct OrderItem {
    ExprP expr;
    bool desc{};
    int nulls{};   // 0 default, 1 first, 2 last
};

// A window frame's bound: UNBOUNDED PRECEDING, n PRECEDING, CURRENT ROW, n
// FOLLOWING, UNBOUNDED FOLLOWING.
enum class BoundKind: uint8_t { unbounded_preceding, preceding, current, following, unbounded_following };

struct FrameBound {
    BoundKind kind{BoundKind::current};
    std::shared_ptr<Expr> n;
};

enum class FrameMode: uint8_t { none, rows, range, groups };

// OVER (PARTITION BY ... ORDER BY ... frame).
struct WindowDef {
    std::vector<std::shared_ptr<Expr>> partition;
    std::vector<OrderItem> order;
    FrameMode mode{FrameMode::none};
    FrameBound start{BoundKind::unbounded_preceding, nullptr};
    FrameBound end{BoundKind::current, nullptr};
};

struct Expr {
    EK kind{};
    Pos pos{};
    Lit lit{};
    std::string text;      // literal's text (a string without quotes), the column's name
    std::string qual;      // a column's qualifier
    std::string op;        // an operator or a function's name, lower case
    std::vector<ExprP> args;
    ExprP else_;
    QueryP query;
    TypeName type;
    int param{};
    bool distinct{};
    bool star{};
    bool negated{};
    bool symmetric{};
    std::shared_ptr<WindowDef> over;   // a window function's
    std::shared_ptr<Expr> filter;      // an aggregate's FILTER (WHERE ...)
    std::shared_ptr<JsonClause> json;  // EK::json_ctor's, EK::is_json's
    std::vector<OrderItem> agg_order;  // an aggregate's ORDER BY
    // A call's arguments' names (name => x), "" a positional one; empty when none
    // is named. `variadic`: the index of the VARIADIC argument, -1 none.
    std::vector<std::string> arg_names;
    std::vector<Pos> arg_name_pos;   // where each named argument's name is
    int variadic = -1;
};

// SQL/JSON's FORMAT JSON [ENCODING e] (J4.1); `json` false: none given.
struct JsonFormat {
    bool json{};
    std::string encoding;   // lower case; empty: none
    Pos pos{};
    Pos enc_pos{};          // the encoding's name's
};

// A SQL/JSON constructor's or IS JSON's clauses (EK::json_ctor, EK::is_json).
struct JsonClause {
    std::string form;
    std::vector<JsonFormat> formats;    // a format per argument (Expr::args; a key's none)
    JsonFormat format;                  // JSON()'s, JSON_SERIALIZE's, JSON_ARRAY(query)'s
    int8_t absent{-1};                  // -1 not given, 0 NULL ON NULL, 1 ABSENT ON NULL
    int8_t unique{-1};                  // -1 not given, 0 WITHOUT, 1 WITH UNIQUE [KEYS]
    bool returning{};
    TypeName ret;
    Pos ret_pos{};
    JsonFormat ret_format;
    // J4.2, json_exists, json_value, json_query: args[0] the context item, args[1] the
    // path, then PASSING's values (`names` theirs), then the behaviors' DEFAULTs.
    std::vector<std::string> names;
    int8_t wrapper{-1};   // -1 not given, 0 WITHOUT, 1 WITH [UNCONDITIONAL], 2 WITH CONDITIONAL
    int8_t quotes{-1};    // -1 not given, 0 KEEP, 1 OMIT
    struct Behavior {
        std::string kind;   // empty: not given; error, null, true, false, unknown, empty_array, empty_object, default
        int def = -1;       // DEFAULT's expression: its index in Expr::args
        Pos pos{};
    };
    Behavior on_empty, on_error;
    // JSON_TABLE's column (J4.3): its name, for the messages; args[0] and PASSING's
    // values none (the row's item, the table's).
    std::string column;
};

struct SelectItem {
    ExprP expr;           // null for a star
    std::string alias;
    bool star{};
    std::string star_qual;   // a relation's name or alias; schema.table for a qualified one
};

enum class JoinKind: uint8_t { inner, cross, left, right, full };

// JSON_TABLE (J4.3): its columns, a tree by NESTED PATH.
struct JsonTableCol {
    enum class K: uint8_t { ordinality, value, exists, nested } kind{};
    std::string name;    // the column's; NESTED's: its path's name (empty: none)
    Pos pos{};           // the name's
    // value, exists: JSON_VALUE (FORMAT JSON's, a wrapper's or quotes' JSON_QUERY),
    // JSON_EXISTS of the row's item (args[0] none) by the column's path.
    ExprP fn;
    std::string path;    // NESTED's
    Pos path_pos{};
    std::vector<JsonTableCol> cols;   // NESTED's
};

struct JsonTable {
    ExprP context;
    JsonFormat format;
    ExprP path;                 // a string literal (gram.y checks it)
    std::string path_name;
    Pos name_pos{};
    std::vector<std::string> names;    // PASSING's
    std::vector<ExprP> passing;
    std::vector<JsonFormat> formats;   // PASSING's
    JsonClause::Behavior on_error;
    std::vector<JsonTableCol> cols;
};

struct TableRef {
    enum class K: uint8_t { table, subquery, join, function } kind{};
    Pos pos{};
    Pos name_end{};      // the end of the (qualified) name in the statement's text
    std::string schema;  // the name's schema (empty: by the search path)
    std::string name;
    std::string alias;
    std::vector<std::string> col_aliases;
    QueryP query;
    JoinKind join{};
    TableRefP left, right;
    ExprP on;
    std::vector<std::string> using_cols;
    bool natural{};
    bool lateral{};   // a LATERAL subquery: it sees the FROM's items before it
    std::vector<ExprP> args;   // a function's (name): LATERAL as PostgreSQL's
    std::vector<std::string> arg_names;   // as Expr's
    std::vector<Pos> arg_name_pos;
    int variadic = -1;
    bool ordinality{};   // a function's WITH ORDINALITY: a bigint column "ordinality" after its own
    std::shared_ptr<JsonTable> jtable;   // JSON_TABLE's (kind function, name json_table)
};


struct Cte {
    std::string name;
    std::vector<std::string> cols;
    QueryP query;
};

enum class SetOp: uint8_t { none, union_, intersect, except };

struct Query {
    // A select block, or VALUES, or a set operation of two queries.
    SetOp op{SetOp::none};
    bool all{};
    QueryP left, right;

    bool is_values{};
    std::vector<std::vector<ExprP>> values;

    bool distinct{};
    std::vector<ExprP> distinct_on;
    std::vector<SelectItem> items;
    std::vector<TableRefP> from;
    ExprP where;
    std::vector<ExprP> group;
    // ROLLUP, CUBE, GROUPING SETS (V6): the sets of `group`'s indexes, their
    // concatenations already crossed; empty: a plain GROUP BY.
    std::vector<std::vector<int>> grouping_sets;
    ExprP having;

    std::vector<OrderItem> order;
    ExprP limit, offset;
    bool with_ties{};   // FETCH FIRST ... WITH TIES: the rows tied with the last given too (X-R4)
    std::vector<Cte> with;
    bool recursive{};
    bool locking{};   // FOR UPDATE | SHARE ...: had by the one transaction at a time; refused in a recursive query
    Pos pos{};
};

// A sequence's options as written (docs/sql-sequences-design.md, SQ1): CREATE
// SEQUENCE's and ALTER SEQUENCE's, each in the order given; PostgreSQL's
// DefElem list. `name` lower-cased: as, increment, minvalue, maxvalue, start,
// cache, cycle, owned_by, restart; sequence_name (an identity's, SQ3).
struct SeqOpt {
    std::string name;
    bool no{};                       // NO MINVALUE | MAXVALUE | CYCLE
    bool has_value{};                // a number given (RESTART without one: none)
    std::string value;               // its text, signed ("-5", "1.5")
    TypeName type;                   // AS's
    std::vector<std::string> names;  // OWNED BY's; SEQUENCE NAME's (SQ3: an identity's), its schema first when given
    Pos pos{};
};

// A CREATE DATABASE option (docs/msqld-databases-design.md, D3), gram.y's
// createdb_opt_item: `name` lower-cased ("connection_limit" for CONNECTION
// LIMIT); its value's kind: 's' a string, 'n' a number, 'w' a word, 'd'
// DEFAULT, 'b' TRUE | FALSE ("true", "false"), 0 none.
struct DbOpt {
    std::string name;
    std::string value;
    char kind{};
    Pos pos{};
};

struct ColumnDef {
    std::string name;
    TypeName type;
    bool not_null{};
    bool primary{};
    bool unique{};
    ExprP default_;
    // SQ3: GENERATED ALWAYS ('a') | BY DEFAULT ('d') AS IDENTITY, its sequence's options.
    char identity{};
    std::vector<SeqOpt> identity_opts;
};

enum class SK: uint8_t {
    select, create_table, drop_table, create_index, drop_index, create_view, drop_view,
    insert, update, delete_, begin, commit, rollback,
    savepoint, rollback_to, release,   // name: the savepoint's
    explain,   // query: its plan as rows of text
    truncate,  // names: the tables
    rename,    // ALTER TABLE | VIEW | INDEX name RENAME TO target: object_kind, name, target
    create_schema,   // name, if_not_exists
    drop_schema,     // names, if_exists, cascade
    set,             // SET name TO values; RESET name, SET name TO DEFAULT: values empty
    show,            // SHOW name
    checkpoint,      // CHECKPOINT: the database written to its file
    deallocate,      // DEALLOCATE [PREPARE] name | ALL: name (empty: ALL)
    prepare,         // PREPARE name [(types)] AS statement: name, types, inner
    execute,         // EXECUTE name [(args)]: name, args
    alter_table,     // ALTER TABLE name ADD | DROP | RENAME COLUMN: alter_op, columns (ADD's),
                     // column (DROP's, RENAME's), target (RENAME's), column_if, cascade
    declare_cursor,  // DECLARE name ... CURSOR ... FOR query: name, cursor, query
    fetch,           // FETCH | MOVE [direction] [FROM | IN] name: name, fetch
    close_cursor,    // CLOSE name | ALL: name (empty: ALL)
    maintenance,     // ANALYZE | VACUUM | REINDEX: object_kind ("analyze", ...), names and schemas
                     // (the relations checked; none: all)
    set_constraints, // FK3: SET CONSTRAINTS ALL (object_kind "all") | names (names, schemas); target "deferred" | "immediate"
    set_transaction, // SET TRANSACTION modes: values ("setting=value"); or_replace: SET SESSION CHARACTERISTICS
    discard,         // DISCARD ALL | TEMP | PLANS | SEQUENCES: object_kind ("all", "temp", ...)
    listen,          // LISTEN name
    unlisten,        // UNLISTEN name | *: name (empty: *)
    notify,          // NOTIFY name [, 'payload']: name, values (the payload, or none)
    copy,            // COPY (docs/sql-copy-design.md): copy; a table's schema, name, cols, where;
                     // or inner, the statement whose rows COPY TO writes
    create_sequence, // CREATE [TEMP] SEQUENCE [IF NOT EXISTS] name options: schema, name, temp, seq
    alter_sequence,  // ALTER SEQUENCE [IF EXISTS] name options: schema, name, if_exists, seq
    drop_sequence,   // DROP SEQUENCE: names, schemas, if_exists, cascade
    // Databases (docs/msqld-databases-design.md, D3): a server's.
    create_database, // CREATE DATABASE name [WITH] options: name, db_opts
    drop_database,   // DROP DATABASE [IF EXISTS] name [(FORCE)]: name, if_exists, values (the options' words)
    alter_database,  // ALTER DATABASE name RENAME TO target: name, target
    // Functions (docs/sql-functions-design.md, F1)
    create_function, // CREATE [OR REPLACE] FUNCTION | PROCEDURE: schema, name, or_replace, fn
    drop_function,   // DROP FUNCTION | PROCEDURE | ROUTINE: fn_refs, object_kind, if_exists, cascade
    alter_function,  // ALTER FUNCTION ...: fn_refs[0], object_kind, alter_op ("rename", "schema", "owner",
                     // "options"), target, fn (its options)
    call,            // CALL f(args): call (an EK::func expression)
    do_block,        // DO 'body' [LANGUAGE l]: fn (language, body)
    // Triggers (docs/sql-functions-design.md, F5): the table's schema, name
    create_trigger,  // CREATE [OR REPLACE] TRIGGER: trig, or_replace
    drop_trigger,    // DROP TRIGGER [IF EXISTS] name ON table: column (the trigger), if_exists, cascade
    alter_trigger,   // ALTER TRIGGER name ON table RENAME TO target: column, target
};

// A COPY option, PostgreSQL's DefElem: its name lower-cased (the old syntax's as
// gram.y names it: format, delimiter, force_quote, ...), its argument.
struct CopyOpt {
    enum class Arg: uint8_t { none, word, string, number, star, list };
    std::string name;
    Arg arg{};
    std::string value;               // a word (lower-cased), a string, a number's text
    std::vector<std::string> list;   // a column list, or a parenthesized list's words
    Pos pos{};
};

struct CopyDef {
    bool from{};
    bool program{};
    bool stdio{};                    // STDIN | STDOUT, else `file` (or the program)
    std::string file;
    std::optional<Pos> program_stdio_pos;   // gram.y's "STDIN/STDOUT not allowed with PROGRAM" (@5, @8)
    Pos where_pos{};
    std::vector<CopyOpt> opts;
};

// DECLARE's options (docs/sql-session-messages-design.md, S3).
struct CursorDef {
    bool binary{};
    bool hold{};          // WITH HOLD
    int8_t scroll{};      // 1 SCROLL, -1 NO SCROLL, 0 neither
};

// FETCH's or MOVE's direction: `dir` one of next, prior, first, last, absolute,
// relative, forward, backward; `count` its count (forward's and backward's,
// absolute's and relative's position); `all` FORWARD ALL / BACKWARD ALL.
struct FetchDef {
    std::string dir{"forward"};
    int64_t count{1};
    bool all{};
    bool move{};
};

// A CHECK constraint: its name (empty: chosen by the table, PostgreSQL's).
// CREATE TABLE's LIKE source (F79): its columns go before columns[at].
struct TableLike {
    std::string schema, name;
    size_t at{};
    Pos pos{};                 // the source's name
    uint32_t including{};      // LikeDefaults | LikeConstraints | LikeIndexes | LikeIdentity
    std::string bad_option;    // a word not of PostgreSQL's options
    Pos bad_pos{};             // its position
};
inline constexpr uint32_t LikeDefaults = 1, LikeConstraints = 2, LikeIndexes = 4, LikeIdentity = 8;

struct CheckDef {
    std::string name;
    ExprP expr;
};

// FK1 (docs/sql-foreign-keys-design.md): a foreign key as written.
struct FkDef {
    std::string name;                     // empty: the default (<table>_<cols>_fkey)
    std::vector<std::string> cols;        // the referencing columns (a column's REFERENCES: it)
    std::string schema, table;            // the referenced table
    std::vector<std::string> parent_cols; // empty: its primary key
    char match{'s'};                      // 's' SIMPLE, 'f' FULL, 'p' PARTIAL
    // PostgreSQL's confdeltype and confupdtype: 'a' NO ACTION, 'r' RESTRICT,
    // 'c' CASCADE, 'n' SET NULL, 'd' SET DEFAULT.
    char on_delete{'a'}, on_update{'a'};
    std::vector<std::string> delete_set_cols;   // ON DELETE SET NULL | SET DEFAULT (cols)
    bool update_set_cols{};                     // ON UPDATE SET ... (cols): refused
    bool deferrable{}, deferred{};
    bool not_deferrable{};                      // NOT DEFERRABLE written
    bool not_valid{};                           // ALTER TABLE ADD ... NOT VALID
    bool not_enforced{};                        // NOT ENFORCED (PostgreSQL 18): never checked
    // ALTER CONSTRAINT: the attributes given (the others kept).
    bool alter_deferrability{}, alter_enforceability{};
    Pos pos{};
};

// A function's argument (docs/sql-functions-design.md): its mode ('i' IN, 'o'
// OUT, 'b' INOUT, 'v' VARIADIC), name (empty: none), type, DEFAULT.
struct FnArgDef {
    char mode{'i'};
    bool mode_given{};         // IN, OUT, INOUT, VARIADIC written
    std::string name;
    TypeName type;
    std::string type_schema;   // a schema-qualified type's (a table's row type)
    ExprP def;
    std::string def_text;      // the DEFAULT as written
    Pos pos{};
    Pos type_pos{};
};

// CREATE FUNCTION | PROCEDURE's definition; ALTER FUNCTION's options.
struct FnDef {
    char kind{'f'};                       // 'f' function, 'p' procedure
    std::vector<FnArgDef> args;
    bool has_returns{};
    bool setof{};
    bool returns_table{};                 // RETURNS TABLE (cols): `table` its columns
    TypeName ret;
    std::string ret_schema;               // a schema-qualified result type's
    std::vector<FnArgDef> table;
    std::string language;                 // lower case; empty: not given
    std::vector<std::string> as;          // AS 'body' | AS 'file', 'symbol'
    Pos body_pos{};                       // the AS string's position
    ExprP return_expr;                    // RETURN expr (an SQL-standard body)
    std::string return_text;
    std::vector<std::shared_ptr<struct Stmt>> atomic;   // BEGIN ATOMIC ... END
    bool has_atomic{};
    char volatility{};                    // 'i', 's', 'v'; 0: not given
    std::optional<bool> strict, definer, leakproof;
    std::string parallel;                 // "safe", "restricted", "unsafe"; empty: not given
    std::optional<double> cost, rows;
    // SET name = value | FROM CURRENT (value "\x01current"); RESET name | ALL (value nullopt)
    std::vector<std::pair<std::string, std::optional<std::string>>> set;
    bool window{};
    std::string support;
    std::string atomic_text;              // BEGIN ATOMIC's statements as written
    Pos return_pos{}, atomic_pos{};       // RETURN's expression's, BEGIN ATOMIC's statements' start
    std::set<std::string> seen;           // the options' kinds given (lowering's)
    std::map<std::string, Pos> opt_pos;   // each option kind's first place (its errors')
    Pos ret_pos{};                        // RETURNS' type's
    bool redundant{};                     // an option given twice (42601 conflicting or redundant options)
    Pos redundant_pos{};
    Pos pos{};
};

// F5: CREATE TRIGGER as written.
inline constexpr uint8_t TrigInsert = 1, TrigDelete = 2, TrigUpdate = 4, TrigTruncate = 8;
struct TriggerDef {
    std::string name;
    char timing{'b'};                     // 'b' BEFORE, 'a' AFTER, 'i' INSTEAD OF
    uint8_t events{};                     // TrigInsert | ...
    std::vector<std::string> update_cols; // UPDATE OF
    bool row{};                           // FOR EACH ROW (else STATEMENT)
    ExprP when;                           // WHEN (cond)
    std::string when_text;                // its text as written
    std::string fn_schema, fn_name;       // EXECUTE FUNCTION's
    std::vector<std::string> args;        // its arguments as strings
    bool constraint{};                    // CONSTRAINT TRIGGER (refused)
    bool referencing{};                   // REFERENCING (refused)
    struct Ref {
        bool old{};                       // OLD (else NEW)
        bool table{};                     // TABLE (else ROW)
        std::string name;
    };
    std::vector<Ref> refs;                // REFERENCING's items
    bool from{};                          // FROM table (refused)
    bool attrs{};                         // DEFERRABLE etc. given
    Pos pos{}, when_pos{}, referencing_pos{};
};

// A function named by DROP or ALTER: its name, and its arguments' types when given.
struct FnRef {
    std::string schema, name;
    bool has_args{};
    std::vector<FnArgDef> args;
    Pos pos{};
};

// INSERT's ON CONFLICT: the arbiter (columns, a constraint's name, or none:
// every unique key), DO NOTHING or DO UPDATE SET ... WHERE (docs 6.6).
struct OnConflict {
    std::vector<std::string> cols;
    std::string constraint;
    bool update{};
    std::vector<std::pair<std::string, ExprP>> sets;
    ExprP where;
};

struct Stmt {
    SK kind{};
    Pos pos{};
    std::string text;              // the statement's own text
    // Its names longer than 63 bytes, truncated (PostgreSQL's NAMEDATALEN):
    // their notices' messages, given at each run.
    std::vector<std::string> truncated;
    QueryP query;                  // select, create view, insert's source, create table ... as
    std::string schema;            // name's schema (empty: by the search path)
    std::string name;              // table, index or view
    std::string table_schema;      // create index's table's schema
    std::string table;             // create index's table
    std::vector<std::string> names;   // drop's; create table ... as: the columns' names
    std::vector<std::string> schemas; // the schemas of drop's and truncate's names
    std::vector<std::string> values;  // SET's; BEGIN's and SET TRANSACTION's modes (transaction_isolation=read committed);
                                      // EXPLAIN's options (name=value)
    bool if_exists{};
    bool if_not_exists{};
    bool cascade{};                // DROP ... CASCADE
    bool or_replace{};             // CREATE OR REPLACE VIEW
    bool temp{};                   // CREATE TEMP TABLE | VIEW
    Pos name_pos{};                // CREATE TABLE | VIEW's name
    char on_commit{};              // CREATE TEMP TABLE ... ON COMMIT: 'p' PRESERVE ROWS, 'd' DELETE ROWS, 'x' DROP
    bool local{};                  // SET LOCAL
    std::vector<FkDef> fkeys;      // CREATE TABLE's, ALTER TABLE ADD's foreign keys (FK1)
    std::shared_ptr<FnDef> fn;     // CREATE FUNCTION's, ALTER FUNCTION's options, DO's
    std::vector<FnRef> fn_refs;    // DROP FUNCTION's, ALTER FUNCTION's
    std::shared_ptr<TriggerDef> trig;   // CREATE TRIGGER's (F5)
    ExprP call;                    // CALL's
    std::string object_kind;       // rename's: "table", "view", "index"
    std::string target;            // rename's new name
    std::string alter_op;          // ALTER TABLE's: "add", "drop", "rename"
    std::string column;            // ALTER TABLE's column (DROP, RENAME)
    bool column_if{};              // ADD COLUMN IF NOT EXISTS, DROP COLUMN IF EXISTS
    bool unique{};
    std::vector<ColumnDef> columns;
    std::vector<std::vector<std::string>> unique_keys;   // primary key first when `has_pk`
    std::vector<std::string> key_names;                  // of unique_keys (empty: the default)
    std::vector<CheckDef> checks;
    std::vector<TableLike> likes;        // CREATE TABLE's LIKE sources
    bool has_pk{};
    bool multiple_pk{};
    std::vector<std::string> cols;       // insert's columns, index's columns, view's columns
    std::vector<std::string> opclasses;  // index's columns' operator classes (empty: the default)
    std::vector<std::pair<std::string, ExprP>> sets;
    std::string alias;
    ExprP where;
    std::shared_ptr<OnConflict> on_conflict;
    std::vector<SelectItem> returning;   // INSERT's, UPDATE's, DELETE's
    CursorDef cursor;                    // DECLARE's
    FetchDef fetch;                      // FETCH's, MOVE's
    std::shared_ptr<Stmt> inner;         // PREPARE's statement
    std::vector<TypeName> types;         // PREPARE's parameters' types
    std::vector<ExprP> args;             // EXECUTE's parameters
    std::shared_ptr<CopyDef> copy;       // COPY's
    std::vector<DbOpt> db_opts;   // CREATE DATABASE's
    std::vector<SeqOpt> seq;      // CREATE | ALTER SEQUENCE's options; ALTER COLUMN's identity options (SET, RESTART)
    ExprP default_;               // ALTER COLUMN c SET DEFAULT's (alter_op "default"; none: DROP DEFAULT)
    bool restart_identity{};      // TRUNCATE ... RESTART IDENTITY
    // SQ3: ALTER COLUMN's identity (alter_op "identity_add" | "identity_set" | "identity_drop"):
    // ADD's and SET GENERATED's kind ('a', 'd'; none: not set); INSERT's OVERRIDING
    // SYSTEM ('s') | USER ('u') VALUE.
    char identity{};
    char overriding{};
};

using StmtP = std::shared_ptr<Stmt>;

}
