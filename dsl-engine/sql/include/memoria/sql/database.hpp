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

// The SQL engine's API (docs/sql-engine-design.md, 6.1): a database over a
// Memoria store, prepared statements stepped row by row, as SQLite's.
//
//   auto db = *Database::open();
//   db.exec("CREATE TABLE t(a integer, b text)");
//   auto st = *db.prepare("SELECT a, b FROM t WHERE a > $1");
//   st.bind(1, Value::of_int(TypeId::int4, 10));
//   while (*st.step()) { ... st.column(0) ... }
//
// Errors are Expected's: the message is PostgreSQL's where it defines one,
// ending with "(SQLSTATE xxxxx)"; sqlstate() reads the code back.

#pragma once

#include <memoria/sql/value.hpp>

#include <memoria/core/error.hpp>

#include <map>
#include <span>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

class Engine;
struct Cursors;
struct NamedStatements;
}

namespace memoria::tables {
class Relation;
}

namespace memoria::sql {
struct Prepared;

// The SQLSTATE of an engine's error ("XX000" when it has none).
std::string sqlstate(const Error& e);
// The error's message without its SQLSTATE (PostgreSQL's ErrorResponse 'M').
std::string sql_message(const Error& e);
// Its DETAIL (PostgreSQL's ErrorResponse 'D'); empty: none.
std::string sql_detail(const Error& e);
// An error of that SQLSTATE, message and DETAIL (a server's own errors too).
Unexpected sql_error_detail(std::string_view state, std::string message, std::string_view detail);
// Where in the statement's text the error is: 1 + its byte offset in the text
// the statement was prepared from; 0 when it has no position
// (docs/sql-session-messages-design.md, S1).
int sql_position(const Error& e);
// PostgreSQL's ErrorResponse 'P' of the error of a statement at byte `offset`
// of `text` (a script's statement: its Stmt::pos): 1-based, in characters
// (UTF-8 code points) of `text`; 0 when the error has no position.
int pg_error_position(const Error& e, std::string_view text, size_t offset = 0);

// A result column's source, PostgreSQL's (RowDescription's table OID and
// attribute number): a table's or a view's column named in the select list,
// through subqueries and CTEs; {0, 0} for anything else.
struct ColumnOrigin {
    uint32_t table_oid{};
    int16_t column{};
};

// A message of a statement's run besides its rows and its error: PostgreSQL's
// NoticeResponse (docs/sql-session-messages-design.md, S2).
struct Notice {
    std::string severity;   // "NOTICE" or "WARNING"
    std::string sqlstate;
    std::string message;
    std::string detail;     // empty: none
};

// kb-anchor: sql.database.statement
class Statement {
public:
    Statement() = default;

    // The parameters: $1.. (or ?), 1-based. A value is cast to the type the
    // statement infers for the parameter; strings are copied.
    Expected<void> bind(int index, const Value& v);
    void clear_bindings();

    // The next row: true when there is one, false when done. A statement that
    // returns no rows runs on its first step.
    Expected<bool> step();
    // Back to before the first step; the bindings stay.
    void reset();

    size_t column_count() const;
    const std::string& column_name(size_t i) const;
    SqlType column_type(size_t i) const;
    ColumnOrigin column_origin(size_t i) const;
    // The notices of its last run, in order (after its first step).
    const std::vector<Notice>& notices() const;
    // The current row's value; valid until the next step.
    const Value& column(size_t i) const;

    // The rows a DML statement changed.
    int64_t changes() const;
    // Its parameters' types as the statement infers them (a protocol's
    // ParameterDescription); text where nothing says (a DML statement's
    // parameters before its first run).
    size_t param_count() const;
    SqlType param_type(size_t i) const;
    // PostgreSQL's command tag of the last run ("SELECT 3", "INSERT 0 1",
    // "CREATE TABLE", ...): what psql prints and the protocol's CommandComplete.
    const std::string& tag() const;

    const std::string& text() const;

private:
    friend class Database;
    explicit Statement(std::shared_ptr<Prepared> p): p_(std::move(p)) {}
    std::shared_ptr<Prepared> p_;
};

// kb-anchor: sql.database.api
class Database {
public:
    // A database in a new memory store.
    static Expected<Database> open();
    // A database in a file: read when the file is there, made when it is not.
    // It is written by checkpoint() (and CHECKPOINT) and when the database is
    // closed (its last Database and Statement gone), not at each commit: a
    // process that dies loses the commits since (docs/sql-tables-design.md, T-i).
    static Expected<Database> open(std::string_view path);
    // The database to its file, outside a transaction (none: an error).
    Expected<void> checkpoint();

    // One statement (a trailing ';' allowed). `declared`: its parameters'
    // types, $1 first (a protocol's Parse; unknown: inferred from the
    // statement, as when none is given); a parameter's value is cast to it.
    Expected<Statement> prepare(std::string_view sql, std::span<const SqlType> declared = {});

    // Every statement of the script, in order; stops at the first error.
    Expected<void> exec(std::string_view sql);

    bool in_transaction() const;
    // PostgreSQL's transaction status: 'I' idle, 'T' in a transaction, 'E' in
    // a failed one (its statements refused until ROLLBACK).
    char transaction_status() const;

    // The session's settings (SET, RESET, SHOW: PostgreSQL's parameters the
    // engine knows). A server with many connections on one database keeps one
    // per connection and gives it to the database before each of the
    // connection's statements (msqld: docs/msql-design.md, M3).
    struct Settings {
        std::vector<std::string> search_path{"$user", "public"};
        std::map<std::string, std::string> values;   // the ones set, by lower-case name
        // The session's SQL cursors (DECLARE; docs/sql-session-messages-design.md,
        // S3): none until the first DECLARE; a copy shares them.
        std::shared_ptr<Cursors> cursors;
        // Its prepared statements (PREPARE's, and a server's named ones it
        // adds): none until the first; a copy shares them.
        std::shared_ptr<NamedStatements> prepared;
    };
    Settings settings() const;
    void set_settings(Settings s);
    // SET name = 'value', as the statement (a startup message's parameters).
    Expected<void> set(std::string_view name, std::string_view value);
    // SHOW name.
    Expected<std::string> show(std::string_view name) const;

    // The session's prepared statements by name: PREPARE's, and the ones a
    // server adds for its protocol's named statements (Parse), one namespace
    // as PostgreSQL's: EXECUTE runs either, a name is taken once (42P05).
    Expected<void> add_prepared(std::string_view name, const Statement& st);
    std::optional<Statement> find_prepared(std::string_view name) const;
    // Dropped (empty name: all); false when there was none of the name.
    bool drop_prepared(std::string_view name);
    // The parameters a server reports (PostgreSQL's ParameterStatus): names as
    // PostgreSQL spells them, the current values.
    std::vector<std::pair<std::string, std::string>> reported() const;

    // A relation of the table model read by queries as a table of this name
    // (docs/sql-engine-design.md 6.5, R3): read-only, its access patterns chosen by
    // the equalities of its columns. Not stored: the database's for its life.
    Expected<void> attach(std::string name, std::shared_ptr<const tables::Relation> rel);

private:
    explicit Database(std::shared_ptr<Engine> e): e_(std::move(e)) {}
    std::shared_ptr<Engine> e_;
};

}
