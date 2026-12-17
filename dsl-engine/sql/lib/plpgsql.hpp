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

#pragma once

// PL/pgSQL (docs/sql-functions-design.md, 4; F2): a function's text parsed into
// blocks and statements, their SQL parts kept as text (compiled at their first
// run, PostgreSQL's), each with its place for errors.

#include <memoria/core/error.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace memoria::sql::plpgsql {

// An SQL part: an expression or a statement's text, its offset in the body.
struct Text {
    std::string sql;
    uint32_t pos{};
    bool empty() const noexcept { return sql.empty(); }
};

// A variable named in a statement: its name's parts (a.b: a record's field or a
// block's variable).
using Name = std::vector<std::string>;

struct Stmt;
using StmtP = std::shared_ptr<const Stmt>;
using Stmts = std::vector<StmtP>;

struct Decl {
    std::string name;
    int line{};
    uint32_t pos{};
    Text type;                     // as written ("integer", "t%ROWTYPE", "x%TYPE", "record")
    bool constant{};
    bool not_null{};
    uint32_t not_null_pos{};
    std::optional<Text> def;       // DEFAULT, := or =
    std::string collation;         // G15: its COLLATE (empty: none)
    uint32_t collation_pos{};
    std::optional<Name> alias;     // ALIAS FOR name | $n
    bool cursor{};                 // a bound cursor (F6): its type refcursor, its value its name
    int cursor_scroll{};           // -1 NO SCROLL, 1 SCROLL, 0 neither
    std::vector<std::pair<std::string, Text>> cursor_args;   // its arguments: names, types
    Text cursor_query;
};

struct Handler {
    // The conditions: names (division_by_zero, others) or "SQLSTATE xxxxx".
    std::vector<std::string> conditions;
    Stmts body;
    int line{};
};

struct Block {
    std::string label;
    std::vector<Decl> decls;
    Stmts body;
    std::vector<Handler> handlers;
    bool exception{};              // an EXCEPTION clause (a subtransaction)
    int line{};
};

enum class Kind : uint8_t {
    block, assign, if_, case_, loop, while_, fori, fors, fore, forc, foreach, exit, continue_,
    return_, return_next, return_query, raise, assert_, perform, sql, execute, getdiag, null_,
    call, open, fetch, move, close, commit, rollback
};

// plpgsql_stmt_typename: the statement's words in CONTEXT lines.
const char* kind_name(const Stmt& s) noexcept;

struct RaiseOption {
    std::string name;              // message, detail, hint, errcode, column, constraint, datatype, table, schema
    Text value;
};

struct Stmt {
    Kind kind{};
    int line{};
    uint32_t pos{};
    std::string label;                 // <<label>> of a block or a loop
    uint32_t label_pos{};              // EXIT's and CONTINUE's label's
    std::vector<uint32_t> target_pos;  // FOR's, INTO's, GET DIAGNOSTICS' targets' places
    std::string assign_text;           // an assignment as written ("x.f := 1"), CONTEXT's

    // assign: the target and its subscripts; the value.
    Name target;
    std::vector<Text> subscripts;
    std::vector<Text> uppers;          // a slice's upper bounds (x[lo:hi] := ...), empty if an element's
    Text expr;                         // assign's value; WHILE's, EXIT's WHEN, RETURN's, ASSERT's,
                                       // FOREACH's array, EXECUTE's string, CASE's operand
    // IF / CASE: conditions and their branches (CASE: a WHEN's expressions, comma separated).
    std::vector<Text> conds;
    std::vector<Stmts> branches;
    Stmts else_;
    bool has_else{};
    // loops' bodies, a block's
    Stmts body;
    std::shared_ptr<const Block> block;
    // FOR: the variables; integer bounds; a query (fors), a string (fore), USING.
    std::vector<Name> vars;
    Text lo, hi, by;
    bool reverse{};
    Text query;                        // fors, return_query, perform, sql, the cursor's (forc)
    std::vector<Text> using_;
    int slice{};                       // FOREACH ... SLICE n
    // sql, execute: INTO targets
    std::vector<Name> into;
    bool strict{};
    bool has_into{};
    // RAISE: the level, the condition (a name or "SQLSTATE xxxxx"), the format and its
    // parameters, USING's options; no format, no condition: a re-raise.
    std::string level;
    std::string condition;
    std::optional<std::string> format;
    std::vector<Text> params;
    std::vector<RaiseOption> options;
    // ASSERT's message; RETURN QUERY EXECUTE's string in expr
    std::optional<Text> message;
    bool dynamic{};
    // GET [STACKED] DIAGNOSTICS: (target, item)
    bool stacked{};
    std::vector<std::pair<Name, std::string>> diag;
    // EXIT / CONTINUE: the label (in label), WHEN's condition (in expr)
    // F6: OPEN, FETCH, MOVE, CLOSE, FOR over a cursor: the cursor's variable;
    // OPEN's scroll (-1 NO SCROLL, 1 SCROLL) and its query (`query`, EXECUTE's
    // string in expr with dynamic); a bound cursor's arguments (a name each for
    // name := value, else empty); FETCH's and MOVE's direction (next, prior,
    // first, last, absolute, relative, forward, backward) and count (none: 1).
    std::string cursor;
    uint32_t cursor_pos{};
    int scroll{};
    std::vector<Text> cursor_args;
    std::vector<std::string> cursor_arg_names;
    std::string direction;
    Text count;
    bool count_all{};
    bool txn_command{};   // an SQL statement of transaction control (BEGIN, SAVEPOINT, ...): refused when run
};

struct Function {
    std::shared_ptr<const Block> block;
    int lines{};                       // the body's lines
    // #variable_conflict, #print_strict_params
    std::string variable_conflict;          // empty: plpgsql.variable_conflict's
    std::optional<bool> print_strict_params;   // none: plpgsql.print_strict_params
};

// The text of a function's body (or a DO block's) parsed: PostgreSQL's syntax
// errors (42601) with their places in the body (`sql_position`: 1-based).
Expected<std::shared_ptr<const Function>> parse(std::string_view body);

// Each SQL part of the function: `expr` true for an expression (run as
// "SELECT " + its text), false for a statement's text.
// Every statement of the function, nested ones too.
// A compilation error's CONTEXT names the function as this: its caller (CREATE,
// DO) puts the name in.
inline constexpr std::string_view CompileMark = "\x02function\x02";

void for_each_stmt(const Function& f, const std::function<void (const Stmt&)>& fn);

void for_each_text(const Function& f, const std::function<void (const Text&, bool expr)>& fn);

}
