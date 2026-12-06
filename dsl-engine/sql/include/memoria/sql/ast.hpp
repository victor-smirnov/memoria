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
#include <string>
#include <vector>

namespace memoria::sql::ast {

struct Expr;
struct Query;
struct TableRef;
using ExprP = std::shared_ptr<Expr>;
using QueryP = std::shared_ptr<Query>;
using TableRefP = std::shared_ptr<TableRef>;

// A position in the statement's text: a byte offset.
using Pos = uint32_t;

struct TypeName {
    std::string name;   // lower case, words joined by one space ("double precision")
    int32_t m1{-1}, m2{-1};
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
    std::vector<OrderItem> agg_order;  // an aggregate's ORDER BY
};

struct SelectItem {
    ExprP expr;           // null for a star
    std::string alias;
    bool star{};
    std::string star_qual;   // a relation's name or alias; schema.table for a qualified one
};

enum class JoinKind: uint8_t { inner, cross, left, right, full };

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
    ExprP having;

    std::vector<OrderItem> order;
    ExprP limit, offset;
    std::vector<Cte> with;
    bool recursive{};
    bool locking{};   // FOR UPDATE | SHARE ...: had by the one transaction at a time; refused in a recursive query
    Pos pos{};
};

struct ColumnDef {
    std::string name;
    TypeName type;
    bool not_null{};
    bool primary{};
    bool unique{};
    ExprP default_;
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
    set_transaction, // SET TRANSACTION modes: values ("setting=value"); or_replace: SET SESSION CHARACTERISTICS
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
struct CheckDef {
    std::string name;
    ExprP expr;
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
    bool references{};             // CREATE TABLE's foreign key (refused)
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
    bool has_pk{};
    bool multiple_pk{};
    std::vector<std::string> cols;       // insert's columns, index's columns, view's columns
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
};

using StmtP = std::shared_ptr<Stmt>;

}
