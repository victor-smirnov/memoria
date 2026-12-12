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

#include <atomic>
#include <chrono>
#include <map>
#include <optional>
#include <span>
#include <memory>
#include <string>
#include <string_view>
#include <functional>
#include <vector>

namespace memoria::sql {

class Engine;
struct Cursors;
struct NamedStatements;
struct TempSchema;
struct SessionEntry;

// A notification (NOTIFY, docs/sql-notify-design.md): the sending session's
// process ID, the channel, the payload.
struct Notification {
    int32_t pid{};
    std::string channel;
    std::string payload;
};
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
// Its CONTEXT (ErrorResponse 'W': where it happened, "JSON data, line 1: ..."); empty: none.
std::string sql_context(const Error& e);
// An error of that SQLSTATE, message and DETAIL (a server's own errors too).
Unexpected sql_error_detail(std::string_view state, std::string message, std::string_view detail);
// Its HINT (ErrorResponse 'H'); empty: none.
std::string sql_hint(const Error& e);
// The same with a CONTEXT, a HINT, or any of them (an empty one: none).
Unexpected sql_error_context(std::string_view state, std::string message, std::string_view detail, std::string_view context);
Unexpected sql_error_detail_hint(std::string_view state, std::string message, std::string_view detail, std::string_view hint);
Unexpected sql_error_fields(std::string_view state, std::string message, std::string_view detail, std::string_view hint,
                            std::string_view context);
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
    std::string context;    // CONTEXT (a COPY's "COPY t"); empty: none
};

// A COPY's stream (docs/sql-copy-design.md): FROM STDIN pulls chunks from `in`
// until it returns an empty optional (the end; a chunk need not end at a line's
// end); TO STDOUT pushes a chunk a row to `out` (the protocol's CopyData: a
// header line and json's brackets one each, binary's header with the first row,
// its trailer alone). An error a callback returns ends the statement with it
// (a client's CopyFail: 57014 "COPY from stdin failed: ...").
struct CopyStreams {
    std::function<Expected<std::optional<std::string_view>>()> in;
    std::function<Expected<void>(std::string_view)> out;
};

// What a COPY is, known after prepare (a server's CopyInResponse and
// CopyOutResponse): none for another statement.
enum class CopyDir: uint8_t { none, in, out };

// kb-anchor: sql.database.statement
class Statement {
public:
    Statement() = default;

    // The parameters: $1.. (or ?), 1-based. A value is cast to the type the
    // statement infers for the parameter; strings are copied.
    Expected<void> bind(int index, const Value& v);
    void clear_bindings();
    // Its result's columns fixed from now (a server's prepared statement,
    // whose client holds their description): a re-plan after DDL that
    // changes their types fails with 0A000, as PostgreSQL's; a Statement
    // without it is re-planned to the new columns.
    void fix_result_shape();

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
    // A statement of a simple query (no values come with it): one that
    // reads $n is PostgreSQL's 42P02 "there is no parameter $n" (Q-R12: it
    // read NULL).
    Expected<void> require_no_params() const;
    SqlType param_type(size_t i) const;
    // PostgreSQL's command tag of the last run ("SELECT 3", "INSERT 0 1",
    // "CREATE TABLE", ...): what psql prints and the protocol's CommandComplete.
    const std::string& tag() const;

    const std::string& text() const;

    // COPY ... FROM STDIN | TO STDOUT (docs/sql-copy-design.md): its streams,
    // given before its step; its direction, its format binary or not, its
    // columns (json: one) as the protocol's CopyIn/OutResponse tells them.
    void copy_streams(CopyStreams s);
    CopyDir copy_direction() const;
    bool copy_binary() const;
    size_t copy_column_count() const;

private:
    friend class Database;
    explicit Statement(std::shared_ptr<Prepared> p): p_(std::move(p)) {}
    std::shared_ptr<Prepared> p_;
};

// Stops a running statement (docs/sql-interrupt.md): request() from any
// thread, or a budget per statement. The statement fails with 57014
// (query_canceled). A request fails one statement: the one running, or the
// next when none runs (the failure consumes it); clear() drops a request
// not consumed (PostgreSQL's server drops a cancel reaching an idle session).
class Interrupt {
public:
    void request() noexcept { requested_.store(true, std::memory_order_relaxed); }
    // A deadline for each following statement from its start; 0: none.
    void set_budget(std::chrono::milliseconds budget) noexcept {
        budget_ms_.store(budget.count() > 0 ? budget.count() : 0, std::memory_order_relaxed);
    }
    std::chrono::milliseconds budget() const noexcept {
        return std::chrono::milliseconds(budget_ms_.load(std::memory_order_relaxed));
    }
    bool requested() const noexcept { return requested_.load(std::memory_order_relaxed); }
    void clear() noexcept { requested_.store(false, std::memory_order_relaxed); }

private:
    std::atomic<bool> requested_{false};
    std::atomic<int64_t> budget_ms_{0};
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
    // The end of the database's use: a file's database written if it changed
    // (an open transaction rolled back), its error returned; nothing is
    // written at destruction after. A program reporting a lost write calls
    // it (review Q-R15: msql exited 0 when its last write failed).
    Expected<void> close();

    // One statement (a trailing ';' allowed). `declared`: its parameters'
    // types, $1 first (a protocol's Parse; unknown: inferred from the
    // statement, as when none is given); a parameter's value is cast to it.
    Expected<Statement> prepare(std::string_view sql, std::span<const SqlType> declared = {});

    // Every statement of the script, in order; stops at the first error.
    Expected<void> exec(std::string_view sql);

    // COPY ... FROM | TO 'file' allowed (docs/sql-copy-design.md): the process
    // is its user (an embedded program, msql); a server leaves it off, and a
    // file is PostgreSQL's 42501 for a role without pg_read_server_files.
    void allow_server_files(bool on);

    bool in_transaction() const;
    // PostgreSQL's transaction status: 'I' idle, 'T' in a transaction, 'E' in
    // a failed one (its statements refused until ROLLBACK).
    char transaction_status() const;
    // An error found outside the engine (a statement the caller could not
    // parse) in a transaction: aborts it, as the engine's own errors do
    // (PostgreSQL's 25P02 until ROLLBACK; review Q-R5). Outside one: nothing.
    void fail_transaction();
    // Statements of a session not holding the database (a server's SET,
    // SHOW, Describe while another session's transaction is open): they
    // neither see nor abort that transaction (Q-R9).
    void set_detached(bool on);
    // A server's implicit transaction block of statements not holding the
    // database (a Query's or an extended batch's settings-only statements):
    // SET LOCAL and set_config(..., true) last to its end, as PostgreSQL's
    // implicit block (Q-R27): on while its statements run; its end puts
    // their settings back.
    // `warn`: an extended batch's (PostgreSQL's SET LOCAL there warns, and
    // lasts to the Sync).
    void set_implicit_block(bool on, bool warn = false);
    void end_implicit_block();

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
        // Its temporary relations' schema (docs/sql-temp-tables-design.md):
        // none until the first temporary relation; a copy shares it.
        std::shared_ptr<TempSchema> temp;
        // A temporary schema made (its relations to drop at the session's end).
        bool has_temp() const;
        // Its entry in the engine's registry of sessions (docs/sql-notify-design.md):
        // its process ID, channels, notifications; made by Database::set_session or
        // on the first need; a copy shares it.
        std::shared_ptr<SessionEntry> session;
        // SET LOCAL's bookkeeping: the settings it changed as before it
        // (nullopt: unset) and the search path, put back at the transaction's
        // (or the implicit block's) end; the session's own (Q-R27: another
        // session's SET LOCAL was put back into the holder's settings).
        std::map<std::string, std::optional<std::string>> local_saved;
        std::optional<std::vector<std::string>> local_search_path;
        // Its notifications received, taken (whichever session's settings the
        // database holds now).
        std::vector<Notification> take_notifications() const;
        // The session ended: it leaves the registry's deliveries (its wake not called again).
        void end_session() const;
        // The text pg_stat_activity shows for the statements run next: the
        // client's (a Query's, an Execute's statement's), not each statement's.
        void set_client_query(std::string text) const;
        // Waiting for the database (a server's lock): pg_stat_activity shows the
        // session active, its query, wait_event Lock; after, the wait ended
        // (not `acquired`: the statement failed, the session idle).
        void set_waiting(bool on, bool acquired = true) const;
    };
    Settings settings() const;
    void set_settings(Settings s);
    // SET name = 'value', as the statement (a startup message's parameters).
    Expected<void> set(std::string_view name, std::string_view value);
    // A startup's parameter: set, and the session's value for RESET, SET ...
    // TO DEFAULT and RESET ALL (PostgreSQL's reset value).
    Expected<void> set_startup(std::string_view name, std::string_view value);
    // SHOW name.
    Expected<std::string> show(std::string_view name) const;

    // The session's prepared statements by name: PREPARE's, and the ones a
    // server adds for its protocol's named statements (Parse), one namespace
    // as PostgreSQL's: EXECUTE runs either, a name is taken once (42P05).
    Expected<void> add_prepared(std::string_view name, const Statement& st);
    std::optional<Statement> find_prepared(std::string_view name) const;
    // Dropped (empty name: all); false when there was none of the name.
    bool drop_prepared(std::string_view name);
    // The interrupt of the database's statements (docs/sql-interrupt.md):
    // shared with any thread that may stop them.
    std::shared_ptr<Interrupt> interrupt() const;

    // The current session's entry in the registry: its process ID (NOTIFY's
    // sender, NotificationResponse's), and a function called when a notification
    // arrives for it from another session's commit (on the committing fiber).
    void set_session(int32_t pid, std::function<void()> wake = {});
    // The current session's notifications received, taken.
    std::vector<Notification> take_notifications();

    // The parameters a server reports (PostgreSQL's ParameterStatus): names as
    // PostgreSQL spells them, the current values.
    std::vector<std::pair<std::string, std::string>> reported() const;
    // The same of a session's settings not in the database now (a server's
    // idle session; no swap of them in).
    static std::vector<std::pair<std::string, std::string>> reported(const Settings& s);
    // Calls fn(name, value) for each reported parameter (none made).
    static void each_reported(const Settings& s, const std::function<void(std::string_view, std::string_view)>& fn);
    void each_reported(const std::function<void(std::string_view, std::string_view)>& fn) const;

    // A relation of the table model read by queries as a table of this name
    // (docs/sql-engine-design.md 6.5, R3): read-only, its access patterns chosen by
    // the equalities of its columns. Not stored: the database's for its life.
    Expected<void> attach(std::string name, std::shared_ptr<const tables::Relation> rel);

private:
    explicit Database(std::shared_ptr<Engine> e): e_(std::move(e)) {}
    std::shared_ptr<Engine> e_;
};

}
