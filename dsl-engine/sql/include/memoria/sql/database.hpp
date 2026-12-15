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
#include <cstddef>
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
// An error of a statement a function ran (PostgreSQL's internal query): its
// text and the place in it (1-based characters); empty, 0: none.
std::string sql_internal_query(const Error& e);
int sql_internal_position(const Error& e);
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
    std::string hint;       // HINT (RAISE ... USING HINT); empty: none
    int position{};         // a place in the statement's text, as an error's (0: none)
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

    // The session's writers become the calling fiber's (W3): an embedded
    // entry point's call runs in a fiber of its own (sql::embedded, SS6e).
    void adopt() noexcept;

    // Rows given to `sink` as the plan makes them (docs/sql-streaming-results.md):
    // a SELECT's, an EXPLAIN's, a SHOW's are not kept; another statement
    // runs as step() runs it and its rows (RETURNING, FETCH) go to `sink`
    // after. In the sink column(i) is the current row's value. After some
    // step()s: the rows left. The tag counts the rows given (S2).
    using RowSink = std::function<Expected<void>()>;
    Expected<void> stream(const RowSink& sink);

    // Held by a sink while it blocks (a socket's write): the engine's thread
    // state set aside, as at a statement's yield; the thread's other
    // statements run meanwhile. The row is not read after it (S6).
    class Suspension {
    public:
        Suspension() noexcept;
        ~Suspension() noexcept;
        Suspension(const Suspension&) = delete;
        Suspension& operator=(const Suspension&) = delete;
    private:
        alignas(16) std::byte state_[128];
    };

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
    // A SELECT that calls nextval or setval: it writes the snapshot (a
    // server runs it on the database's thread; docs/sql-sequences-design.md, W).
    bool writes_sequences() const;

    // COPY ... FROM STDIN | TO STDOUT (docs/sql-copy-design.md): its streams,
    // given before its step; its direction, its format binary or not, its
    // columns (json: one) as the protocol's CopyIn/OutResponse tells them.
    void copy_streams(CopyStreams s);
    CopyDir copy_direction() const;
    bool copy_binary() const;
    size_t copy_column_count() const;

private:
    friend class Database;
    Statement(std::shared_ptr<Prepared> p, std::shared_ptr<Engine> owner): p_(std::move(p)), owner_(std::move(owner)) {}
    std::shared_ptr<Prepared> p_;
    // The session it runs in, kept while the statement is (a database ends
    // with its last Database and Statement). The statement's own state
    // points to it without owning it: the session keeps PREPARE's and a
    // server's named statements, and its cursors (they owned the session
    // they were kept by: neither ended).
    std::shared_ptr<Engine> owner_;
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

// The store a new database file is made as (docs/msqld-parallelism-design.md,
// P0). memory: a memory store, its image written at checkpoints and at the
// end; oltp: an OLTP store, each commit durable, no savepoints (0A000).
enum class StoreKind { memory, oltp };

// P6 (docs/msqld-parallelism-design.md): a statement running longer than
// `slice` lets the other fibers of its thread run at its polls (every 1024
// rows), then goes on; 0 (the default): never. Process-wide; a server of
// many sessions on fibers sets it (msqld --statement-slice).
// `yield` (none: the fiber's yield) is what a statement calls to let the
// others run: msqld's polls the reactor's I/O on the way.
void set_statement_slice(std::chrono::microseconds slice, void (*yield)() = nullptr) noexcept;
std::chrono::microseconds statement_slice() noexcept;

// kb-anchor: sql.database.api
class Database {
public:
    // A database in a new memory store (MEMORIA_SQL_STORE=oltp: an OLTP store
    // in a file of its own under TMPDIR, removed at its end; for tests).
    static Expected<Database> open();
    // A database in a file: read when the file is there, made when it is not.
    // It is written by checkpoint() (and CHECKPOINT) and when the database is
    // closed (its last Database and Statement gone), not at each commit: a
    // process that dies loses the commits since (docs/sql-tables-design.md, T-i).
    static Expected<Database> open(std::string_view path);
    // A file made as `kind` when it is not there; an existing file is opened
    // as the kind it is (an OLTP store: each commit durable, the file is the
    // store, checkpoint() flushes).
    static Expected<Database> open(std::string_view path, StoreKind kind);
    // The store the database is in.
    StoreKind store_kind() const;
    // A new session of the same database (P1, docs/msqld-parallelism-design.md):
    // its own transactions, settings, search path, temporary schema, prepared
    // statements and cursors, over the same store and committed catalog. It
    // sees the others' commits at its next statement outside a transaction.
    // One writer at a time (P0): a transaction that writes holds the database
    // from its first write to its end; another session's write waits for it
    // (lock_timeout: 55P03), or fails with 40P01 when that session is of the
    // same thread; it writes on the others' commits, 40001 when their DDL
    // changed the catalog its transaction read. The sessions are used from one
    // thread at a time.
    Database session() const;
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

    // A server's domains and threads (docs/msqld-parallelism-design.md,
    // P3.4, P5): the msql_domains and msql_workers views list them, SELECT
    // msql_set_domains('...') changes the domains. Set once, before the
    // sessions are made; every session's.
    struct DomainRow {
        int domain{};              // its number, from 0
        std::string cores;         // "0-7,16-23"
        int node{};                // its memory node
        int threads{};             // the server's threads on it
        int cache_key{-1};         // its cache's (the read contexts'), -1: none
    };
    // A server's database's part of the cache budget (msql_caches;
    // docs/msqld-cache-budget-design.md).
    struct CacheRow {
        std::string name;
        uint64_t share{};          // bytes of the budget
        uint64_t writer{}, domain{}, reader{};   // the bounds set from it
        uint64_t device_reads{};   // its store's and contexts', at the last division
        uint64_t resident{};       // its caches' bytes, at the last division
    };
    struct WorkerRow {
        int cpu{};                 // the reactor's thread
        int domain{};
        int sessions{};
        double busy{};             // the share of its time it worked, ~100 ms
        int running{};             // statements started and not ended (P5c)
        int queued{};              // statements waiting to start (P5c's cap)
        bool home{};               // the database's thread: the writes run there
        int64_t moves{};           // its sessions' reads sent to another thread (P5d)
    };
    // A server's database as pg_database and pg_stat_activity show it (D5):
    // `db` one of its sessions (its registry of sessions: their activity).
    struct DatabaseRow {
        std::string name;
        uint32_t oid{};
        std::shared_ptr<const Database> db;
    };
    struct ServerHooks {
        std::function<std::vector<DomainRow>()> list;
        std::function<std::vector<WorkerRow>()> workers;
        // The databases' parts of the cache budget (docs/msqld-cache-budget-design.md).
        std::function<std::vector<CacheRow>()> caches;
        // The thread the calling statement runs on (msql_backend_thread()).
        std::function<int()> thread;
        // The domains given ("numa", "l3" or "CORES@NODE; ..."): the ones in
        // force after, described; an error names what is wrong.
        std::function<Expected<std::string>(std::string_view)> set;
        // pg_cancel_backend (false) and pg_terminate_backend (true) of
        // another session (P-R10): false when the server has no session `pid`.
        std::function<bool(int32_t pid, bool terminate)> signal;

        // A server's databases (docs/msqld-databases-design.md, D3, D5).
        // `pid`: the calling session's. None set: the database is the only
        // one (pg_database lists it; CREATE, DROP, ALTER DATABASE: 0A000).
        // Every database the server serves, this one too.
        std::function<std::vector<DatabaseRow>()> databases;
        // CREATE DATABASE: an empty database, or a copy of `templ`'s last commit.
        std::function<Expected<void>(int32_t pid, const std::string& name, const std::string& templ)> create_database;
        // DROP DATABASE: false when there is none of that name; `force`: its
        // sessions ended first (WITH (FORCE)).
        std::function<Expected<bool>(int32_t pid, const std::string& name, bool force)> drop_database;
        // ALTER DATABASE name RENAME TO target.
        std::function<Expected<void>(int32_t pid, const std::string& name, const std::string& target)> rename_database;
    };
    void set_server_hooks(ServerHooks hooks);

    // A server's database (docs/msqld-databases-design.md, D2): the name
    // current_database() and pg_database give (none set: the file's without
    // its extension), every session's; its OID among the server's
    // databases (pg_database.oid; 5, PostgreSQL's postgres's, until one is
    // written), set outside a transaction, written to its store.
    void set_name(std::string name);
    std::string name() const;
    uint32_t database_oid() const;
    Expected<void> set_database_oid(uint32_t oid);

    bool in_transaction() const;


    // P3.2 (docs/msqld-parallelism-design.md): a database in an OLTP store is
    // read by sessions of other threads than the one that opened it (its home:
    // the writer's, the store's). A session made on such a thread
    // (session() called there) reads the last durable commit through the
    // thread's read context, with the catalog that goes with it; a statement
    // there that writes fails (0A000): a server runs it on the home thread.
    // portable(): the session's next statement may run on either thread (it
    // has no transaction open and no temporary schema: no state of a thread).
    bool portable() const;
    // A view of the committed catalog calls nextval or setval (by its text):
    // a server runs a session's reads on the database's thread then
    // (docs/sql-sequences-design.md, W).
    bool views_write_sequences() const;
    // The text calls a user function that may write (docs/sql-functions-design.md, F-L10).
    bool calls_writing_function(std::string_view text) const;
    // The store changed since its file was written (a memory store's commits
    // since its last checkpoint; S-R14: a SELECT nextval commits too).
    bool dirty() const;
    // The calling thread's read contexts: release lets the writer reuse the
    // blocks of heads no session of the thread reads (an idle thread's
    // call); close closes them (before the thread's runtime ends; a thread's
    // end closes them too).
    static void release_thread_reads() noexcept;
    // The session's committed snapshot let go (it is kept between statements
    // while nothing commits): on the thread that read it, by a server that
    // ran this session's statement on another thread than its own (P-R2).
    // Outside a transaction only; none open: nothing.
    void release_view() noexcept;
    // The session's suspended query (docs/session-store-design.md 7.3.3: its
    // rows made by a fiber of this thread as they are taken) settled before
    // the session's statements run on another thread: a cursor's drained (its
    // rows kept for its FETCHes), another statement's stopped (a server with
    // no portal open: nothing reads its rows; its step() then ends) or, with
    // `keep`, drained too (a portal open: read on this thread later).
    void settle_rows(bool keep = false) noexcept;

    // The session's writers become the calling fiber's (W3), as Statement::adopt().
    void adopt() noexcept;
    static void close_thread_reads() noexcept;
    // The calling thread's read context of this database's store closed (a
    // server's database dropped; docs/msqld-databases-design.md).
    void close_thread_reads_of() const noexcept;
    // The last commit copied to a new file (a store of the same kind) at
    // `path` (CREATE DATABASE ... TEMPLATE); on the database's thread,
    // outside a transaction.
    Expected<void> copy_to(const std::string& path);

    // Its caches' bounds, in bytes (docs/msqld-cache-budget-design.md): the
    // store's block cache, each domain's second level of the read contexts,
    // each read context's first level. 0: unchanged.
    struct CacheBounds {
        uint64_t writer{};
        uint64_t domain{};
        uint64_t reader{};
        friend bool operator==(const CacheBounds&, const CacheBounds&) = default;
    };
    // An OLTP store's bounds now (its own process's defaults and
    // environment: MEMORIA_SWMR_CACHE_BOUND, MEMORIA_SQL_DOMAIN_CACHE,
    // MEMORIA_SQL_READER_CACHE).
    static CacheBounds default_cache_bounds() noexcept;
    // Set on the database's thread, outside a statement; false: the store has
    // no caches (a memory store: its image is the database).
    Expected<bool> set_cache_bounds(const CacheBounds& bounds);
    // The blocks its store and read contexts read from the device; none for
    // a memory store. On the database's thread.
    std::optional<uint64_t> device_reads() const;
    // The bytes its caches hold (the store's, its domains', its read
    // contexts' as each last reported); none for a memory store.
    std::optional<uint64_t> cache_resident_bytes() const;

    // PostgreSQL's transaction status: 'I' idle, 'T' in a transaction, 'E' in
    // a failed one (its statements refused until ROLLBACK).
    char transaction_status() const;
    // An error found outside the engine (a statement the caller could not
    // parse) in a transaction: aborts it, as the engine's own errors do
    // (PostgreSQL's 25P02 until ROLLBACK; review Q-R5). Outside one: nothing.
    void fail_transaction();
    // The session's store (docs/session-store-design.md, SS-1): its temporary
    // relations and its file gone, outside a transaction (a server's session's
    // end; close() calls it).
    void drop_session_store();
    // The session's spills (docs/session-store-design.md, SS6): made so far,
    // and alive now (SS-L6: none between statements).
    uint64_t spills_made() const noexcept;
    uint64_t spills_alive() const noexcept;
    // SS6d: the heap tables of the session's results stores alive (a SCROLL
    // cursor's rows, a drained query's past work_mem).
    uint64_t row_tables_alive() const noexcept;
    // SS7 (docs/session-store-design.md 8.3): the calling thread's results
    // store closed, when nothing of it is alive (a server's session's end, on
    // each thread its statements ran on: a store is closed on its thread).
    void close_thread_results() noexcept;
    // The directory of the sessions' stores' files (msqld's --temp-dir; by
    // default TMPDIR, else /tmp), set before the sessions run; the files in
    // `dir` of processes that are gone removed, their number.
    static void set_temp_dir(std::string dir);
    static std::string temp_dir();
    static size_t remove_dead_session_files(const std::string& dir);
    // A server's implicit transaction block of statements run without its
    // transaction lock (a Query's or an extended batch's settings-only statements):
    // SET LOCAL and set_config(..., true) last to its end, as PostgreSQL's
    // implicit block (Q-R27): on while its statements run; its end puts
    // their settings back.
    // `warn`: an extended batch's (PostgreSQL's SET LOCAL there warns, and
    // lasts to the Sync).
    void set_implicit_block(bool on, bool warn = false);
    void end_implicit_block();

    // The session's settings (SET, RESET, SHOW: PostgreSQL's parameters the
    // engine knows). A server gives each connection a session of its own
    // (session(); msqld: docs/msqld-parallelism-design.md, P1).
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
        // Some received and not taken (no lock).
        bool has_notifications() const noexcept;
        // The session ended: it leaves the registry's deliveries (its wake not called again).
        void end_session() const;
        // The text pg_stat_activity shows for the statements run next: the
        // client's (a Query's, an Execute's statement's), not each statement's.
        void set_client_query(std::string text) const;
        // Waiting for the database (a server's lock): pg_stat_activity shows the
        // session active, its query, wait_event Lock; after, the wait ended
        // (not `acquired`: the statement failed, the session idle).
        void set_waiting(bool on, bool acquired = true) const;
        // The session waits for a lock (the database's, the store's writer).
        bool waiting() const;
    };
    Settings settings() const;
    void set_settings(Settings s);
    // SET name = 'value', as the statement (a startup message's parameters).
    Expected<void> set(std::string_view name, std::string_view value);
    // A startup's parameter: set, and the session's value for RESET, SET ...
    // TO DEFAULT and RESET ALL (PostgreSQL's reset value).
    Expected<void> set_startup(std::string_view name, std::string_view value);
    // A read-only parameter's value for every session of the process (msqld's
    // max_connections, X-R7): before the sessions run.
    static void set_server_parameter(std::string_view name, std::string value);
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
    friend struct DatabaseAccess;
    explicit Database(std::shared_ptr<Engine> e): e_(std::move(e)) {}
    std::shared_ptr<Engine> e_;
};

}
