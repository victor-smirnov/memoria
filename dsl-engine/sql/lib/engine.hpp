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
#include "ts_objects.hpp"

#include <array>
#include <atomic>
#include <mutex>
#include <memoria/sql/ast.hpp>
#include <memoria/sql/acl.hpp>
#include <memoria/sql/collation.hpp>
#include <memoria/sql/record.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/timezone.hpp>
#include <memoria/sql/value.hpp>

#include <memoria/core/error.hpp>
#include <memoria/store/device/domain_cache.hpp>

#include <deque>
#include <functional>
#include <set>
#include <map>
#include <chrono>
#include <optional>
#include <memory>
#include <span>
#include <format>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memoria { class UUID; }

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
// G3 (docs/sql-pg-gaps-design.md): a name that is no built-in type is the
// scope's (the catalog's user types; null: none).
struct UserType;
struct TypeScope {
    // `schema` empty: by the search path.
    virtual std::optional<SqlType> user_type(std::string_view schema, std::string_view name) const = 0;
    // G3b: the user type's definition (a domain's), null when none.
    virtual std::shared_ptr<const UserType> user_type_def(std::string_view schema, std::string_view name) const = 0;
    virtual std::shared_ptr<const UserType> user_type_by_rid(uint64_t rid) const = 0;
    // G15: a user collation's id (CREATE COLLATION's), none when there is none.
    virtual std::optional<uint16_t> user_collation(std::string_view, std::string_view) const { return std::nullopt; }
protected:
    ~TypeScope() = default;
};
Expected<SqlType> type_named(const ast::TypeName& t, const TypeScope* scope = nullptr);
// G15: a collation by its name ("schema.name" qualified; pg_catalog's the
// built-ins, a user one's by the scope); 42704 when there is none.
Expected<uint16_t> collation_named(std::string_view name, const TypeScope* scope = nullptr);
// G15: a user collation (CREATE COLLATION's): its registry id, its canonical SQL.
// E1 (docs/sql-fts-extensions-design.md): the extensions the engine has
// built in (no loadable modules): PostgreSQL's control files' facts.
struct BuiltinExtension {
    std::string_view name;
    std::string_view default_version;
    std::span<const std::string_view> versions;   // installable, oldest first
    std::string_view comment;
    bool relocatable;
    bool trusted;
    bool superuser;
};
std::span<const BuiltinExtension> builtin_extensions();
const BuiltinExtension* builtin_extension(std::string_view name);
// plpgsql's pg_extension row (initdb's; always there).
inline constexpr uint32_t PlpgsqlExtOid = 13584;

// E1: a built-in extension turned on (CREATE EXTENSION): its name, the schema
// and version it was given (shown in pg_extension; its objects are the
// engine's), the object's RID.
struct Extension {
    std::string name;
    uint64_t schema{};
    std::string version;
    uint64_t oid{};
};

struct UserCollation {
    std::string name;
    uint64_t schema{};
    uint64_t oid{};        // the object's RID
    uint16_t id{};         // the registry's (SqlType::coll)
    std::string sql;       // its CREATE COLLATION, canonical (collation_sql)
};
// The description a canonical CREATE COLLATION gives (not checked: the
// catalog's).
CollationDesc collation_of_stmt(const ast::Stmt& s);
// G3b: the domain a type's name names (not an array's), or null.
std::shared_ptr<const UserType> domain_named(const ast::TypeName& t, const TypeScope* scope);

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

// Database::set_no_sync: the process's setting (storage.cpp).
void set_store_no_sync(bool on, bool points) noexcept;
bool store_no_sync() noexcept;
bool store_no_sync_points() noexcept;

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
    bool ctype_utf8_{};   // L1: the thread's default ctype
    bool public_visible_{true};   // docs/sql-pg-dump-design.md: public_on_search_path
    bool locked_;
    bool foreign_{};   // H-R13: another fiber's statement owns the thread's state: nothing set aside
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
// G5 (F59): the CONTEXT with an inlined SQL function's provisional lines
// (\x03 first: kept until the call's arguments are known to be constants;
// sql_context drops them), and the error with another CONTEXT.
std::string sql_context_raw(const Error& e);
Error with_context_replaced(Error&& e, std::string_view context);
// F14: the error with its object's fields (ErrorObject's). A domain's: its
// schema and name from its shown name (qualified outside public).
Unexpected about(Unexpected&& e, const ErrorObject& o);
ErrorObject domain_object(std::string_view shown, std::string_view constraint = {});
// A nested statement's error placed in its text (`shift` bytes before the
// position's start): the text as its internal query, the position as its
// internal position, no position of the outer statement. None placed: as it is.
Error with_query(Error&& e, std::string_view query, int shift = 0);
// An error PostgreSQL reports with no position (a function's, run while the
// plan is made: a cast of a constant): with_position adds none to it.
Error unplaced(Error&& e);
// G2: e with no position, whatever it had (an error of another statement's text).
Error placeless(Error&& e);

// ---- the catalog

struct Column {
    std::string name;
    SqlType type;
    bool not_null{};
    // H-R2: its NOT NULL constraint's name, PostgreSQL's chosen when the
    // column became NOT NULL (its table's name then: a renamed table's keep
    // theirs); given by name_not_nulls at each step of the table's replay.
    std::string nn_name;
    bool nn_merged{};   // P1c2b: a partition's NOT NULL merged into its parent's at ATTACH (its name kept, conislocal false)
    ast::ExprP default_;
    // PostgreSQL's attnum: given when the column is made, kept when columns
    // before it are dropped (Q-R19: the later columns moved down, a client
    // caching columns by (table, attnum) wrote to another column). 0: its
    // position + 1 (a table not numbered: number_columns()).
    int16_t attnum{};
    // SQ3: an identity column, GENERATED ALWAYS ('a') | BY DEFAULT ('d'); its
    // default (nextval of its sequence) is internal, never shown.
    char identity{};
    // G3b: its domain (the type object's RID; 0: none): `type` is the domain's
    // base type, its constraints checked with the table's. `domain_default`:
    // default_ is the domain's (not shown as the column's).
    uint64_t domain{};
    bool domain_default{};
    // H-R3: an array of a domain (`pos[]`): the domain's RID, its elements
    // checked (`type` the base type's array; `domain` 0).
    uint64_t domain_elem{};
    // G4: GENERATED ALWAYS AS (expr): its value computed from the row's others
    // at each write ('s' STORED, 'v' VIRTUAL: stored here too, shown as written).
    ast::ExprP generated;
    char gen_kind{};
    // H-R4: when its expression's dependencies were recorded (pg_depend's
    // order, ATPrepAlterColumnType's first): the CREATE's in column order,
    // then ADD COLUMN, SET EXPRESSION, its own ALTER TYPE. A load's replay
    // gives the same numbers.
    uint32_t gen_seq{};
};

struct UniqueKey {
    std::string name;        // the constraint's or the index's name
    std::vector<int> cols;
    uint64_t ctr{};          // its index's container; 0: none (a key of several columns, C10);
                             // the table's own when the table is clustered by it (T1, T-f)
    bool primary{};          // the PRIMARY KEY
    bool index{};            // a unique index's (CREATE UNIQUE INDEX), not a constraint's
    // P1c2b (docs/sql-fts-extensions-design.md): a partition's key attached
    // to its parent's key `parent` (its name; empty: none); made for its
    // parent's (connoinherit false); a partitioned table's key not attached
    // in each partition (indisvalid false).
    std::string parent;
    bool made_inh{};
    bool invalid{};
    // PB4 (docs/sql-pgboss-design.md): its INCLUDE columns, kept with the key's
    // index in PostgreSQL's (indnatts), not in its uniqueness; the engine's
    // container holds the key alone.
    std::vector<int> include;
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
    // P1c4a (docs/sql-fts-extensions-design.md): a partition's clone of its
    // parent table's foreign key: that one's name (conparentid; empty: its own).
    std::string parent_fk;
    // P1c4b: a key referencing a partitioned table: its constraint for each
    // partition of it (the partition's RID, the constraint's name), depth
    // first in partition-bound order; none for a clone (P1c4a).
    std::vector<std::pair<uint64_t, std::string>> ref_parts;
};

// F5 (docs/sql-functions-design.md 7): a trigger, an object of its own
// (kind "trigger", named "<table's RID>:<name>").
struct Function;
struct TriggerWhen {
    std::shared_ptr<const Function> fn;
};
// FTS2: the built-in trigger function of the name (Trigger::builtin), 0: none.
inline uint8_t builtin_trigger_function(std::string_view schema, std::string_view name) noexcept
{
    if (!schema.empty() && schema != "pg_catalog") return 0;
    if (name == "tsvector_update_trigger") return 1;
    if (name == "tsvector_update_trigger_column") return 2;
    return 0;
}

struct Trigger {
    std::string name;
    uint64_t oid{};                    // its object in the catalog
    uint64_t fn{};                     // its function's RID (0: a built-in's, `builtin`)
    // FTS2: PostgreSQL's built-in trigger functions: 1 tsvector_update_trigger,
    // 2 tsvector_update_trigger_column (no function object; named by CREATE's text).
    uint8_t builtin{};
    char timing{'b'};                  // 'b' BEFORE, 'a' AFTER
    uint8_t events{};                  // ast::TrigInsert | TrigDelete | TrigUpdate | TrigTruncate
    bool row{};                        // FOR EACH ROW
    std::vector<int16_t> update_cols;  // UPDATE OF's columns by attnum
    std::string when;                  // WHEN's condition as written; empty: none
    std::vector<std::string> args;     // the function's arguments (TG_ARGV)
    char enabled{'O'};                 // pg_trigger's tgenabled: 'O', 'D', 'A', 'R'
    // P1c3: a partition's clone of its parent's row trigger: the parent's
    // trigger's name (tgparentid; empty: none).
    std::string parent;
    // WHEN's condition compiled (a PL/pgSQL expression over NEW and OLD), made
    // at its first firing; shared by the catalog's copies.
    std::shared_ptr<TriggerWhen> when_fn = std::make_shared<TriggerWhen>();
    // Fires in the session: 'O' and 'A' at session_replication_role origin
    // and local, 'R' and 'A' at replica.
    bool fires(bool replica) const noexcept { return enabled == 'A' || enabled == (replica ? 'R' : 'O'); }
};

// G16 (docs/sql-pg-gaps-design.md): a row security policy (pg_policy's row).
struct Policy {
    std::string name;
    uint64_t oid{};                    // its object in the catalog
    char cmd{'*'};                     // polcmd: '*' ALL, 'r' SELECT, 'a' INSERT, 'w' UPDATE, 'd' DELETE
    bool permissive{true};
    std::vector<uint64_t> roles;       // the roles' RIDs; 0 PUBLIC
    std::string using_, check;         // USING's, WITH CHECK's expressions as written; empty: none
    std::vector<uint64_t> refs;        // the relations its expressions read (but its table): it depends on them
    ast::ExprP using_expr, check_expr; // parsed
    bool applies_to(char c) const noexcept { return cmd == '*' || cmd == c; }
};

struct Table {
    std::string name;
    uint64_t schema{};                 // its schema's OID
    std::vector<Column> cols;
    std::vector<UniqueKey> uniques;   // the primary key first
    struct Check {
        std::string name;
        ast::ExprP expr;              // over the table's row, bound per statement
        bool validated{true};         // G2: ADD ... NOT VALID's false until VALIDATE CONSTRAINT
        // P1e: a partition's: its parent's (coninhcount 1), its own too
        // (conislocal: a CHECK of its SQL, merged or not).
        bool local{true};
        int16_t inherited{};
    };
    std::vector<Check> checks;        // CHECK constraints (docs 6.6)
    std::vector<ForeignKey> fkeys;     // FK1: its foreign keys (objects of their own)
    std::vector<Trigger> triggers;     // F5: its triggers, by name
    std::vector<Policy> policies;      // G16: its row security policies, by name
    bool rls{}, rls_force{};           // G16: relrowsecurity, relforcerowsecurity (its SQL's ALTERs)
    // H-R7: its storage parameters as written (pg_class.reloptions; CREATE
    // TABLE's WITH, its SQL's ALTER TABLE SET / RESET).
    std::vector<std::pair<std::string, std::string>> reloptions;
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
    // G11 (docs/sql-pg-gaps-design.md): a materialized view's query, its
    // relations qualified (empty: a table), parsed; populated (relispopulated).
    std::string mv_sql;
    ast::QueryP mv_query;
    bool populated{true};

    bool matview() const noexcept { return !mv_sql.empty(); }
    bool unlogged{};                   // H-R8: CREATE UNLOGGED TABLE (pg_class.relpersistence 'u'; its SQL's)
    // P1b (docs/sql-fts-extensions-design.md): PARTITION BY's key (its SQL's).
    // P1e: a partitioned table (the root or a partition with PARTITION BY) has
    // no containers: its rows are its leaves'; a row of it is read and
    // written by a RID tagged with its leaf (part_rid).
    std::shared_ptr<const ast::PartSpecDef> part_spec;
    // P1e: a partition: its parent's RID, its bound, its SQL (CREATE TABLE ...
    // PARTITION OF, its own column options and CHECKs). Its columns are the
    // root's, its CHECKs its parent's and its own, its unique keys its
    // parent's (its own containers).
    uint64_t part_parent{};
    std::shared_ptr<const ast::PartBoundDef> part_bound;
    std::shared_ptr<const ast::Stmt> part_stmt;
    // E4: a partition of its own column order (an attached table's): its
    // columns' attnums (its root's: a column's identity in the tree) in its
    // order; empty: its parent's order (apply_col_order).
    std::vector<int16_t> col_order;
    bool partition() const noexcept { return part_parent != 0; }
    bool partitioned() const noexcept { return bool(part_spec); }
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
    std::vector<int> include;   // PB4: its INCLUDE columns (not in its container)
    bool unique{};
    std::string sql;
    uint64_t ctr{};          // Set<Varchar> of the columns' values and the RID as ordered bytes (T3); 0: none
    uint64_t oid{};          // its object in the catalog (T7)
    // GIN (docs/sql-gin-design.md, G2): one column; the container's keys an entry's
    // (a T3 string) and the RID's.
    bool gin{};
    std::string opclass;     // gin's: jsonb_ops, jsonb_path_ops, array_ops, gin_trgm_ops, tsvector_ops, ...
    // USING gist: built as GIN (gist_trgm_ops, tsvector_ops, tsquery_ops; R2,
    // FTS4 of docs/sql-fts-extensions-design.md), shown as gist.
    bool gist{};
    std::vector<std::pair<std::string, std::string>> opclass_params;   // (siglen = n), as written
    // pg_get_indexdef's key suffix of a GIN-built index: its operator class
    // unless the type's default, its parameters.
    std::string gin_key_suffix() const;
    // H-R7: a btree key's operator class as written (text_pattern_ops, ...;
    // empty: the default), by key; none: all defaults.
    std::vector<std::string> opclasses;
    // G10 (docs/sql-pg-gaps-design.md): its keys' expressions, parallel to
    // `cols` (an expression's column -1; none: no expression), its keys'
    // options (indoption: 1 DESC, 2 NULLS FIRST), its predicate (a partial
    // index), its storage parameters (name, value).
    std::vector<ast::ExprP> exprs;
    std::vector<int16_t> options;
    ast::ExprP where;
    std::vector<std::pair<std::string, std::string>> reloptions;
    // H-R7: NULLS NOT DISTINCT: a key with NULLs a value like another (a
    // derived index's check, unique_check's).
    bool nulls_not_distinct{};
    // P1c2a (docs/sql-fts-extensions-design.md): the index it is a partition
    // of (its object's RID; 0: none), and indisvalid (false: an index ON ONLY
    // a partitioned table whose partitions' indexes are not all attached).
    uint64_t parent{};
    bool valid = true;
    // Its keys are computed (an expression, a predicate): index_keys'.
    bool derived() const noexcept
    {
        if (where || nulls_not_distinct) return true;
        for (const auto& e: exprs) {
            if (e) return true;
        }
        return false;
    }
};

// G10: an object's comments: (kind, key): text (Storage::set_comment).
using ObjectComments = std::map<std::pair<char, std::string>, std::string>;

class Storage;
class TextPool;
// G10: a derived index's key of a row of its table (database.cpp): false when
// the row has no entry (its predicate not true).
Expected<bool> index_keys(Storage& st, const Table& t, const Index& ix, const Row& row, Row& vals, TextPool& pool);
// FTS4: a derived index's first key expression's key (set_key's, bound over
// the table's columns: $i its i-th) and type.
Expected<std::pair<std::string, SqlType>> index_key_expr(Storage& st, const Table& t, const Index& ix);
// G10: an index's keys as SQL ("lower(s), b"), its columns by name.
std::string index_key_names(const Index& ix, const Table& t);
// G10: CREATE INDEX's text of an index, as the catalog keeps it.
std::string index_sql(const Index& ix, const Table& t, std::string_view schema);
// G10: an expression's text as pg_get_expr's (catalog_relations.cpp).
std::string expr_sql_text(const ast::Expr& e);

// A table's GIN index, as the planner and the writes see it.
struct GinIndex {
    uint64_t ctr{};
    int col{};
    uint8_t opclass{};       // GinOpclass
    std::string name;
    // FTS4: an index on an expression (col -1): its catalog object (the value
    // computed, index_keys'), the expression's key bound over the table's
    // columns (set_key's, a column $i its i-th).
    const Index* ix{};
    std::string expr_key;
};

// Columns that can have an index container: any (T3: every type has ordered bytes).
bool indexable(const Table& t, const std::vector<int>& cols);

// A user type (docs/sql-pg-gaps-design.md, G3): the catalog's object of kind
// "type", its SQL its CREATE TYPE and the ALTER TYPEs since (replayed at a load).
struct UserType {
    std::string name;
    uint64_t schema{};               // its schema's OID
    uint64_t oid{};                  // the object's RID
    std::string sql;
    char kind{'e'};                  // 'e' an enum, 'd' a domain, 'c' a composite, 'r' a range (G14)
    std::string shown;               // as format_type shows it (qualified outside public; made with `mod`)
    // An enum's labels: order keys and labels, in their order.
    std::vector<std::pair<int64_t, std::string>> labels;
    // H-R3: in memory only. An enum made by this transaction (`fresh`): its new
    // labels usable at once; else the labels it added (`pending`) are not
    // until the commit (pending_enums_committed clears both).
    bool fresh{};
    std::set<std::string> pending;
    // Its SqlType's (an enum's description: memoria/sql/enum.hpp), made when
    // the catalog has its OIDs (Storage::create_type, the load).
    int32_t mod{-1};
    // A domain's (G3b): its base type (a domain's base: that domain's base,
    // `parent` that domain's RID), NOT NULL, default, checks over VALUE.
    SqlType base;
    ast::TypeName base_name;         // as written (a domain's: that domain's name)
    uint64_t parent{};
    bool not_null{};
    ast::ExprP default_;
    struct Check {
        std::string name;
        ast::ExprP expr;
        bool validated{true};
    };
    std::vector<Check> checks;
    // A composite's (G3c): its attributes (their types resolved), a domain's
    // RID where one is a domain's; `mod` its record shape (named by it).
    std::vector<RecordField> attrs;
    std::vector<uint64_t> attr_domains;
    // A range's (G14): its subtype in `base`; its multirange's name, that
    // name's schema as written (empty: the range's) and its OID.
    std::string mr_name;
    std::string mr_schema_name;
    uint64_t mr_schema{};

    SqlType type() const noexcept
    {
        if (kind == 'd') return base;
        if (kind == 'r') return SqlType{TypeId::range, mod};
        return SqlType{kind == 'c' ? TypeId::record : TypeId::enum_, mod};
    }
    // The type a name of it names: a range's multirange by that name.
    SqlType type_named(std::string_view n) const noexcept
    {
        if (kind == 'r' && n == mr_name && n != name) return SqlType{TypeId::multirange, mod};
        return type();
    }
};
// G3: a type's definition from its CREATE TYPE and an ALTER TYPE applied to it
// (when it runs, when the catalog is read). The SQL appended to u.sql.
struct TypeScope;
Expected<std::shared_ptr<UserType>> user_type_of(const ast::Stmt& create, const TypeScope* scope);
// `scope`: the types an ADD / ALTER ATTRIBUTE names (H-R3); `skipped`: DROP
// ATTRIBUTE IF EXISTS's missing names.
Expected<void> apply_alter_type(UserType& u, const ast::Stmt& s, const TypeScope* scope = nullptr,
                                std::vector<std::string>* skipped = nullptr);

// G7b2: a privilege a statement needs: of a relation ('r' a table or view,
// 's' a sequence), a function ('f'), a schema ('n'), the database ('d');
// `privs` all of them, as the current user or (`as`) a view's owner. A
// relation's SELECT: of the columns read (`read`, by their index; none read:
// any column's), INSERT's and UPDATE's of the columns written (attnums).
struct PermNeed {
    uint64_t rid{};
    char kind{'r'};
    std::string what;
    std::string name;
    uint32_t privs{};
    std::shared_ptr<std::vector<uint8_t>> read;
    std::shared_ptr<const Table> table;
    std::vector<int16_t> inserted;
    std::vector<int16_t> updated;
    std::optional<uint64_t> as;
    uint32_t pos{};   // a schema's USAGE: the name's position (its error's)
};

// G7b: ALTER DEFAULT PRIVILEGES' entry (pg_default_acl's row): the privileges
// the objects of a kind ('r' tables, 'S' sequences, 'f' functions, 'T' types,
// 'n' schemas) a role makes (in a schema; 0 any) get.
struct DefaultAcl {
    uint64_t role{};
    uint64_t schema{};
    char kind{};
    uint32_t pg_oid{};
    std::vector<AclItem> items;
};

// A role (docs/sql-pg-gaps-design.md, G7): the catalog's object of kind
// "role"; pg_authid's attributes, its members (pg_auth_members' rows of it).
struct Role {
    std::string name;
    uint64_t oid{};                  // its object's RID
    bool super{}, inherit{true}, createrole{}, createdb{}, login{}, replication{}, bypassrls{};
    int32_t connlimit{-1};
    std::optional<int64_t> valid_until;    // timestamptz
    std::optional<std::string> password;   // a SCRAM-SHA-256 verifier
    std::vector<std::string> config;       // ALTER ROLE ... SET's "name=value"
    struct Member {
        uint64_t member{};           // a role's RID (0: the bootstrap superuser)
        uint64_t grantor{};
        bool admin{}, inherit{true}, set{true};
        uint32_t pg_oid{};           // pg_auth_members' oid
    };
    std::vector<Member> members;
};
using RoleP = std::shared_ptr<const Role>;

// CL5 (docs/msqld-cluster-design.md, C1): a database's attributes, the
// catalog's object of kind "dbattr" named by the database's OID (a cluster's
// system database's; without a cluster the database's own catalog's):
// pg_database's owner, ACL and limits, pg_db_role_setting's settings. None
// stored: the defaults. OID 0: the settings of every database (ALTER ROLE
// ALL SET, ALTER ROLE r SET's are the role's own: Role::config).
struct DbAttrs {
    uint32_t datoid{};
    uint64_t owner{};                     // a role's RID (0 the bootstrap superuser)
    std::shared_ptr<const Acl> acl;       // none: acl_default('d', owner)
    int32_t connlimit{-1};
    bool allowconn{true}, istemplate{};
    std::vector<std::string> config;      // ALTER DATABASE SET's "name=value"
    std::map<uint64_t, std::vector<std::string>> role_config;   // ALTER ROLE r IN DATABASE SET's, by r's RID
    uint64_t rid{};                       // its object's (0: none stored)
    bool is_default() const noexcept
    {
        return !owner && !acl && connlimit == -1 && allowconn && !istemplate && config.empty() && role_config.empty();
    }
};
using DbAttrsP = std::shared_ptr<const DbAttrs>;

// CL5: a database as an object of owner_of, acl_of, set_owner, set_acl
// (GRANT ON DATABASE, DROP OWNED, REASSIGN OWNED): its OID in a range no
// object's RID reaches (below TempBase).
inline constexpr uint64_t DbRidBase = uint64_t(1) << 47;

// CL7 (docs/msqld-cluster-design.md, C6): PostgreSQL 17's predefined roles,
// every catalog's (the cluster's; the embedded engine's own), NOLOGIN, at
// PostgreSQL's OIDs; their RIDs in a range no object's RID reaches (below
// DbRidBase). Only their members are stored (an object of kind
// "predefrole" when there are any).
inline constexpr uint64_t PredefRidBase = uint64_t(1) << 46;
constexpr uint64_t predef_rid(uint32_t pg_oid) noexcept { return PredefRidBase | pg_oid; }
constexpr bool is_predef_rid(uint64_t rid) noexcept { return (rid >> 32) == (PredefRidBase >> 32); }
struct PredefinedRole {
    std::string_view name;
    uint32_t oid;
};
inline constexpr PredefinedRole PredefinedRoles[] = {
    {"pg_database_owner", 6171},       {"pg_read_all_data", 6181},        {"pg_write_all_data", 6182},
    {"pg_monitor", 3373},              {"pg_read_all_settings", 3374},    {"pg_read_all_stats", 3375},
    {"pg_stat_scan_tables", 3377},     {"pg_read_server_files", 4569},    {"pg_write_server_files", 4570},
    {"pg_execute_server_program", 4571}, {"pg_signal_backend", 4200},     {"pg_checkpoint", 4544},
    {"pg_maintain", 6337},             {"pg_use_reserved_connections", 4550}, {"pg_create_subscription", 6304},
    // PostgreSQL 18's (H-R15): no autovacuum workers here, no effect.
    {"pg_signal_autovacuum_worker", 6392},
};
inline constexpr uint64_t PgDatabaseOwner = predef_rid(6171), PgReadAllData = predef_rid(6181), PgWriteAllData = predef_rid(6182),
    PgMonitor = predef_rid(3373), PgReadAllSettings = predef_rid(3374), PgReadAllStats = predef_rid(3375),
    PgStatScanTables = predef_rid(3377), PgReadServerFiles = predef_rid(4569), PgWriteServerFiles = predef_rid(4570),
    PgExecuteServerProgram = predef_rid(4571), PgSignalBackend = predef_rid(4200), PgCheckpoint = predef_rid(4544),
    PgMaintain = predef_rid(6337);
// The predefined role of the name (none: nullptr).
const PredefinedRole* predefined_role(std::string_view name) noexcept;
const PredefinedRole* predefined_role_of_oid(uint32_t oid) noexcept;
// aclexplode(aclitem[]) (CL7): its columns; an array's rows (a privilege a
// row, the items in order, the privileges in their bits' order).
std::vector<RecordField> aclexplode_columns();
Expected<std::vector<std::vector<Value>>> aclexplode_rows(const Value& acl, Ctx& ctx);
// pg_options_to_table(text[]) (PB5): its columns; "name=value" items split at
// the first '=' (none: the value NULL), a NULL item skipped.
std::vector<RecordField> options_table_columns();
std::vector<std::vector<Value>> options_table_rows(const Value& opts, TextPool& pool);
constexpr uint64_t db_rid(uint32_t datoid) noexcept { return DbRidBase | datoid; }
constexpr bool is_db_rid(uint64_t rid) noexcept { return (rid >> 32) == (DbRidBase >> 32); }

struct View {
    std::string name;
    uint64_t schema{};               // its schema's OID
    std::vector<std::string> cols;
    ast::QueryP query;
    std::string sql;                 // its relations qualified by their schemas (T-c3)
    uint64_t oid{};                  // its object in the catalog (T7)
    std::vector<Trigger> triggers;   // F5: INSTEAD OF and statement triggers, by name
    // H-R5: its options (WITH, ALTER VIEW SET): security_barrier,
    // security_invoker, as written (pg_class.reloptions); its SQL's.
    std::vector<std::pair<std::string, std::string>> options;
    // security_invoker: its relations read with the reader's privileges
    // (and policies), not its owner's.
    bool security_invoker() const
    {
        for (const auto& [n, v]: options) {
            if (n != "security_invoker") continue;
            std::string w = v;
            for (auto& c: w) c = char(std::tolower(uint8_t(c)));
            return w == "true" || w == "on" || w == "yes" || w == "1" || w == "t" || w == "y";
        }
        return false;
    }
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

enum class Fn: uint16_t {
    add, sub, mul, div, mod, pow, neg, concat,
    eq, ne, lt, le, gt, ge,
    and_, or_, not_,
    abs, length, lower, upper, substr, coalesce, nullif, round, trunc, sign, greatest, least,
    replace, position, ltrim, rtrim, btrim, char_length, regex, regex_i, ceil, floor, sqrt, power, exp, ln, mod_fn,
    // Q6 (6.5, R6)
    concat_fn, concat_ws, format_fn, quote_literal, quote_nullable, split_part, left, right, repeat, reverse, starts_with, lpad, rpad, initcap, casefold, convert_enc, normalize_fn,
    md5, hashtext, hashtextextended, sha256, sha224, sha384, sha512, translate, to_hex, div_int, log, log_base, pi, chr, ascii, cbrt, degrees, radians, gcd, lcm,
    // J0 (docs/sql-numeric-design.md): numeric's own
    scale, min_scale, trim_scale, factorial, width_bucket,
    // R5 (6.5): dates, times, intervals, bytes
    date_pli, date_mii, date_mi, ts_pl_iv, ts_mi_iv, ts_mi, date_pl_time, time_pl_iv, time_mi_iv, time_mi,
    iv_pl, iv_mi, iv_mul, iv_div, iv_neg, extract, date_part, date_trunc, now_fn, stmt_now, make_date, make_time,
    make_timestamp, to_timestamp, to_timestamp_fmt, to_date_fmt, to_char_fn, age, xid_age, justify_days, justify_hours, justify_interval, make_interval, date_bin,
    // G9: timezone(zone, x) (AT TIME ZONE): args[0] the zone (text or interval),
    // args[1] a timestamp (a timestamptz made) or a timestamptz (a timestamp);
    // one argument (AT LOCAL): the session's zone.
    timezone_fn,
    isfinite_fn,   // G9: a date, timestamp, timestamptz or interval finite
    description_fn,   // G10: obj_description, col_description, shobj_description (args[0]: which)
    bytea_concat, octet_length, encode, decode, get_byte, bytea_substr,
    name_byte,   // name[i]: the "char" of byte i (0-based) of NAMEDATALEN's 64, else NULL
    // T-d: a relation's bytes in the store (args: its name, the part: RelPart)
    relation_size,
    database_size,
    // docs/sql-pg-compat-design.md, P1: arrays
    array_ctor, subscript, array_slice, array_cat, array_append, array_prepend, array_contains, array_overlap,
    array_length, cardinality, array_lower, array_upper, array_ndims, array_position, array_to_string,
    string_to_array,
    // G12: by dimension
    array_dims, array_positions, array_remove, array_replace, array_fill, trim_array, array_reverse,
    array_sort, array_shuffle, array_sample, width_bucket_array,   // G12
    array_set, array_set_slice,   // an assignment's (args: base, value, indexes or (lo, hi) pairs)
    // P4: integers' bitwise operators
    bit_and, bit_or, bit_xor, bit_shl, bit_shr, bit_not,
    // P4: the session's facts (args: SessionFact, then the call's), settings
    session_fact, current_setting, set_config,
    pg_has_role,   // G7: (user | '' the current user's, role, privilege); names or OIDs
    has_privilege, // G7b: (what as int, user | NULL the current, object, [column,] privileges)
    acl_default_fn, makeaclitem, aclcontains,   // G7b
    // P4: a value to a reg type (the result's), its name or OID looked up
    reg_in, to_reg, quote_ident,
    record_set,   // G3c: args[0] a record (NULL: of NULLs), args[1] the field's index, args[2] its new value
    domain_check, // G3b: args[0] the value (the base type's), args[1..] the domain's checks over a row of it
                  // (items: their names' constants), flag: NOT NULL, name: the domain's
    enum_range,   // G3a: enum_range(a, b): the labels from a to b (NULL: open), the type's (args[0]'s mod)
    // P4: the catalog's functions
    format_type, pg_get_indexdef, table_is_visible, type_is_visible, relation_is_updatable, column_is_updatable, trig, partition_info, pg_get_constraintdef, pg_get_triggerdef, function_result,
    get_userbyid, get_viewdef, encoding_to_char, function_args, size_pretty, object_visible,
    // P2: ROW(args...) (its shape the type's mod); args[0]'s field args[1] (an int4 constant)
    record_ctor, record_field,
    // J2: json's and jsonb's operators and functions, args[0] the JsonFn (an int4 constant)
    json_fn,
    // FTS1: tsvector's and tsquery's functions and operators, args[0] the
    // signature's index (an int4 constant, lib/pg_tsearch.hpp); strict
    ts_fn,
    // PostgreSQL's pg_input_is_valid, pg_input_error_info: args[1]'s type the type
    input_is_valid, input_error_info,
    // PB3: bit strings' functions (args[0] the varbit::Op; lib/pg_varbit.hpp); strict
    bit_fn,
    // PB1: args[0] made without an error of its data (22xxx): jsonb_populate_record_valid's
    valid_or_false,
    // V6: GROUPING(args) as bound (regroup replaces it); grouping_bits(gid, i...):
    // the bits of gid's group indexes i, the first the highest
    grouping, grouping_bits,
    // pg_is_other_temp_schema(oid): another session's temporary schema
    is_other_temp_schema,
    // pg_notify(channel, payload); pg_listening_channels()'s array (unnested)
    notify, listening_channels,
    backend_pid,   // pg_backend_pid()
    export_snapshot,   // X2: pg_export_snapshot()
    trigger_depth, // pg_trigger_depth() (F5)
    sleep,         // pg_sleep(float8) (P-R10)
    cancel_backend, terminate_backend,   // pg_cancel_backend(pid), pg_terminate_backend(pid[, timeout]) (P-R10)
    reload_conf,   // pg_reload_conf() (CL6)
    // Sequences (docs/sql-sequences-design.md, SQ1): args[0] the sequence's
    // OID; setval's value and is_called after.
    nextval, currval, lastval, setval, seq_last_value, serial_sequence,
    set_domains,   // msql_set_domains(text) (P3.4)
    // Branches (docs/sql-branches-design.md, BR2): memoria_branch(name[, at]),
    // memoria_branch_delete(name), memoria_checkout(name), memoria_active_branch().
    branch_create, branch_delete, branch_checkout, active_branch,
    // BR3: memoria_branch_reset(name, at), memoria_snapshot().
    branch_reset, current_point,
    backend_thread,   // msql_backend_thread(): the server's thread running the statement (P5d)
    // PostgreSQL's regexp.c (docs/sql-regex-design.md, R2): evaluated by pg_regex.cpp
    regexp_match, regexp_replace, regexp_split, regexp_split_table, regexp_like, regexp_count, regexp_instr, regexp_substr,
    // R1 (docs/sql-fts-extensions-design.md): pg_trgm's functions and its operators' (pg_trgm.cpp).
    trgm_similarity, trgm_word_similarity, trgm_strict_word_similarity, trgm_similarity_dist, trgm_similarity_op,
    trgm_word_similarity_op, trgm_word_similarity_commutator_op, trgm_word_similarity_dist_op,
    trgm_word_similarity_dist_commutator_op, trgm_strict_word_similarity_op, trgm_strict_word_similarity_commutator_op,
    trgm_strict_word_similarity_dist_op, trgm_strict_word_similarity_dist_commutator_op, trgm_show_limit, trgm_set_limit,
    trgm_show,
    regex_substring,     // substring(text, text): textregexsubstr (R3)
    similar_to_escape,   // similar_to_escape(pattern[, escape]): SIMILAR TO's ARE
    similar_escape,      // similar_escape(pattern, escape): the old one, NULL escape the default
    user,                // a user-defined function (docs/sql-functions-design.md): BExpr::ufn
    functiondef,         // pg_get_functiondef(oid)
    function_sqlbody,    // pg_get_function_sqlbody(oid): an SQL-standard body's text, else NULL
    random,              // random(): [0, 1), volatile
    advisory,            // G13: pg_advisory_* (flags: AdvExcl, AdvXact, AdvTry, AdvUnlock, AdvAll; key), volatile
    uuid_random,         // gen_random_uuid(), uuidv4(): volatile (G5)
    uuidv7,              // uuidv7([shift interval]): volatile
    uuid_version,        // uuid_extract_version(uuid)
    uuid_time,           // uuid_extract_timestamp(uuid)
    // G14: args[0] the RangeFn (an int4 constant), then a range's or multirange's
    // arguments; range_ctor (lower, upper[, flags]) and multirange_ctor (ranges...)
    // of the result's type (its mod), not strict.
    range_fn, range_ctor, multirange_ctor,
};

// G14: Fn::range_fn's operations; range_pred + RangePred a predicate's.
enum class RangeFn: int32_t {
    lower, upper, isempty, lower_inc, upper_inc, lower_inf, upper_inf,
    merge,           // range_merge(r, r), range_merge(mr)
    union_, intersect, minus,
    to_multirange,   // multirange(r), the cast
    to_array,        // a multirange's ranges as an array (unnest(multirange)'s)
    minus_multi,     // range_minus_multi's ranges, multirange_minus_multi's multiranges, as an array
    cmp,             // range_cmp, multirange_cmp
    from_array,      // a multirange's constructor of VARIADIC ranges (an array)
    range_pred = 64,
};

// Fn::session_fact's first argument.
// G16: rls_applies(table RID, as) — the table's policies apply to the user
// (as: a view owner's RID, -1 none); rls_member(as, role RIDs...) — the user is
// a member of one (PUBLIC 0 is not asked).
enum class SessionFact: uint8_t { user, database, schema, schemas, version, session_user, rls_applies, rls_member, rls_active };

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
        uint64_t domain{};             // G3b: a domain's RID (`type` its base's)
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
    uint64_t ret_domain{};             // G3b: RETURNS a domain: its RID (`ret` its base type)
    char ret_poly{};                   // F7: a polymorphic result (Arg::poly's codes)
    // F7: a specialization of a polymorphic function for a call's types (its
    // types concrete): the two families' types and their key (empty: none).
    std::string poly_key;
    SqlType poly_elem, poly_common;
    mutable const void* pl_key{};      // its PL/pgSQL caches' key, found at its first call
    // PB1 (docs/sql-pgboss-design.md): a function returning record specialized
    // to a call's column definition list (`cols` the list's).
    bool col_defs{};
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

// PB1 (docs/sql-pgboss-design.md): RETURNS [SETOF] record without OUT
// parameters (its columns a call's column definition list's).
bool anonymous_record(const Function& f) noexcept;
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
Expected<std::shared_ptr<Function>> function_of_def(const ast::Stmt& create, const RowTypeLookup& rows,
                                                   const TypeScope* scope = nullptr);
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
Expected<std::shared_ptr<Function>> function_of_sql(std::string_view sql, const RowTypeLookup& rows, const TypeScope* scope = nullptr);
// Its identity in its schema: name(input types).
std::string function_identity(const Function& f);
// F7 (docs/sql-functions-design.md 8.7): a pseudo-type's code (Function::Arg::poly);
// a polymorphic function specialized for a call's types.
char poly_code(std::string_view n);
std::shared_ptr<Function> specialize(const Function& f, SqlType elem, SqlType common, SqlType rng1 = {}, SqlType rng2 = {});
// pg_get_function_arguments's (names, defaults, OUT ones) and
// pg_get_function_identity_arguments's text; a message's "f(integer)".
std::string function_args_text(const Function& f, bool with_names, bool with_defaults, bool outs);
// pg_get_functiondef's text (`schema_name` its schema's).
std::string function_definition(const Function& f, std::string_view schema_name);
// An SQL-standard body's text (RETURN expr, BEGIN ATOMIC ... END); empty for an AS body.
std::string function_sqlbody(const Function& f);
// An argument's type in DROP | ALTER FUNCTION's list: the type, a row type's table.
Expected<std::pair<SqlType, uint64_t>> function_arg_type(const ast::TypeName& t, const RowTypeLookup& rows,
                                                         const TypeScope* scope = nullptr);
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
bool function_names_branches(const Storage& st, const Function& f, int depth = 0);
bool calls_writing_function(const Storage& st, std::string_view text, int depth = 0);
// The names a text calls (schema, name; lower case, strings skipped).
std::vector<std::pair<std::string, std::string>> called_names(std::string_view text);
bool implicit_cast(SqlType from, SqlType to) noexcept;
bool preferred_type(TypeId t) noexcept;

// G15: an expression's collation's strength (PostgreSQL's CollateStrength;
// BExpr::coll_how). 0: as its type says (implicit when collatable, else none).
enum CollHow: uint8_t { CollFromType = 0, CollImplicit = 1, CollConflict = 2, CollExplicit = 3, CollClash = 4 };

struct BExpr {
    BK kind{};
    SqlType type{};
    Value val;
    int index{};
    Fn fn{};
    DlFn dl{};
    bool negated{};
    bool flag{};
    // G15 (docs/sql-pg-gaps-design.md): the collation its function compares
    // or maps by (PostgreSQL's inputcollid; CollIndeterminate: two implicit
    // ones met); its own (type.coll) strength; a conflict's two collations
    // (CollConflict, CollClash); coll_set: COLLATE's, not derived again.
    uint8_t coll_how{};
    bool coll_set{};
    uint16_t coll{};
    uint16_t coll_a{}, coll_b{};
    // Where its collation comes from (a COLLATE's, the expression's own) and,
    // in a conflict, where the second one does: the errors' positions.
    uint32_t coll_pos{}, coll_pos2{};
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
// H-R3: the arguments of `e` over its own row: a domain check's checks
// (args[1..]) read the checked value as their column 0, not the query's
// slots, so a walker over the query's columns stops before them.
inline size_t row_args(const BExpr& e) noexcept
{
    return e.kind == BK::call && e.fn == Fn::domain_check && !e.args.empty() ? 1 : e.args.size();
}

enum class AggFn: uint8_t {
    count_star, count, sum, avg, min, max,
    string_agg, bool_and, bool_or, var_samp, var_pop, stddev_samp, stddev_pop,   // Q6 (6.5, R6)
    array_agg,   // docs/sql-pg-compat-design.md, P1
    json_agg, json_object_agg,   // J2.3: json or jsonb by the result's type; arg a JSON text (arg the key, arg2 the value)
    range_agg, range_intersect_agg,   // G14: of ranges or multiranges
    bit_and, bit_or, bit_xor,         // PB3: of integers (isum) or bit strings (text)
    dl_count, dl_sum, dl_min, dl_max, dl_mean,   // Datalog's: last (accumulate_dl from dl_count on)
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
    char exclude{};   // G8: 0, 'c' CURRENT ROW, 'g' GROUP, 't' TIES (ast::WindowDef's)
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
struct PartRead;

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
        aclexplode,    // aclexplode(aclitem[]) (CL7): (grantor, grantee, privilege_type, is_grantable) a privilege;
                       // tsrf 1: pg_options_to_table(text[]) (PB5): (option_name, option_value) an option
        user,          // a user function's rows (docs/sql-functions-design.md): `ufn`
        tsearch,       // FTS1: unnest(tsvector), FTS2: ts_parse, ts_token_type, ts_debug, ts_stat (`tsrf`; col as json's)
        partition,     // P1b: pg_partition_ancestors (`tsrf` 0), pg_partition_tree (1; col as json's)
        json_record,   // PB1: json[b]_to_record[set], json[b]_populate_record[set] (`jrec`; col as json's)
    };
    Kind kind{};
    uint8_t tsrf{};   // tsearch: the function (tsearch::Srf)
    JsonSrf jsrf{};
    // json_record: json_record_fn's code (1 jsonb, 2 a set, 4 populate's base
    // first), `shape` the columns' record shape.
    uint8_t jrec{};   // (8: the base a record of no type, the shape a column definition list's)
    int32_t shape = -1;
    int32_t bshape = -1;   // json_record: such a base's own shape (-1: its values')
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
    std::vector<bool> coll_explicit;     // G15: a set operation's columns whose collation is explicit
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
    // scan of a partitioned table (P1e E2): its leaves pruned, each by its
    // index or its scan; none: every leaf's scan.
    std::shared_ptr<const PartRead> part;
    // Set by jit_compile: this node is the top of a compiled fragment.
    std::shared_ptr<JitFragment> jit;
    mutable int64_t index_slot{-1};   // lookup: the relation's index of key_cols
    LookupView view{};
    int8_t sign{1};                   // delta: the weight's sign (a negated literal's -1)
    std::vector<uint32_t> neg_cols;   // neg_delta: the columns whose values decide presence
    // aggregate: count(*)s only, of `in`, a table's whole scan: the table's
    // row count, its containers' sizes (Storage::row_count).
    bool count_rows{};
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
    uint32_t col{};       // UINT32_MAX: an expression's index (FTS4)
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

struct SessionEntry;

// G13: advisory locks (docs/sql-pg-gaps-design.md): a key is the locktag's
// fields after the database's: (key >> 32, key & 0xffffffff, 1) of a bigint,
// (k1, k2, 2) of two int4s. A session is its entry (an embedded one's pid is
// the process's, shared).
struct AdvisoryKey {
    uint32_t f2{}, f3{};
    uint16_t f4{};
    auto operator<=>(const AdvisoryKey&) const = default;
};

// G13: Fn::advisory's first argument.
inline constexpr int64_t AdvExcl = 1, AdvXact = 2, AdvTry = 4, AdvUnlock = 8, AdvAll = 16;

struct AdvisoryLock {
    struct Hold {
        const SessionEntry* who;
        int32_t pid;
        bool excl;
        uint32_t session, xact;   // the session's and its transaction's counts
    };
    struct Wait {
        const SessionEntry* who;
        int32_t pid;
        bool excl;
        uint64_t seq;    // the order of the waits (PostgreSQL's wait queue)
        int64_t since;   // timestamptz (pg_locks' waitstart)
    };
    std::vector<Hold> holds;
    std::vector<Wait> waits;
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
    // G5 (F59): PostgreSQL would inline a call of the function (inline_function:
    // an SQL function's one SELECT of an expression); its error's CONTEXT then
    // says "during inlining", or nothing when the arguments are not constants.
    virtual bool inlinable(const Function& fn) const
    {
        (void)fn;
        return false;
    }
    // H-R4: its inlined body immutable (the plan's constant folding evaluates
    // the functions it calls; a volatile one's error is the run's).
    virtual bool inlined_immutable(const Function& fn) const
    {
        (void)fn;
        return false;
    }
    // H-R5: format_procedure's qualifier of a function ("schema." when the
    // search path would not find it by its name and types; else empty).
    virtual std::string function_qualifier(const Function& fn) const
    {
        (void)fn;
        return {};
    }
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
    // session_replication_role = replica: the foreign keys' checks and actions
    // do not run (PostgreSQL's RI triggers are ENABLE ORIGIN).
    virtual bool replica_role() const { return false; }
    virtual uint64_t subtransaction() const { return 0; }
    virtual Expected<std::string> show(std::string_view name) const = 0;
    // G7 (docs/sql-pg-gaps-design.md): the user the session started as;
    // pg_has_role(user, role, privilege) ('m' MEMBER, 'u' USAGE, 's' SET), the
    // users and roles by name (42704 for none).
    virtual std::string login_user() const { return "memoria"; }
    // CL7: whether the current user sees the activity of a session of
    // `user` (PostgreSQL's HAS_PGSTAT_PERMISSIONS: its own, a role it has the
    // privileges of, pg_read_all_stats'); and that user's role's OID.
    virtual bool stats_visible(std::string_view user) const { (void)user; return true; }
    virtual uint32_t role_oid_of(std::string_view user) const { (void)user; return 10; }
    // pg_has_role's: `how` 'm' MEMBER, 'u' USAGE, 's' SET, 'a' MEMBER WITH
    // ADMIN OPTION.
    virtual Expected<bool> has_role(std::string_view user, std::string_view role, char how) const
    {
        (void)user; (void)role; (void)how;
        return sql_error("0A000", "roles need a session");
    }
    // G7b: has_*_privilege's question. `what`: 't' table, 'c' column, 'a' any
    // column, 's' sequence, 'n' schema, 'd' database, 'f' function, 'T' type,
    // 'l' language, 'p' tablespace; the user (none: the current; by name or
    // OID), the object by OID (none: by name), the column (by name or attnum),
    // the privileges as written. nullopt: NULL (an OID of nothing).
    struct PrivAsk {
        char what{};
        std::optional<std::string> user;
        std::optional<uint32_t> user_oid;
        std::optional<uint32_t> oid;
        std::string name;
        std::optional<std::string> column;
        std::optional<int32_t> attnum;
        std::string privs;
    };
    virtual Expected<std::optional<bool>> has_privilege(const PrivAsk& q) const
    {
        (void)q;
        return std::optional<bool>(true);
    }
    // G7b2: the current user has one of `privs` on the object (42501 when not).
    virtual Expected<void> check_privilege(uint64_t rid, char kind, uint32_t privs, std::string_view what, std::string_view name) const
    {
        (void)rid; (void)kind; (void)privs; (void)what; (void)name;
        return {};
    }
    // G16: PostgreSQL's check_enable_rls (the table's policies apply to the
    // current user, or to `as`, a view owner's RID; 42501 with row_security
    // off), check_role_for_policy (the user a member of one of the roles).
    virtual Expected<bool> rls_applies(uint64_t rid, std::optional<uint64_t> as, bool no_error = false) const
    {
        (void)rid; (void)as; (void)no_error;
        return false;
    }
    virtual bool rls_member(std::span<const uint64_t> roles, std::optional<uint64_t> as) const
    {
        (void)roles; (void)as;
        return true;
    }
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
        bool branch{};     // a branch's or a point's (only with_sessions lists them)
        bool utf8{};       // L1: its locale C.UTF-8
    };
    virtual std::vector<DatabaseActivity> databases(bool with_sessions) const { (void)with_sessions; return {}; }
    virtual int32_t backend_pid() const { return 0; }
    // X2: pg_export_snapshot(), the transaction's snapshot exported.
    virtual Expected<std::string> export_snapshot() { return sql_error("0A000", "no session here"); }
    // pg_cancel_backend, pg_terminate_backend (P-R10): the session `pid`'s
    // statement cancelled, or the session ended; false: no session has it.
    // The calling session's own: its statement's error (57014, 57P01).
    virtual Expected<bool> signal_backend(int32_t, bool) { return sql_error("0A000", "no session here"); }
    // CL6: pg_reload_conf() (a superuser's; no server: no files, true) and
    // pg_hba_file_rules' rows (a superuser's; no server: none).
    virtual Expected<bool> reload_conf() { return true; }
    virtual Expected<std::vector<Database::HbaRuleRow>> hba_file_rules() const { return std::vector<Database::HbaRuleRow>{}; }
    // G13: advisory locks. advisory_take: taken (true); else, `wait`, the
    // request queued (once). advisory_unwait: a queued request given up.
    // advisory_deadlock: the waits-for cycle through the session's wait, its
    // lines (empty: none). advisory_unlock: a session hold released (false:
    // none). advisory_timeouts: deadlock_timeout and lock_timeout (0: none).
    virtual Expected<bool> advisory_take(AdvisoryKey, bool excl, bool xact, bool wait)
    {
        (void)excl; (void)xact; (void)wait;
        return sql_error("0A000", "advisory locks need a session");
    }
    virtual void advisory_unwait(AdvisoryKey) {}
    virtual std::string advisory_deadlock(AdvisoryKey) { return {}; }
    virtual bool advisory_unlock(AdvisoryKey, bool excl) { (void)excl; return false; }
    virtual void advisory_unlock_all() {}
    virtual std::map<AdvisoryKey, AdvisoryLock> advisory_locks() const { return {}; }   // pg_locks
    // CC2: the branch's writer, its holder's and its waiters' rows of pg_locks
    // (the holder first, granted).
    struct WriterLock {
        int32_t pid{};
        bool granted{};
        int64_t since{};   // a waiter's waitstart
    };
    virtual std::vector<WriterLock> writer_locks() const { return {}; }
    virtual std::pair<std::chrono::milliseconds, std::chrono::milliseconds> advisory_timeouts() const { return {}; }
    // A server's domains (msql_domains, msql_set_domains; P3.4).
    virtual std::vector<Database::DomainRow> domains() const { return {}; }
    virtual std::vector<Database::WorkerRow> workers() const { return {}; }
    virtual std::vector<Database::CacheRow> caches() const { return {}; }
    virtual int32_t thread() const { return -1; }
    virtual Expected<std::string> set_domains(std::string_view) { return sql_error("0A000", "no session here"); }
    // memoria_branch_delete (BR2): a server's sessions on the branch (none:
    // the engine counts its open sessions), and the branch deleted (its
    // database closed).
    virtual std::optional<bool> branch_in_use(std::string_view) { return std::nullopt; }
    virtual void branch_deleted(std::string_view) {}
    // memoria_checkout (BR2): the session's branch becomes `branch` after
    // the statement (a server's connection; an embedded session's is its
    // Database's: Database::branch).
    virtual Expected<void> checkout(std::string_view) {
        return sql_error_detail("0A000", "memoria_checkout needs a server's session",
                                "An embedded session's branch is its Database's: Database::branch(name) opens another.");
    }
    virtual std::optional<store::DomainCacheStats> domain_cache_stats(int) const { return std::nullopt; }
};

// P1e: the leaf a row written to a partitioned table goes to (check_row's
// route, given to the write: Ctx::route_out); none: not routed.
struct PartRoute {
    std::shared_ptr<Table> table;
    uint32_t tag{};
    bool reordered{};   // E4: the leaf's columns in another order than the written relation's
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
    // R2: pg_trgm's three thresholds as the session had them at their first
    // use in the statement (set_config and set_limit forget them; pg_trgm.cpp).
    std::array<double, 3> trgm_limits{};
    bool trgm_limits_read{};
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
    // P1e: where check_row puts a partitioned target's route (the writer's,
    // for the row it checks next); none: not kept.
    PartRoute* route_out{};
    // P1c3: the leaf check_row's route reaches, known (the row routed before
    // its BEFORE triggers, its keys unchanged by them); 0: routed by check_row.
    uint64_t route_leaf{};
    // E2: enable_partition_pruning, read at the statement's first pruning.
    std::optional<bool> part_pruning;
};

// A qualified name's parts (regclass input): split at dots outside quotes,
// unquoted parts in lower case.
std::vector<std::string> name_parts(std::string_view text);
// quote_ident's (PostgreSQL's quote_identifier): keywords that are not unreserved quoted too.
std::string quote_ident_text(std::string_view s);

// A value to a reg type (CAST, a reg type's input): an OID gets its name, a
// name is looked up in the statement's catalog.
Expected<Value> reg_in(const Value& v, TypeId t, Ctx& ctx);

// G17: a user function's signature as regprocedure has it, its input
// arguments' type OIDs (IN, INOUT, VARIADIC; a procedure's OUT not, as
// PostgreSQL 19's); a domain's own OID.
std::vector<uint32_t> fn_signature_oids(Storage& st, const Function& f);
// H-R5: whether the search path finds the function by its name and types (format_procedure's test).
bool function_on_path(Storage& st, const Function& f);   // eval.cpp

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
// An expression's leftmost position (PostgreSQL's exprLocation of an operator's).
ast::Pos leftmost_pos(const ast::Expr& x);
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

// a AND b, boolean (G16: a predicate before another).
BExprP bool_and(BExprP a, BExprP b);

// P1a (docs/sql-fts-extensions-design.md 7): an automatically updatable
// view, PostgreSQL's view_query_is_auto_updatable, one level of it: the view
// reads one relation (a table or such a view), its columns some of the
// relation's.
struct ViewLevel {
    const View* view{};
    std::string ref;          // its FROM item's name in the view: its alias, or the relation's name
    std::string ref_schema;   // not aliased: the relation's schema's name (schema.rel.col)
    std::string key;          // the relation's
    std::vector<std::string> cols;   // the view's columns
    std::vector<int> src;            // each one's column of the relation, -1 none
    std::vector<const char*> why;    // and why not (PostgreSQL's DETAIL)
};

// A DML statement's target view down to its table.
struct TargetView {
    std::vector<ViewLevel> levels;          // the statement's view first
    std::shared_ptr<const Table> table;     // the base table (instead: the view under it as a table)
    bool instead{};                         // a view under it with INSTEAD OF triggers of the event writes
    std::shared_ptr<const Table> shape;     // the statement's view as a table (its columns' names, types)
    std::vector<int> base;                  // a view column's column of the table, -1 none
    char cmd{};                             // 'i' INSERT, 'u' UPDATE, 'd' DELETE (errors' words)
    // The view columns `cols` written (INSERT's, UPDATE SET's): their table
    // columns; a column of no table's column PostgreSQL's 0A000 at the first
    // level that has one.
    Expected<std::vector<int>> written(const std::vector<int>& cols) const;
};

// F5: a view as a table of its columns; none for no view of the key.
Expected<std::shared_ptr<Table>> view_table(Storage& st, std::string_view key);
// Why the view is not automatically updatable (PostgreSQL's DETAIL), for a
// statement that writes columns (`check_cols`) or not; none: it is.
const char* view_not_updatable(Storage& st, const View& v, bool check_cols);
// P1a: PostgreSQL's relation_is_updatable: the events (8 INSERT, 4 UPDATE,
// 16 DELETE) the relation of `key` takes (with its INSTEAD OF triggers';
// `cols` its columns asked, 0-based; none: any).
int relation_updatable_events(Storage& st, std::string_view key, bool include_triggers, const std::vector<int>* cols);
// P1a: `key` a view's: its target down to its table for `cmd` ('i', 'u',
// 'd'); PostgreSQL's 55000 when it is not automatically updatable.
Expected<std::shared_ptr<TargetView>> target_view_of(Storage& st, std::string_view key, char cmd);

// P1b (docs/sql-fts-extensions-design.md): a partitioned table's tree, made
// from the catalog (the table's PARTITION BY, its partitions' views) and kept
// while the catalog does not change (Storage::part_trees_).
struct PartKey {
    int col{-1};               // a column of the root table's row; -1: `expr`
    std::string name;          // the column's
    ast::ExprP expr;           // an expression's, as written
    BExprP bound;              // `expr` bound over the root table's row
    SqlType type;
    std::string collation;     // its COLLATE's as written; empty: the column's or type's
    std::string opclass;
};
// A bound's value: 'v' a value (`null` NULL), 'n' MINVALUE, 'x' MAXVALUE; its
// ordered bytes (dense::key_append) and its value's text.
struct PartDatum {
    char kind{'v'};
    bool null{};
    Value value;               // in the tree's pool
    std::string bytes;
    std::string text;
};
struct PartNode;
struct PartChild {
    uint64_t oid{};            // the partition's object
    std::string key;           // its rel key
    char kind{};               // 'l' 'r' 'h' 'd' (PartBoundDef's)
    std::vector<PartDatum> values, lower, upper;
    int64_t modulus{}, remainder{};
    std::shared_ptr<const PartNode> sub;   // a partitioned partition's
};
struct PartNode {
    uint64_t oid{};            // the partitioned relation's object
    std::string key;
    char strategy{};           // 'l' 'r' 'h'
    std::vector<PartKey> keys;
    std::vector<PartChild> children;
    std::unordered_map<std::string, size_t> list;   // LIST: a value's bytes: its child
    // LIST of an integer key: a value's child by the value (a row's lookup with
    // no key bytes made: a third of a leaf's scan).
    std::unordered_map<int64_t, size_t> list_ints;
    bool int_list{};
    int list_null{-1};
    int def{-1};               // the DEFAULT partition's child
    std::vector<size_t> ranges;   // RANGE: the children by their lower bounds
    std::vector<int> hash;        // HASH: a remainder of the greatest modulus: its child, -1 none
    // P1e: the children in PostgreSQL's partition-bound order (partdesc's:
    // an Append's): RANGE by lower bound, LIST by least value then the
    // NULL's, HASH by modulus and remainder; the DEFAULT last.
    std::vector<size_t> order;
};
// P1c1: a leaf's NOT NULLs and CHECKs (its table's: its own and its
// parents'), bound over its row (the root's columns), for a row written
// through a partitioned table.
struct PartRel {
    std::string name;                 // its relation's (a leaf's errors name it)
    std::string key;                  // its rel key
    std::vector<uint8_t> not_null;    // by column
    // The CHECKs, by name.
    std::vector<std::pair<std::string, std::shared_ptr<BExpr>>> checks;
    std::shared_ptr<Table> table;     // P1e: the leaf's table (the tree's catalog version's)
    uint32_t tag{};                   // its RIDs' tag (part_rid)
};
// P1e: a row of a partitioned table is read and written by its leaf's tag
// (1.., PartTree::leaves' index + 1) and its RID in the leaf.
inline constexpr int PartTagShift = 40;
inline int64_t part_rid(uint32_t tag, int64_t rid) noexcept { return int64_t((uint64_t(tag) << PartTagShift) | uint64_t(rid)); }
inline uint32_t part_tag(int64_t rid) noexcept { return uint32_t(uint64_t(rid) >> PartTagShift); }
inline int64_t part_local(int64_t rid) noexcept { return int64_t(uint64_t(rid) & ((uint64_t(1) << PartTagShift) - 1)); }
struct PartTree {
    std::shared_ptr<const PartNode> root;
    std::unordered_map<uint64_t, PartRel> rels;   // a leaf's
    // P1e: the leaves in PostgreSQL's order (the nodes' `order`, depth
    // first): a partitioned relation's are a span of them.
    std::vector<uint64_t> leaves;
    std::unordered_map<uint64_t, uint32_t> tags;                        // a leaf's object: its tag
    std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> spans;  // a partitioned relation's: its leaves [first, last)
    // A partition's object: its node's parent node, its index among the children.
    std::unordered_map<uint64_t, std::pair<const PartNode*, size_t>> parent;
    // A partitioned relation's object: its node.
    std::unordered_map<uint64_t, const PartNode*> nodes;
    std::shared_ptr<TextPool> pool;   // the bound key expressions'
    // E4: a partition of another column order than the root's: its column i
    // is the root's column orders[oid][i] (by attnum). Absent: the root's.
    std::unordered_map<uint64_t, std::vector<int>> orders;
    std::unordered_map<uint64_t, std::vector<int>> inverse;   // a root column's position in it (-1: none)
    size_t root_cols{};   // the root's columns
};

// E4: a row of relation `from` of a tree as a row of relation `to`: out[i] =
// in[map[i]]; empty: the same order (the row passed as it is).
struct ColMap {
    std::vector<int> at;
    bool same() const noexcept { return at.empty(); }
    void apply(RowRef in, Row& out) const
    {
        out.resize(at.size());
        for (size_t i = 0; i < at.size(); i++) out[i] = at[i] >= 0 ? in[size_t(at[i])] : Value{};
    }
    // A `used` vector (a column read, by position) of `to` as `from`'s.
    std::vector<uint8_t> used_from(const std::vector<uint8_t>& used, size_t from_cols) const
    {
        std::vector<uint8_t> r(from_cols);
        for (size_t i = 0; i < at.size() && i < used.size(); i++) {
            if (used[i] && at[i] >= 0) r[size_t(at[i])] = 1;
        }
        return r;
    }
};
ColMap col_map(const PartTree& tree, uint64_t from, uint64_t to);
// E4: `row` of relation `from` as relation `to`'s (`row` itself when the
// orders are one; else `scratch` filled). The root's: tree.root->oid.
const Row& rel_row(const PartTree& tree, uint64_t from, uint64_t to, const Row& row, Row& scratch);
// E4: a partition's columns put in its order (`t.col_order`'s attnums first,
// the rest after in the order they have), its unique keys' positions moved;
// `t.col_order` cleared when the order is the one it had.
void apply_col_order(Table& t);
// E4: `t`'s columns put in the order `old`'s have (by name, a column renamed
// by attnum), `t.col_order` set.
void keep_col_order(Table& t, const Table& old);

// P1e E2 (docs/sql-fts-extensions-design.md): a read of a partitioned table,
// its leaves pruned by the conjuncts of its keys' columns, each leaf by its
// index or its scan.
struct PartLeafRead {
    uint32_t tag{};
    std::shared_ptr<Table> table;
    IndexRead ix;                     // ctr 0: the leaf's scan
};
struct PartRead {
    std::shared_ptr<const PartTree> tree;
    const PartNode* node{};           // the scanned relation's
    uint32_t first{};                 // its leaves: tree->leaves[first, first + leaves.size())
    std::vector<PartLeafRead> leaves;
    // The conjuncts of the keys' plain columns (the root's columns).
    std::vector<std::pair<uint32_t, BExprP>> eqs;
    std::vector<ColumnBound> ranges;
    int64_t est{};                    // its rows, estimated
    bool joined{};                    // every leaf's index or the pruning reads eqs[need_from..] or the ranges
    bool ix_joined{};                 // every leaf's index reads them
    bool indexed{};                   // a leaf read by an index
};
// The read of the partitioned `t` by conjuncts (choose_index's arguments);
// none when no leaf has an index they serve and none prunes.
std::shared_ptr<const PartRead> choose_part_read(Storage& st, const Table& t, const std::vector<std::pair<uint32_t, BExprP>>& eqs,
                                                 size_t need_from, const std::vector<ColumnBound>& ranges);
// The leaves (indexes of r.leaves, in order) the conjuncts admit, their values
// over `outer`.
Expected<void> part_read_leaves(const PartRead& r, RowRef outer, Ctx& ctx, std::vector<uint32_t>& out);
// A table's rows, estimated: a partitioned table's its leaves'.
int64_t table_rows(Storage& st, const Table& t);

// The tree of the partitioned table or partition `oid` belongs to (its
// root's); none when it is neither.
Expected<std::shared_ptr<const PartTree>> partition_tree(Storage& st, uint64_t oid);
// The child of `node` a row's key values `keys` (the node's keys') go to;
// -1: none.
Expected<int> partition_child(const PartNode& node, std::span<const Value> keys);
// N-R5: a HASH node's row hash of its key values (NULLs skipped;
// PostgreSQL's compute_partition_hash_value): a row's remainder of modulus m
// is it % m.
Expected<uint64_t> partition_row_hash(std::span<const Value> keys);
// The node's key values of the root table's row.
Expected<void> partition_keys(const PartNode& node, const Row& row, Ctx& ctx, std::vector<Value>& keys);
// The leaf a root table's row goes to (its object); 0: none, `failed` the
// node where none was found.
Expected<uint64_t> partition_route(const PartTree& tree, const Row& row, Ctx& ctx, const PartNode** failed = nullptr);
// PostgreSQL's text of a bound (pg_get_expr(relpartbound)): FOR VALUES ... | DEFAULT.
std::string partition_bound_text(const PartChild& c, const PartNode& parent);
// The root table's row goes to the partition `oid` or one under it.
Expected<bool> partition_row_in(const PartTree& tree, const Row& row, Ctx& ctx, uint64_t oid);
// The partitions under the partitioned relation `oid` (all levels; none: none).
std::vector<uint64_t> partition_subtree(const PartTree& tree, uint64_t oid);
// get_const_expr's text of a bound's value (its type not shown): 1, 'a', MINVALUE.
std::string partition_value_text(const PartDatum& d, const SqlType& type);
// pg_get_partkeydef's: LIST (a), RANGE (a, (b + 1)), ...
std::string partition_key_text(const PartNode& node);
// pg_get_partition_constraintdef's text of a partition's constraint (its
// ancestors' and its own); none: none.
std::optional<std::string> partition_constraint_text(Storage& st, const PartTree& tree, uint64_t oid);
// pg_partition_ancestors (which 0: regclass rows) and pg_partition_tree (1:
// partition_tree_columns' rows) of a relation's OID.
Expected<std::vector<std::vector<Value>>> partition_srf_rows(int which, uint32_t rel, Ctx& ctx);
std::vector<RecordField> partition_tree_columns();
uint64_t pg_hash_any_extended(std::string_view s, uint64_t seed) noexcept;
uint64_t pg_hash_uint32_extended(uint32_t k, uint64_t seed) noexcept;

class Binder {
public:
    Binder(Storage& st, TextPool& pool, std::vector<SqlType>& params): st_(st), pool_(pool), params_(params) {}
    // P1a: the DML statement's target a view: its columns the expressions over
    // the table's row its levels make (bind_over_table, bind_returning, ...).
    std::shared_ptr<const TargetView> target_view;
    Storage& storage() noexcept { return st_; }
    // Each level's WHERE over the table's row, the statement's view's first.
    Expected<std::vector<BExprP>> target_view_quals();
    // The table's columns its levels read (their select lists', WHEREs').
    // P1a: the columns each level's definition reads of its relation (the
    // innermost's, the table's, last): PostgreSQL's selectedCols of the level.
    Expected<std::vector<std::shared_ptr<std::vector<uint8_t>>>> target_view_reads();
    // P1a: one level of `v` into `out`; why it is not automatically updatable (none: it is).
    const char* view_level(const View& v, bool check_cols, ViewLevel& out);
    // R1: pg_trgm's functions and operators while the extension is on.
    std::optional<std::pair<Fn, int>> trgm_function(std::string_view name) const;
    std::optional<Fn> trgm_operator(std::string_view op) const;
    // N-R1: pg_trgm's schema is on the search path (its objects found unqualified).
    bool trgm_on_path(uint64_t schema) const;
    void empty_tsquery_notice(const Value& v, std::string_view text, uint32_t pos);   // N-R2

    Expected<PlanP> bind_query(const ast::Query& q);
    // H-R7: the relations and functions bound from here checked as `role`'s
    // (REFRESH MATERIALIZED VIEW's query: its owner's, as a view's).
    void bind_as(uint64_t role) { perm_as_.push_back(role); }
    // An expression over no tables (a DEFAULT, VALUES of an INSERT).
    // G12: INSERT's t(a[i]...): `v` assigned at the subscripts to a NULL of `type` (array_set).
    Expected<BExprP> bind_array_assignment(SqlType type, BExprP v, std::span<const ast::ExprP> subs, const std::string& col,
                                           BExprP base = nullptr);
    Expected<BExprP> bind_scalar(const ast::Expr& e, const char* what = "VALUES");
    // G7b2 (docs/sql-pg-gaps-design.md, R4): the privileges the statement
    // needs, as the binder finds its relations and functions; a DML
    // statement's target's columns its expressions read (null: none kept).
    std::vector<PermNeed> perms;
    // X1: the first temporary function the statement calls (a view calling one
    // is temporary: PostgreSQL's isQueryUsingTempRelation by its dependencies).
    const Function* temp_function{};
    // G11: an unpopulated materialized view read is refused (off: a
    // statement that does not run its query, CREATE ... WITH NO DATA).
    bool check_populated{true};
    // G16: tables read without their row security (a definition's binding: CREATE VIEW's).
    bool rls_off{};
    bool collect_relations{};   // G16: `perms` lists the relations read without roles too
    std::shared_ptr<std::vector<uint8_t>> target_read;
    void need_relation(uint64_t rid, char kind, std::string_view what, std::string_view name, std::shared_ptr<const Table> t,
                       std::shared_ptr<std::vector<uint8_t>> read);
    void need_function(const Function& f);
    void need_schema(uint64_t schema, uint32_t pos);
    // H-R5: a reg type's literal name's schema (its USAGE, at the literal).
    void need_literal_schema(const BExpr& lit);
    // An expression over one table's row (UPDATE's SET and WHERE, DELETE's WHERE).
    // `used`: marked with the columns e reads.
    // `clause`: its name in errors (aggregates "are not allowed in WHERE").
    Expected<BExprP> bind_over_table(const ast::Expr& e, const Table& t, const std::string& alias,
                                     std::shared_ptr<std::vector<uint8_t>> used = nullptr, const char* clause = "WHERE");
    // An expression over the table's row followed by a row of its columns named
    // `alias2` (ON CONFLICT's `excluded`, docs 6.6).
    // N-R5: over the table's own columns, not a target view's names.
    Expected<BExprP> bind_over_base(const ast::Expr& e, const Table& t, const std::string& alias,
                                    std::shared_ptr<std::vector<uint8_t>> used = nullptr, const char* clause = "WHERE");
    Expected<BExprP> bind_over_tables(const ast::Expr& e, const Table& t, const std::string& alias, const std::string& alias2);
    // A RETURNING list over the table's row: its expressions, names, types.
    struct Returning {
        std::vector<BExprP> exprs;
        std::vector<std::string> names;
        std::vector<SqlType> types;
    };
    Expected<Returning> bind_returning(std::span<const ast::SelectItem> items, const Table& t, const std::string& alias);
    // H-R1: a second relation RETURNING reads after the target's columns (a
    // MERGE's INSERT: the source's).
    struct ExtraRel {
        std::string alias;
        std::vector<std::string> cols;
        std::vector<SqlType> types;
    };
    std::optional<ExtraRel> returning_extra;
    // H-R2: a view's text as PostgreSQL keeps its parse tree (by OIDs and
    // attnums): its '*' items expanded at CREATE VIEW (`stars`: each item's
    // position, its columns' text), the references to a column RENAME COLUMN
    // renames (`table_oid`.`col`: their positions). Only the view's own text's
    // (not a nested view's).
    struct ViewText {
        bool stars{};
        std::map<uint32_t, std::string> star_text;
        uint32_t table_oid{};
        std::string col;
        std::set<uint32_t> col_refs;
        std::set<uint32_t> named_items;   // select items of a bare column (their output names)
    };
    ViewText* view_text{};
    // A table's CHECK constraints over its row: (name, boolean expression).
    using Checks = std::vector<std::pair<std::string, BExprP>>;
    Expected<Checks> bind_checks(const Table& t);
    // G16 (docs/sql-pg-gaps-design.md): row security. The predicate of the
    // table's rows a command reads ('r' SELECT, 'w' UPDATE, 'd' DELETE; their
    // policies ANDed); null: the table has no row security. The new rows'
    // checks of `cmd` ('a', 'w'; `select`: the SELECT policies' USING too) appended
    // to `out` ("\x03" and the policy's name, or none: the permissive ones').
    Expected<BExprP> rls_filter(const Table& t, std::string_view cmds, const std::string& alias);
    Expected<void> rls_checks(const Table& t, char cmd, bool select, Checks& out, char using_mark = 0);
    // (using_mark: an existing row's checks, the policies' USING, named
    // "\x03" mark ...: '\x04' ON CONFLICT DO UPDATE's, "new row ... (USING
    // expression)"; '\x05' MERGE's, "target row ... (USING expression)".)
    // A policy's expression over the table's row: boolean (CREATE / ALTER POLICY's check).
    Expected<BExprP> bind_policy_expr(const ast::Expr& e, const Table& t);
    // G3b: a check's expression over the table's row, boolean (a domain's).
    Expected<BExprP> bind_check_over(const ast::Expr& e, const Table& t);
    // G4: a generated column's expression over the table's row, its value of
    // the column's type; `validate`: PostgreSQL's checks of it (no subquery,
    // no generated column, immutable).
    Expected<BExprP> bind_generated(const Table& t, size_t col, bool validate);
    // G10: an index's key expression (`predicate`: its WHERE, boolean) over
    // the table's row; `validate`: PostgreSQL's checks of it (no subquery,
    // immutable).
    // `at`: the place of its errors (PostgreSQL's: the key's; a predicate's none).
    Expected<BExprP> bind_index_part(const ast::Expr& e, const Table& t, bool predicate, bool validate, ast::Pos at = {});
    // G3b: a value of a domain's base type, the domain's constraints checked
    // (Fn::domain_check; its base domains' too).
    // `mode` (H-R3): 0 the value; 1 an array's elements, the array the result;
    // 2 an array's elements, true the result (a column's check).
    Expected<BExprP> domain_checked(BExprP v, const UserType& d, int mode = 0);
    // H-R3: a string literal's value of an array of a domain checked now
    // (PostgreSQL's array_in calls domain_in at the parse): its error at `pos`.
    // (A domain's scalar literal is CoerceToDomain's, at the run: no position.)
    // H-R3: INSERT's t(c.f.g): a value of `type` (the column's) with its
    // field path assigned `value`, the rest NULL (`base` NULL).
    Expected<BExprP> bind_field_assignment(SqlType type, BExprP base, const std::vector<std::string>& path, size_t k, BExprP value,
                                           const std::string& col);
    Expected<void> literal_domain_check(const BExprP& v, uint64_t domain, bool elements, ast::Pos pos);
    // The expression converted to a column's type, PostgreSQL's assignment.
    // `is_default`: a column's DEFAULT checked where it is declared: "default
    // expression" in the message, and a typed constant not converted (its value
    // is the insert's business, PostgreSQL's: `smallint default 100000`).
    Expected<BExprP> coerce_assign(BExprP e, SqlType to, const std::string& col, bool is_default = false);
    Expected<BExprP> subscript_int(BExprP i);   // H-R8
    // nextval or setval bound: the statement writes (a sequence's state is
    // the snapshot's; docs/sql-sequences-design.md, W).
    bool writes_sequences{};
    // FOR UPDATE | SHARE over a table of the database (not a temporary one):
    // in a transaction block the statement is its first write, the branch's
    // writer taken (docs/msqld-concurrency-design.md, CC4).
    bool locks_rows{};
    std::vector<uint64_t>* used_fns{};   // K-R5: the user functions bound (DROP FUNCTION's dependencies)
    // N-R1: pg_trgm's functions and operators bound, as PostgreSQL describes
    // them ("function similarity(text,text)"; DROP EXTENSION's dependencies).
    std::vector<std::string>* used_exts{};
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

    // G6 (docs/sql-pg-gaps-design.md): a statement's top-level WITH whose
    // data-modifying CTEs run before it: their rows a work table each.
    struct StmtCtes {
        const std::vector<ast::Cte>* with{};
        bool recursive{};
        struct Dml {
            int id{};                        // its work table's (negative); 0: a query's CTE
            std::vector<SqlType> types;      // RETURNING's
            std::vector<std::string> names;
            bool returning{};
        };
        std::vector<Dml> dml;   // by `with`'s index
        // H-R1: the tables the data-modifying CTEs write (keys): the
        // statement's own reads of them see them as they were before the
        // statement (PostgreSQL's one snapshot).
        std::set<std::string> written;
    };
    // H-R1: the statement's reads of the tables its CTEs write: each a work
    // table (its ID) of the rows the plan read before the CTEs ran.
    std::vector<std::pair<int, PlanP>> snapshots;
    // The statement's CTEs before the `visible`-th visible to what is bound
    // after (an INSERT's, UPDATE's, DELETE's own parts; a data-modifying CTE's
    // statement the ones before it).
    void outer_ctes(const StmtCtes& c, size_t visible);

    // H-R1: a DML statement's target (PostgreSQL's target RTE, in the range
    // table, not visible to its FROM's items): its errors name it.
    void note_target(const std::string& name, const std::string& alias, std::string key);

private:
    const std::set<std::string>* snap_keys_{};
    // H-R1: the relations of the levels being bound (PostgreSQL's range
    // tables up the parse states), for errorMissingRTE's messages: a level's
    // entries removed at its end.
    struct SeenRel {
        std::string ref;    // its alias, else its name
        std::string key;    // a relation's (empty: a subquery's, a function's)
        bool aliased{};
        bool target{};
        int depth{};
    };
    std::vector<SeenRel> seen_;
    // H-R1: a multiple-column SET's sub-SELECT, bound once for its columns.
    std::map<const ast::Expr*, BExprP> multi_subs_;
    int depth_ = 0;
    std::vector<int> from_sub_;   // levels binding a FROM subquery that is not LATERAL
    int lateral_ = 0;             // binding a LATERAL item's body
    Unexpected missing_rte(const std::string& qual, const Scope& s) const;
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
    std::vector<std::shared_ptr<std::vector<uint8_t>>>* level_used_{};   // P1a: target_view_reads'
    std::vector<uint64_t> perm_as_;   // G7b2: the owners of the views being bound (their relations checked as theirs)
    // H-R5: a security_invoker view's entry: its relations the current user's,
    // whatever view encloses it (PostgreSQL's: as if read directly).
    static constexpr uint64_t AsInvoker = ~uint64_t(0);
    std::optional<uint64_t> perm_as() const
    {
        if (perm_as_.empty() || perm_as_.back() == AsInvoker) return std::nullopt;
        return perm_as_.back();
    }
    bool locking_{};   // G16: the query being bound has FOR UPDATE | SHARE
    bool view_locking_{};   // P1a: a view's query bound under FOR UPDATE | SHARE
    std::vector<uint64_t> rls_tables_;   // G16: the tables whose policies are being bound (a recursion's 42P17)
    // G16: a policy's parts: its role gate (null: PUBLIC's) and its USING (or WITH CHECK) bound.
    BExprP rls_applies_expr(const Table& t);
    BExprP rls_member_expr(const Policy& pol);
    Expected<BExprP> rls_qual(const Table& t, const Policy& pol, bool check, const std::string& alias);
    Expected<BExprP> policy_boolean(BExprP b);
    // The string literals' positions (each kept, so that its address is not another's).
    std::unordered_map<const BExpr*, std::pair<BExprP, ast::Pos>> literal_pos_;
    Expected<PlanP> cte_plan(CteDef& c);
    Expected<BExprP> resolve(const std::string& qual, const std::string& name, Scope& s, ast::Pos pos);
    // The DML target's relation at `offset` in `s`: the table's, or (P1a) the
    // target view's columns over the table's row; `quals` its levels' WHEREs.
    Expected<void> push_target(Scope& s, const Table& t, const std::string& alias, int offset,
                               std::shared_ptr<std::vector<uint8_t>> used, std::vector<BExprP>* quals = nullptr);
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
    Expected<BExprP> range_binop(std::string_view op, BExprP a, BExprP b);   // G14
    // G14: unnest(multirange), range_minus_multi, multirange_minus_multi as
    // unnest of an array: the array's call in args, name "unnest"; false: not one.
    Expected<bool> range_srf(std::string& name, std::vector<BExprP>& args);
    // FTS1: tsvector's and tsquery's operators; nullptr when neither side is one.
    Expected<BExprP> ts_binop(std::string_view op, BExprP a, BExprP b);
    // PB3: bit strings' operators and functions (none: not theirs).
    Expected<BExprP> bit_binop(std::string_view op, BExprP a, BExprP b);
    Expected<BExprP> bit_func(const std::string& name, std::vector<BExprP>& args);
    // Their functions (lib/pg_tsearch.hpp's signatures); nullptr: none of `name`'s fits.
    Expected<BExprP> ts_func(const std::string& name, std::vector<BExprP>& args);
    // FTS2: a text search SRF's (tsearch::Srf) arguments coerced, or 42883.
    Expected<void> ts_srf_args(uint8_t f, std::string_view name, std::vector<BExprP>& args);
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
    // PB1 (docs/sql-pgboss-design.md): a FROM function's column definition
    // list's fields; a function returning record specialized to them.
    Expected<std::vector<RecordField>> col_def_fields(const ast::TableRef& t);
    Expected<SqlType> cast_type_named(const ast::TypeName& tn);
    Expected<FunctionP> col_defs_applied(const ast::TableRef& t, const FunctionP& f, std::span<const RecordField> defs);
    // transformJsonValueExpr's (isarg false, no target type): a value with FORMAT JSON
    // (`f`) as json; `implicit`: the format the default's (JSON(), JSON_SERIALIZE's).
    Expected<BExprP> json_formatted(BExprP v, const ast::JsonFormat& f, bool implicit, uint32_t pos);
    // coerceJsonFuncExpr: a constructor's JSON as RETURNING's type.
    Expected<BExprP> json_returning(BExprP v, const ast::JsonClause& j);
    Expected<BExprP> array_expr(const ast::Expr& e, Scope& s);
    Expected<BExprP> subscript_one(BExprP a, const ast::Expr& e, Scope& s);
    Expected<bool> subscripts_as_series(std::vector<BExprP>& args);
    Expected<BExprP> array_assignment(BExprP a, BExprP v, std::span<const ast::ExprP> subs, const std::string& col, Scope& s);
    Expected<BExprP> any_all_rest(const ast::Expr& e, BExprP x, BExprP a, Scope& s);
    Expected<BExprP> array_func(const std::string& name, std::vector<BExprP>& args, bool& found);
    Expected<BExprP> coerce(BExprP e, SqlType to);
    // `pos`: where the operand is (its error's position); ~0: none.
    Expected<BExprP> boolean(BExprP e, std::string_view ctx, ast::Pos pos = ~ast::Pos{0});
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
    std::vector<std::shared_ptr<CteDef>> outer_defs_;   // G6: outer_ctes' (shared: CteDef is binder.cpp's)
};

// G4, G10: an expression of immutable functions only (PostgreSQL's
// contain_mutable_functions: no now(), random(), nextval(), a stable or
// volatile user function, a cast that reads the session's settings).
bool immutable_expr(const BExpr& e);
// P1b: PostgreSQL's contain_mutable_functions_after_planning: an SQL
// function's call that inline_function inlines is as mutable as its body.
bool immutable_after_planning(Storage& st, const BExpr& e, int depth = 0);
// G5 (F59): PostgreSQL's 42883 of a call no function matches, its DETAIL by
// PostgreSQL's functions of the name (lib/pg_builtin_procs.inc).
Unexpected missing_function(std::string_view signature, std::string_view name, size_t nargs);
// G3b: a domain's check (null: its NOT NULL) as an expression over a column
// (VALUE the column).
ast::ExprP domain_check_over(const ast::ExprP& check, const std::string& col);
// The declared table of a CREATE TABLE.
Expected<std::shared_ptr<Table>> table_of(const ast::Stmt& s, const TypeScope* scope);
// P1e: a partition's table from its parent's and its SQL (CREATE TABLE ... PARTITION OF).
// P1c2b: a partition's key as its SQL writes it.
struct PartKeySql {
    std::string name;
    std::vector<std::string> cols;
    bool primary{};
    std::vector<std::string> include;   // PB4
};
// PB4: " INCLUDE (a, b)" of a key's or an index's included columns (none: empty).
std::string include_sql(const Table& t, const std::vector<int>& cols);
std::string include_sql(const std::vector<std::string>& names);
Expected<std::shared_ptr<Table>> partition_table_of(const Table& parent, const std::shared_ptr<const ast::Stmt>& s, const TypeScope* scope,
                                                     const Table* old = nullptr);
// P1c2b: a partition of a store made before P1c2b (its keys its parent's,
// not its SQL's): its parent's keys appended, attached, its SQL naming them.
Expected<void> partition_legacy_keys(const Table& parent, Table& t);
// A bound table's CHECKs without their columns' qualifiers (Q-R7).
void unqualify_checks(Table& t);
// The expression has a subquery (a CHECK's or DEFAULT's may not; Q-R7).
bool expr_has_subquery(const ast::Expr& e);
// Its first subquery (IN, EXISTS, scalar), or null.
const ast::Expr* first_subquery(const ast::Expr& e);
// An ALTER TABLE's change of a table's definition (T-h): applied when it runs
// and when the catalog is read (a table's SQL is its CREATE TABLE and the
// ALTERs since, applied in turn). The SQL is appended to t.sql.
Expected<void> apply_alter(Table& t, const ast::Stmt& s, const TypeScope* scope);
// H-R2: the NOT NULL constraints' names (Column::nn_name): a column NOT NULL
// (or a primary key's) without one gets PostgreSQL's <table>_<column>_not_null
// (past the table's other constraints' names); one no longer NOT NULL loses it.
// `table` the table's name at that step (a replay's table keeps its CREATE's name
// until its end; each ALTER of its SQL names it as it was then).
void name_not_nulls(Table& t, std::string_view table = {});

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
    // CC2 (docs/msqld-concurrency-design.md): the session this one waits for
    // (the branch's writer, a server's database: its holder) and since when,
    // under the registry's mutex: an edge of the waits-for graph.
    const SessionEntry* waits_for{};
    int64_t waits_since{};
};

struct SessionRegistry {
    std::mutex mutex;   // P3.2: sessions of several threads
    // G13: the database's advisory locks held and waited for (under `mutex`).
    std::map<AdvisoryKey, AdvisoryLock> advisory;
    uint64_t advisory_seq{};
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

// FTS3: the text search objects a storage's statements see (its catalog's and
// the built-ins), lib/ts_catalog.cpp.
class StorageTsObjects final: public tsearch::Objects {
public:
    explicit StorageTsObjects(const Storage& st) noexcept: st_(st) {}
    std::shared_ptr<const tsearch::Object> object(char kind, uint32_t oid) const override;
    std::optional<uint32_t> oid_of(char kind, std::string_view schema, std::string_view name) const override;
    std::string shown(char kind, uint32_t oid) const override;
    bool schema_exists(std::string_view name) const override;
    std::string schema_name(uint64_t schema) const override;

private:
    const Storage& st_;
};

class Storage: public TypeScope {
public:
    // The function body being bound, its parameters' names (none: not in one).
    const ParamScope* param_scope{};
    // A new database: in a memory store, or with `path` a store of `kind`
    // (oltp, swmr) made at it (`temp`: its file removed at the end; P0).
    static Expected<std::unique_ptr<Storage>> create(std::string path = {}, bool temp = false,
                                                     StoreKind kind = StoreKind::oltp);
    // The database of the file (a memory store's image), or a new one written
    // there by save() (T-i).
    // `kind`: what a new file is made (an existing one is opened as the kind
    // it is).
    static Expected<std::unique_ptr<Storage>> open(std::string path, StoreKind kind = StoreKind::memory);
    ~Storage();
    // ts_view_ refers to the object: not copied, not moved.
    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;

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
    // L1: the database's locale C.UTF-8 (else C); set outside a transaction.
    bool ctype_utf8() const noexcept;
    Expected<void> set_locale(std::string_view locale);
    bool dirty() const noexcept;
    // Outside a transaction, the committed catalog taken when another
    // session's commit changed it (the version bumped: plans bound again);
    // whether it was.
    Expected<bool> refresh();   // an error: the thread's reads not opened (X-R7)
    // X2 (docs/sql-fts-extensions-design.md 8): the transaction's snapshot
    // exported (pg_export_snapshot: the view it reads, the one before its
    // first write if it wrote, with its catalog), alive until the
    // transaction's end; its ID. And one imported by this transaction (SET
    // TRANSACTION SNAPSHOT, the caller's checks before: no query yet, the
    // isolation level): its view and catalog the transaction's.
    Expected<std::string> export_snapshot(std::string_view isolation, bool read_only);
    Expected<void> import_snapshot(std::string_view id, bool serializable, bool read_only);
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
    // A session's waits for the branch's writer (CC2, docs/msqld-concurrency-design.md).
    struct WaitHooks {
        // A statement starts waiting (true, the writer's holder: its tag),
        // the holder changes (true again), it stops (false, null): the
        // session's pg_stat_activity entry and its edge in the waits-for graph.
        std::function<void (bool, const void*)> waiting;
        // The cycle through the session's wait, PostgreSQL's DETAIL lines
        // (empty: none); looked for once deadlock_after() has passed, and
        // again when the holder changes.
        std::function<std::string ()> deadlock;
        std::function<std::chrono::milliseconds ()> deadlock_after;
        // The session (its registry's entry): a writer's holder as the
        // others' waits see it.
        std::function<const void* ()> tag;
    };
    void set_wait_hooks(WaitHooks hooks);
    // CC8: the sessions wait for the writer as fibers (Database::set_fiber_sessions).
    void set_fiber_sessions() noexcept;
    // A session holds or waits for a branch's writer.
    bool writers_busy() const;
    // The holder of the branch's writer (its tag; null: none), for pg_locks.
    const void* writer_holder() const;
    // G16: a key's values are not shown in errors about the table (its
    // policies apply to the user: BuildIndexValueDescription's, ri_ReportViolation's).
    std::function<bool (uint64_t)> keys_hidden;
    bool hides_keys(uint64_t rid) const { return keys_hidden && keys_hidden(rid); }
    // The session's interrupt: a wait for the writer ends at its request (57014).
    void set_interrupt(Interrupt* i) noexcept;
    // The database is in an OLTP store (P0).
    bool oltp() const noexcept;
    // The kind of the store (docs/sql-branches-design.md: swmr has branches).
    StoreKind kind() const noexcept;

    // Branches (docs/sql-branches-design.md, BR2): of a store of branches.
    bool has_branches() const noexcept;
    // The transaction is a server's implicit one (msqld's around a batch):
    // a branch's operation runs in it while it has not written (G-R1).
    void set_implicit(bool on) noexcept { implicit_ = on && explicit_; }
    // In a transaction block for a branch's operation (25001).
    bool in_block() const noexcept;
    // The branch the session's database is ("main" of a store without).
    const std::string& branch() const noexcept;
    // A session of the branch `name` (its own catalog; one shared state a
    // branch: a branch opened again is joined). 3D000: no such branch.
    Expected<std::unique_ptr<Storage>> open_branch(std::string_view name) const;
    // A branch made at `from`'s head (none: the session's branch), a point
    // at once. Outside a transaction block (25001); 42710: the name taken.
    Expected<void> create_branch(std::string_view name, std::string_view at);
    // A branch removed (its snapshots go with the history's eviction): not
    // main, not the session's, none with sessions (55006; `in_use`: a
    // server's sessions of it).
    Expected<void> delete_branch(std::string_view name, std::optional<bool> in_use = std::nullopt);
    // memoria_branch_reset (BR3): the branch made again at `at` (its later
    // points go with it); as delete_branch's refusals.
    Expected<void> reset_branch(std::string_view name, std::string_view at, std::optional<bool> in_use = std::nullopt);
    struct BranchRow {
        std::string name;
        std::string head;        // the head's point (a snapshot's ID)
        uint64_t sequence{};
        std::string made_from;   // the branch it was made from, and the point
        std::string made_at;
        int64_t time{};          // the head's commit (timestamptz; 0: unknown)
    };
    Expected<std::vector<BranchRow>> branches();

    // History (docs/sql-branches-design.md, BR3): the points (memoria_log:
    // `ancestry`, what the session reads and its ancestors, newest first;
    // memoria_points: all, newest first).
    struct PointRow {
        std::string point, parent, branch;
        uint64_t sequence{};
        int64_t time{};          // timestamptz; 0: unknown
    };
    Expected<std::vector<PointRow>> points(bool ancestry);
    // The point the session reads (memoria_snapshot()); none: no history.
    std::optional<std::string> current_point() const;
    // A session of the point `at` (a point's ID, a branch's name, a time on
    // the session's branch): read only (25006), its catalog the point's.
    Expected<std::unique_ptr<Storage>> open_point(std::string_view at) const;
    bool pinned() const noexcept;
    const std::string& point() const noexcept;
    // How long the points are kept (0: no history).
    void set_history_retention(std::chrono::seconds s) noexcept;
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
    // A savepoint is open (PostgreSQL's subtransaction; X2).
    bool in_subtransaction() const noexcept;
    // N-R2: the running statement's notices, for what binding its text says
    // (PostgreSQL's parse analysis: an empty tsquery literal's NOTICE); none
    // outside a statement's execution.
    std::vector<Notice>* bind_notices{};
    Expected<void> rollback_to(std::string_view name, bool internal = false);
    Expected<void> release(std::string_view name, bool internal = false);
private:
    Expected<void> oltp_rollback_to(std::string_view name);
public:

    // A failed statement in a transaction aborts it (PostgreSQL's): until
    // ROLLBACK or ROLLBACK TO, statements fail with 25P02, and COMMIT rolls back.
    bool aborted() const noexcept { return aborted_; }
    // The transaction failed: only its end runs now. With no savepoint to go
    // back to, its writes are rolled back at once and the branch's writer
    // released (CC2: PostgreSQL's AbortTransaction releases the locks at the
    // error; a session waiting for this one, a deadlock's other side, goes
    // on), the block left open, aborted.
    void abort() noexcept;
    // Failed, its writes rolled back, no savepoint: only its end is left.
    bool aborted_released() const noexcept;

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
        std::vector<std::shared_ptr<const UserType>> types;   // G3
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

    // User types (docs/sql-pg-gaps-design.md, G3). TypeScope's: by the search
    // path (`schema` empty) or in the schema.
    std::optional<SqlType> user_type(std::string_view schema, std::string_view name) const override;
    std::shared_ptr<const UserType> user_type_named(std::string_view schema, std::string_view name) const;
    std::shared_ptr<const UserType> user_type_def(std::string_view schema, std::string_view name) const override
    {
        return user_type_named(schema, name);
    }
    std::shared_ptr<const UserType> user_type_by_rid(uint64_t rid) const override;
    std::shared_ptr<const UserType> user_type_in(uint64_t schema, std::string_view name) const;
    std::shared_ptr<const UserType> user_type_of_pg_oid(uint32_t oid) const;
    // The type of a PostgreSQL OID: a built-in one's, a user type's or its array's.
    std::optional<SqlType> type_of_pg_oid(uint32_t oid) const;
    std::vector<std::shared_ptr<const UserType>> user_types() const;
    // A new type (its object; `u->oid`, `u->mod` set); one changed (its SQL and
    // description anew, its object kept; the tables' columns of it retyped).
    Expected<void> create_type(std::shared_ptr<UserType> u);
    Expected<void> redefine_type(std::shared_ptr<UserType> u);
    // H-R3: an enum made or given a label by this transaction (UserType::fresh,
    // pending): the commit's pending_enums_committed looks (else it costs nothing).
    bool enums_pending{};
    Expected<void> drop_type(uint64_t rid);

    // G15: user collations, by the search path (`schema` empty) or in the schema.
    std::optional<uint16_t> user_collation(std::string_view schema, std::string_view name) const override;
    std::shared_ptr<const UserCollation> user_collation_named(std::string_view schema, std::string_view name) const;
    std::shared_ptr<const UserCollation> user_collation_by_rid(uint64_t rid) const;
    std::vector<std::shared_ptr<const UserCollation>> user_collations() const;
    // A new one (its object, `uc->oid` and `uc->id` set; `d` its description);
    // one renamed or moved to another schema; one dropped.
    Expected<void> create_collation(std::shared_ptr<UserCollation> uc, CollationDesc d);
    Expected<void> move_collation(uint64_t rid, std::string_view name, uint64_t schema);
    Expected<void> drop_collation(uint64_t rid);

    // FTS3 (docs/sql-fts-extensions-design.md): text search's objects of the
    // database (lib/ts_objects.hpp; kinds 'p', 't', 'd', 'c'): one of `kind` in
    // `schema` by name, by RID, all of a kind (by RID). A new one (`o->rid` 0:
    // made, its rid and oid set; its owner the creator's for a dictionary and a
    // configuration) or one written anew (its rid's: name, schema, definition);
    // one dropped (its comment too).
    std::shared_ptr<const tsearch::Object> ts_object(char kind, uint64_t schema, std::string_view name) const;
    std::shared_ptr<const tsearch::Object> ts_object_by_rid(uint64_t rid) const;
    std::vector<std::shared_ptr<const tsearch::Object>> ts_objects(char kind) const;
    Expected<void> put_ts_object(std::shared_ptr<tsearch::Object> o);
    Expected<void> drop_ts_object(uint64_t rid);
    // The objects the storage's statements see.
    const tsearch::Objects& ts() const noexcept { return ts_view_; }

    // E1 (docs/sql-fts-extensions-design.md): the built-in extensions turned
    // on in the database, by name (CREATE EXTENSION).
    std::shared_ptr<const Extension> extension(std::string_view name) const;
    std::vector<std::shared_ptr<const Extension>> extensions() const;
    // An extension turned on (`x->oid` set), its version or schema changed, off.
    Expected<void> create_extension(std::shared_ptr<Extension> x);
    Expected<void> update_extension(uint64_t rid, std::string version, uint64_t schema);
    Expected<void> drop_extension(uint64_t rid);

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
    // X1 (docs/sql-fts-extensions-design.md 8): a function's or a procedure's: the
    // path without the session's temporary schema, which is never searched for
    // them (PostgreSQL's; a pg_temp function is called qualified).
    std::vector<uint64_t> function_schema_oids() const;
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
    // The rows a table has in the statement's snapshot: its heap's (clustered
    // tree's) size; a partitioned table's its leaves' sum.
    Expected<int64_t> row_count(const Table& t);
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
    // G11: a materialized view populated (REFRESH) or not (WITH NO DATA).
    Expected<void> set_populated(std::string_view key, bool populated);
    // Every row removed: the table's containers made anew (TRUNCATE).
    Expected<void> truncate(Table& t);
    Expected<void> create_index(Index ix);
    Expected<void> drop_index(std::string_view key);
    // P1c2b: the links of the key `name` of the table `table` (UniqueKey::parent, made_inh, invalid).
    Expected<void> set_key_tree(std::string_view table, std::string_view name, std::string parent, bool made_inh, bool invalid);
    // P1c2a: an index's parent index (its RID; 0: none) and validity.
    Expected<void> set_index_tree(std::string_view key, uint64_t parent, bool valid);
    // P1c4: a foreign key's links (ForeignKey::parent_fk, ref_parts), its object rewritten.
    Expected<void> set_fkey_links(std::string_view key, std::string_view name, std::string parent_fk,
                                  std::vector<std::pair<uint64_t, std::string>> ref_parts);
    // H-R7: ALTER INDEX ... SET | RESET (options): its storage parameters.
    Expected<void> set_index_options(std::string_view key, std::vector<std::pair<std::string, std::string>> opts);
    // G7: roles, by name (the catalog's), and owners. An object's owner is a
    // role's RID, 0 the bootstrap superuser (an object without one); the
    // objects made take the creator's (set_creator, the current user's).
    RoleP role(std::string_view name) const;
    RoleP role_by_rid(uint64_t rid) const;
    std::vector<RoleP> roles() const;
    bool has_roles() const noexcept;
    Expected<uint64_t> create_role(Role r);
    // CL8 (docs/msqld-cluster-design.md, section 5): a joined database's own
    // roles and attributes, read past the cluster (its file's from before it
    // was joined): its roles but the predefined ones with no members stored;
    // the objects' owners (RID, owner's RID); the own roles' and attributes'
    // objects removed (taken into the cluster).
    std::vector<RoleP> own_roles() const;
    std::vector<DbAttrsP> own_db_attrs() const;
    std::vector<std::pair<uint64_t, uint64_t>> owners() const;
    Expected<void> forget_own_roles();
    // Its attributes, members or name anew (its object kept).
    Expected<void> replace_role(Role r);
    Expected<void> drop_role(uint64_t rid);
    // CL3 (docs/msqld-cluster-design.md, C2, C3): the cluster's system
    // database. With one set, this storage's sessions read and write roles
    // there (the functions above keep their signatures); a transaction that
    // writes both commits in two phases (the cluster prepared, this
    // database's commit recording the decision). Set outside a transaction,
    // before the sessions are made; `cluster` a storage of a file store
    // (Storage::open_cluster), this one too.
    Expected<void> set_cluster(const Storage& cluster);
    bool has_cluster() const noexcept;
    // The cluster's system database at `path` (made when there is none); a
    // head in doubt (a crash between C3's steps 1 and 2) kept when
    // `decided(mark)`, else dropped.
    static Expected<std::unique_ptr<Storage>> open_cluster(std::string path, std::function<bool (const UUID&)> decided);
    // Whether this database's last commit recorded `mark` as its two-phase
    // decision (the resolver's question; the mark's high half is the
    // database's OID, database_oid()).
    bool decided(const UUID& mark) const;
    static void set_two_phase_hook(std::function<void (int step)> fn);
    // CL4: see Database's.
    void set_cluster_runner(std::function<void (const std::function<void ()>&)> run);
    Expected<void> set_cluster_superuser(std::string name);
    std::string cluster_superuser() const;
    // CL5: a role's PostgreSQL OID (10: the bootstrap superuser's, RID 0)
    // and the role of one (none: 10, or no role): the cluster's catalog's
    // when there is one (a role's RID is the cluster's object's, not this
    // database's: pg_oid would read another object's).
    uint32_t role_oid(uint64_t rid) const;
    RoleP role_of_oid(uint32_t oid) const;
    size_t role_references(uint64_t rid) const;
    // H-R12: the references to the role in the other databases joined to
    // this one's cluster in this process (their names: their files' stems).
    std::vector<std::pair<std::string, size_t>> joined_role_references(uint64_t rid) const;
    // The bootstrap superuser's name (RID 0): the cluster's; without one the
    // login user's unless a role has that name ("postgres" then; R1).
    std::string bootstrap_name(std::string_view login) const;
    // CL4: the cluster's writer taken for the transaction (DROP ROLE before
    // its checks of references); nothing without a cluster.
    Expected<void> lock_roles();
    // CL5: a database's attributes (nullptr: the defaults), the cluster's
    // when there is one; all of them; set (the defaults: removed).
    DbAttrsP db_attrs(uint32_t datoid) const;
    std::vector<DbAttrsP> all_db_attrs() const;
    Expected<void> set_db_attrs(DbAttrs a);
    // An object's owner and ACL; a database's (db_rid) its attributes'.
    uint64_t owner_of(uint64_t rid) const;
    Expected<void> set_owner(uint64_t rid, uint64_t role);
    // The objects a role owns (their RIDs).
    std::vector<uint64_t> owned_by(uint64_t role) const;
    void set_creator(uint64_t role) noexcept;
    uint64_t creator() const noexcept;
    // An object's kind and name ("table", "t") by its RID; nullopt: none.
    std::optional<std::pair<std::string, std::string>> object_named(uint64_t rid);
    // G7b: an object's privileges (none: its defaults and no column's; RID 1
    // the database's); the objects with ACLs; the default privileges. An
    // object made gets the defaults' ACL of its owner (and schema).
    std::shared_ptr<const Acl> acl_of(uint64_t rid) const;
    Expected<void> set_acl(uint64_t rid, Acl a);
    // G10: COMMENT ON: an object's comment (kind 'o' the object's, key empty;
    // 'c' a column's, key its attnum; 'k' a constraint's, key its name); none
    // or empty: removed. All of them, by object.
    Expected<void> set_comment(uint64_t rid, char kind, std::string key, std::optional<std::string> text);
    std::vector<std::pair<uint64_t, std::shared_ptr<const ObjectComments>>> comments() const;
    std::vector<uint64_t> acl_objects() const;
    const std::vector<DefaultAcl>& default_acls() const;
    Expected<void> set_default_acls(std::vector<DefaultAcl> d);

    // FK1: a foreign key of the table `key` (its object made); one dropped by name.
    Expected<void> create_fkey(std::string_view key, ForeignKey fk);
    Expected<void> drop_fkey(std::string_view key, std::string_view name);
    // F5: a trigger of the table or view `key` made (kept in name order), dropped,
    // replaced (OR REPLACE, ALTER TRIGGER RENAME, ENABLE | DISABLE: its
    // object anew, its PostgreSQL OID kept). The trigger's `oid` is set.
    Expected<void> create_trigger(std::string_view key, Trigger tr, std::string sql);
    Expected<void> drop_trigger(std::string_view key, std::string_view name);
    Expected<void> replace_trigger(std::string_view key, std::string_view name, Trigger tr, std::string sql);
    // G16: the table's policies: made, dropped, replaced (ALTER POLICY's; a rename's).
    Expected<void> create_policy(std::string_view key, Policy pol, std::string sql);
    Expected<void> drop_policy(std::string_view key, std::string_view name);
    Expected<void> replace_policy(std::string_view key, std::string_view name, Policy pol, std::string sql);
    // FK1: the foreign keys that reference the table of RID `parent`: their
    // tables (a pointer into each: the table's fkeys).
    // The foreign keys referencing the table `parent` (P1c4a: not a partition's clones).
    std::vector<std::pair<std::shared_ptr<const Table>, const ForeignKey*>> referencing(uint64_t parent) const;
    // A view; its SQL's relations are qualified by their schemas here, so that
    // it reads what they named when it was made, whatever the search path.
    Expected<void> create_view(View v);
    // P1e: a partition's SQL replaced (its own column options and CHECKs, a
    // renamed column's): its table made again from its parent's, the
    // partitions under it too.
    Expected<void> set_partition_sql(std::string_view key, std::string sql);
    // P1e: the partitions under the table `oid` made again from their
    // parents' (a parent's columns or CHECKs changed); their containers,
    // indexes, triggers kept.
    Expected<void> refresh_partitions(uint64_t oid);
    // CREATE OR REPLACE VIEW's: the view's definition anew, its object (its OID,
    // the views that read it) kept.
    Expected<void> replace_view(std::string_view key, View v);
    // H-R7: a materialized view's query text (a column it reads renamed),
    // its references as they were.
    Expected<void> set_matview_sql(std::string_view key, std::string sql);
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
    // H-R7: its derived UNIQUE indexes (expressions, predicates), in their
    // creation's order: ON CONFLICT's arbiters.
    std::vector<const Index*> derived_unique_indexes(const Table& t);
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
    // `partitions`: a partitioned table's partitions made of it again (P1e).
    Expected<void> redefine(std::string_view key, std::shared_ptr<Table> nt, bool partitions = true);
    // P1d (E3): the table under `key` made the partition (nt->part_parent) or
    // the table `nt` defines (ATTACH and DETACH PARTITION), its object,
    // containers, indexes and rows kept; its rows written again only when
    // their layout changes (its columns in another order, a table clustered
    // by its key becoming a leaf or a leaf becoming one).
    Expected<void> reparent(std::string_view key, std::shared_ptr<Table> nt);
    // P1c4a: the foreign keys of the table `key` and those referencing it
    // renumbered by column name from `old`'s attnums (ATTACH and DETACH
    // number a table's columns again).
    Expected<void> remap_fkeys(std::string_view key, const Table& old);
    Expected<void> reparent_table(std::string_view key, std::shared_ptr<Table> nt);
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
    // H-R7: a NULLS NOT DISTINCT index's: a NULL equal to a NULL.
    Expected<std::vector<int64_t>> lookup_nulls_equal(uint64_t ctr, std::span<const Value> key);
    // The row ids whose leading columns of the index are `eq` and whose next
    // column is within the bounds (nullptr: unbounded; a NULL bound: none).
    Expected<std::vector<int64_t>> lookup(uint64_t ctr, std::span<const Value> eq, const Value* lo, bool lo_strict,
                                          const Value* hi, bool hi_strict);

    // P1e: the leaf a row of the partitioned table `t` is in (its RID's tag).
    Expected<std::shared_ptr<Table>> part_leaf(const Table& t, int64_t rid);

private:
    Expected<void> scan(const Table& t, const std::span<const int64_t>* ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                        const std::vector<uint8_t>* used, uint64_t from = 0);
    Expected<void> scan_parted(const Table& t, const std::span<const int64_t>* ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                               const std::vector<uint8_t>* used, uint64_t from);

    Storage() = default;
    friend class Inspection;
public:
    // Opaque (storage.cpp's): named by its helpers there.
    struct Shared;
    struct StoreHost;   // what the branches of one store share (BR2)
    struct Impl;
private:
    Expected<int64_t> put(Table& t, std::optional<int64_t> rid, const Row& row, const Row* old);
    // CL3: the statement's end with the cluster's writer held; the
    // cluster's session joined for a write (its writer taken); the commit's
    // check of the roles the transaction newly refers to.
    Expected<void> end_statement_local(bool ok, bool wrote);
    Expected<void> end_with_cluster(bool ok, bool wrote);
    Expected<Storage*> cluster_writing();
    // CL4: fn on the cluster's thread (its runner's), the cluster session's
    // writers made that fiber's.
    Expected<void> on_cluster(const std::function<Expected<void> ()>& fn);
    Expected<void> check_new_role_refs();
    std::unique_ptr<Impl> impl_;
    bool explicit_{};
    bool implicit_{};   // the transaction is a server's implicit one (set_implicit)
    bool aborted_{};
    uint64_t version_{1};
public:
    // P1b: the partition trees made at `version_` (partition_tree's cache).
    struct PartTrees {
        uint64_t version{};
        std::unordered_map<uint64_t, std::shared_ptr<const PartTree>> by_oid;
    };
    PartTrees part_trees_;
private:
    mutable std::shared_ptr<void> catalog_cache_;
    StorageTsObjects ts_view_{*this};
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
// `shown`: pg_get_constraintdef's (the referenced table qualified when the
// search path does not find it; else when its schema is not the child's).
std::string fk_definition(const Storage& st, const Table& child, const ForeignKey& fk, bool shown = false);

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
// G10: a comment (COMMENT ON) by PostgreSQL's OIDs (classoid 0: any catalog); a view's columns.
std::optional<std::string> description_of(Storage& st, int64_t objoid, int64_t classoid, int64_t subid, bool shared);
struct View;
std::optional<std::vector<std::string>> view_column_names(Storage& st, const View& v);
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
