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

// Statements (docs/sql-engine-design.md, 6.1): DDL over the catalog, DML over
// the heaps with PostgreSQL's constraint checks, transactions as branches, and
// the prepare/step API. A statement is bound when prepared and bound again
// when the catalog has changed since; a query's rows are produced on its
// first step and handed out one by one.

#include "copy.hpp"
#include <memoria/sql/json.hpp>
#include <memoria/sql/binary_codec.hpp>
#include "engine.hpp"
#include "gin.hpp"
#include "json_ops.hpp"
#include "settings.hpp"

#include <memoria/sql/datetime.hpp>
#include <memoria/sql/parser.hpp>

#include <cctype>
#include <filesystem>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <unistd.h>
#include <sys/stat.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <unordered_set>

namespace memoria::sql {

using namespace ast;

// The database's core, shared by its sessions (docs/msqld-parallelism-design.md,
// P1): the store and catalog, the registry of the live sessions, the
// server-wide switches. Written to its file when the last session lets it go.
struct Core {
    std::unique_ptr<Storage> st;
    // The engine's live sessions (docs/sql-notify-design.md N-1): every session's.
    std::shared_ptr<SessionRegistry> registry = std::make_shared<SessionRegistry>();
    // COPY ... 'file' allowed (Database::allow_server_files).
    bool server_files{};
    // A server's domains (Database::set_server_hooks), set before the sessions.
    std::shared_ptr<const Database::ServerHooks> domains;
    // A database in a file is written when it closes (its transaction, if
    // one is open, rolled back): an error then cannot be reported.
    bool closed{};   // Database::close() wrote it (or reported why not)

    ~Core()
    {
        if (closed || !st || st->path().empty() || !st->dirty()) return;
        if (st->in_transaction()) (void)st->rollback();
        if (auto r = st->save(); !r) {
            std::fprintf(stderr, "memoria sql: %s not written: %s\n", st->path().c_str(), to_string(r.error()).c_str());
        }
    }
};

// A session of the database: its own state over the shared core (P1).
class Engine {
public:
    explicit Engine(std::shared_ptr<Core> c, std::unique_ptr<Storage> own = {})
        : core(std::move(c)), own_st(std::move(own)), st(own_st ? own_st : core->st) {}

    std::shared_ptr<Core> core;
    // The session's storage: the core's for the database's first session,
    // its own (Storage::session(), over the same store) for the others.
    std::unique_ptr<Storage> own_st;
    std::unique_ptr<Storage>& st;
    std::map<std::string, std::string> settings;   // SET's, by lower-case name (settings.hpp)
    // `settings` changed since the session's entry took its user and
    // application_name from them (pg_stat_activity; kept off each statement's cost).
    bool identity_stale{true};
    std::shared_ptr<Cursors> cursors;              // the session's (S3): null until a DECLARE
    std::shared_ptr<NamedStatements> prepared;     // the session's: null until a PREPARE
    std::shared_ptr<SessionEntry> session;         // the session's entry in `registry` (null: none yet)
    std::shared_ptr<SessionRegistry>& registry{core->registry};
    // The transaction's NOTIFYs (deduplicated) and LISTEN ('l') / UNLISTEN ('u';
    // channel empty: *) operations, and their counts at each savepoint (N-2).
    std::vector<std::pair<std::string, std::string>> notes;
    std::set<std::pair<std::string, std::string>> note_set;
    std::vector<std::pair<char, std::string>> listens;
    std::vector<std::pair<size_t, size_t>> sp_notify;
    // Each savepoint's first cursor number: ROLLBACK TO closes the cursors
    // declared after it (PostgreSQL's).
    std::vector<uint64_t> sp_cursors;
    // COPY FREEZE's rule (copyfrom.c): the subtransactions' numbers, the
    // transaction's own (`top_sub`) and each savepoint's, unique; the tables
    // (by OID) created or truncated in the transaction, with the number of the
    // subtransaction that did it, kept apart as PostgreSQL's rd_createSubid
    // and rd_newRelfilelocatorSubid (a released one's work is its parent's).
    uint64_t sub_seq{1};
    uint64_t top_sub{1};
    std::vector<uint64_t> sp_sub;
    std::map<uint64_t, uint64_t> created_in, truncated_in;
    uint64_t current_sub() const noexcept { return sp_sub.empty() ? top_sub : sp_sub.back(); }

    // SET in a transaction is undone by its ROLLBACK, and by ROLLBACK TO a
    // savepoint before it (PostgreSQL's; review Q-R5): the settings at BEGIN
    // and at each savepoint, as Storage keeps the search path's.
    using SettingsMap = std::map<std::string, std::string>;
    SettingsMap txn_settings;
    // A savepoint's: its name, the settings, SET LOCAL's bookkeeping (Q-R27:
    // ROLLBACK TO left a later SET's erasure of it, the SET LOCAL kept for good).
    struct SpSettings {
        std::string name;
        SettingsMap settings;
        std::map<std::string, std::optional<std::string>> local_saved;
        std::optional<std::vector<std::string>> local_search_path;
    };
    std::vector<SpSettings> sp_settings;
    // SET LOCAL's: the settings it changed as before it (nullopt: unset), put back
    // at the transaction's end (a ROLLBACK's txn_settings do it anyway), or at
    // the statement's or the implicit block's end outside a transaction.
    std::map<std::string, std::optional<std::string>> local_saved;
    std::optional<std::vector<std::string>> local_search_path;
    // Database::set_implicit_block: a server's implicit block of statements
    // run without its transaction lock (warn: SET LOCAL's WARNING given there too).
    bool implicit_block{}, implicit_warn{};
    // A query has run in the transaction (PostgreSQL's first snapshot): its
    // modes are fixed (SET TRANSACTION after it is 25001).
    bool txn_queried{};
    // CHECKPOINT in a transaction block: the file written at its end, with
    // what it committed (PostgreSQL's CHECKPOINT runs in a block; Q-R5).
    bool checkpoint_pending{};
    // now() in a transaction: its clock, the same for its statements
    // (PostgreSQL's transaction start; Q-R35: each statement read its own).
    int64_t txn_now{INT64_MIN};
    // Stops a running statement (docs/sql-interrupt.md).
    std::shared_ptr<Interrupt> interrupt = std::make_shared<Interrupt>();
    bool& server_files{core->server_files};
    bool& closed{core->closed};
    std::shared_ptr<const Database::ServerHooks>& domains{core->domains};
};

struct Prepared {
    bool writes_sequences{};   // a SELECT that calls nextval or setval (it writes)
    // Not owned (a statement's session is kept by its Statement, a named
    // one's or a cursor's by the session itself).
    Engine* engine{};
    int float_digits{1};   // the session's extra_float_digits when it ran (F66)
    StmtP stmt;
    std::string text;

    // Bound
    bool describing{};          // a DML statement bound to describe it, not run
    bool described{true};       // its parameters' types and columns known (a DML statement's: on demand)
    // Its result's types fixed at its first bind (SQL PREPARE's, a protocol
    // Parse's: a client holds their description): a re-plan that changes
    // them is 0A000 (Q-R16).
    bool fixed_shape{};
    std::vector<SqlType> shape;
    std::vector<std::string> shape_names;   // the columns' names too (equalTupleDescs': Q-R38)
    uint64_t version{};
    TextPool plan_pool;
    std::vector<SqlType> param_types;
    // The parameters' types given at prepare (a protocol's Parse; unknown: to
    // be inferred); param_types starts from them at each bind.
    std::vector<SqlType> declared;
    PlanP plan;
    std::vector<std::string> names;
    std::vector<SqlType> types;
    std::vector<Notice> notices;   // the last run's (S2)
    std::string tag_override;      // a run's tag other than its statement's (a skipped CREATE TABLE AS)

    std::vector<Value> params;
    TextPool param_pool;

    // A run
    bool executed{};
    TextPool run_pool;
    Rows rows;                  // a query's result (6.3)
    size_t next{};
    Row current;
    int64_t changes{};
    std::string tag;            // PostgreSQL's command tag of the last run

    // The JIT (9.1, J5): the executions of the bound plan, whether compiled.
    uint32_t runs{};
    bool jit_tried{};

    // EXECUTE's: the prepared statement it runs and its parameters' expressions.
    std::shared_ptr<Prepared> exec_target;
    std::vector<BExprP> exec_args;

    // COPY's (docs/sql-copy-design.md): its options, streams, the statement
    // whose rows COPY TO writes, its columns' names.
    CopyOptions copy_opts;
    CopyStreams copy_io;
    std::shared_ptr<Prepared> copy_inner;
    std::vector<std::string> copy_names;
};

// A session's prepared statements: PREPARE's and a server's named ones (a
// protocol's Parse), one namespace, PostgreSQL's.
struct NamedStatement {
    std::shared_ptr<Prepared> p;
    bool from_sql{};
};
struct NamedStatements {
    std::map<std::string, NamedStatement, std::less<>> by_name;
};

std::string expr_text(const ast::Expr& e);   // catalog_relations.cpp

// Another Database's insides (a server's databases' sessions, D5).
struct DatabaseAccess {
    static SessionRegistry& registry(const Database& d) { return *d.e_->registry; }
    // pg_database_size's: its file's bytes; 0 in memory (A-R9).
    static int64_t disk_size(const Database& d)
    {
        std::error_code ec;
        const auto& path = d.e_->st->path();
        const auto n = path.empty() ? 0 : std::filesystem::file_size(path, ec);
        return ec ? 0 : int64_t(n);
    }
};

namespace {

// PostgreSQL's makeObjectName: name1_name2_label within NAMEDATALEN - 1
// bytes, the longer of the names cut first, at a character's start (Q-R37:
// generated names past 63 bytes could not be typed: identifiers are cut).
std::string object_name(std::string_view name1, std::string_view name2, std::string_view label)
{
    size_t overhead = (name2.empty() ? 0 : 1) + (label.empty() ? 0 : label.size() + 1);
    const size_t avail = overhead < 63 ? 63 - overhead : 0;
    size_t n1 = name1.size(), n2 = name2.size();
    while (n1 + n2 > avail) {
        if (n1 > n2) n1--;
        else n2--;
    }
    auto clip = [](std::string_view s, size_t n) {
        while (n > 0 && n < s.size() && (uint8_t(s[n]) & 0xC0) == 0x80) n--;
        return s.substr(0, n);
    };
    std::string r(clip(name1, n1));
    if (!name2.empty()) r += "_" + std::string(clip(name2, n2));
    if (!label.empty()) r += "_" + std::string(label);
    return r;
}

// ChooseRelationName/ChooseConstraintName's: the label numbered (key1, key2,
// ...) until `taken` refuses no more.
template <typename Taken>
std::string choose_name(std::string_view name1, std::string_view name2, std::string_view label, Taken&& taken)
{
    std::string r = object_name(name1, name2, label);
    for (int n = 1; taken(r); n++) r = object_name(name1, name2, std::string(label) + std::to_string(n));
    return r;
}


// The rows of the tables a plan scans, as their row ids estimate them (a
// read by an index few: none counted).
int64_t scanned(const Plan& p)
{
    int64_t n = p.kind == PK::scan && p.table && !p.index ? p.table->size_hint - 1 : 0;
    if (p.in) n += scanned(*p.in);
    if (p.in2) n += scanned(*p.in2);
    return n;
}

const JitMode the_jit_mode = jit_mode_from_env();

}

// ---- the declared table

// A table's column of the type: any but a record or a reg type (arrays are
// stored as their bytes; docs/sql-testing-plan.md, F10). An anonymous record
// is PostgreSQL's pseudo-type, its array too (Q-R28: a record[] column made by
// CREATE TABLE AS was stored, and the store did not open again: its type's
// name, "record[]", is no type).
Expected<void> storable(const std::string& col, SqlType type)
{
    if (type.id == TypeId::record || (type.id == TypeId::array && type.elem == TypeId::record)) {
        return sql_error("42P16", std::format("column \"{}\" has pseudo-type {}", col, type.id == TypeId::record ? "record" : "record[]"));
    }
    if (is_reg(type.id)) {
        return sql_error("0A000", std::format("column \"{}\": a table's column of type {} is not supported yet", col, type_name(type)));
    }
    return {};
}

// A key's or an index's columns: not of an array type (a key's bytes order
// arrays by their encoding, not as PostgreSQL's).
Expected<void> keyable(const Table& t, const std::vector<int>& cols)
{
    for (int c: cols) {
        const auto& col = t.cols[size_t(c)];
        if (col.type.id == TypeId::json || col.type.id == TypeId::jsonpath) {
            // No btree operator class, as PostgreSQL's.
            return sql_error_detail_hint("42704", std::format("data type {} has no default operator class for access method \"btree\"",
                                                                     col.type.id == TypeId::json ? "json" : "jsonpath"), {},
                                         "You must specify an operator class for the index or define a default operator class for the data type.");
        }
    }
    return {};
}

// A CHECK reads only its table's columns: their qualifiers (the table's
// name when it was written) dropped once it is bound, so a rename of the
// table leaves it readable (Q-R7).
void unqualify_checks(Table& t)
{
    auto strip = [](this auto& self, const ast::ExprP& e) -> ast::ExprP {
        if (!e) return e;
        auto c = std::make_shared<ast::Expr>(*e);
        if (c->kind == ast::EK::column) c->qual.clear();
        for (auto& a: c->args) a = self(a);
        c->else_ = self(c->else_);
        return c;
    };
    for (auto& c: t.checks) c.expr = strip(c.expr);
}

// PostgreSQL's MaxHeapAttributeNumber, INDEX_MAX_KEYS (54011; Q-R8: a row
// keeps its column count in 16 bits, and 65537 columns read back NULLs).
constexpr size_t MaxColumns = 1600;
constexpr size_t MaxIndexColumns = 32;

// DEFAULT NULL (or a NULL cast): no default, PostgreSQL's (Q-R19: atthasdef
// was true, information_schema's column_default 'NULL').
ast::ExprP default_of(const ast::ExprP& e)
{
    const ast::Expr* x = e.get();
    while (x && x->kind == ast::EK::cast && !x->args.empty()) x = x->args[0].get();
    if (x && x->kind == ast::EK::literal && x->lit == ast::Lit::null) return nullptr;
    return e;
}

// CREATE TABLE ... (LIKE source [INCLUDING ...]) (F79): the statement as the
// columns, defaults, checks and keys written out, so the table's SQL (what a
// load reads again) does not depend on the source.
Expected<StmtP> expand_like(Storage& st, const Stmt& s)
{
    std::vector<std::string> elems;
    // An identity column's clause (SQ3): its options written again.
    auto identity_text = [](char kind, const std::string& opts) {
        return std::format(" GENERATED {} AS IDENTITY{}", kind == 'a' ? "ALWAYS" : "BY DEFAULT", opts.empty() ? "" : " (" + opts + ")");
    };
    auto own = [&](const ast::ColumnDef& c) -> Expected<void> {
        LOGOS_TRY(auto type, type_named(c.type));
        std::string opts;
        for (const auto& o: c.identity_opts) opts += (opts.empty() ? "" : " ") + seq_opt_text(o);
        elems.push_back(std::format("{} {}{}{}{}", sql_ident(c.name), type_name(type), c.not_null ? " NOT NULL" : "",
                                    c.default_ ? " DEFAULT " + expr_text(*c.default_) : "",
                                    c.identity ? identity_text(c.identity, opts) : ""));
        return {};
    };
    auto like = [&](const ast::TableLike& l) -> Expected<void> {
        if (!l.bad_option.empty()) {
            return sql_error_at("42601", std::format("syntax error at or near \"{}\"", l.bad_option), l.bad_pos);
        }
        const auto key = st.resolve(l.schema, l.name);
        auto t = st.table(key);
        if (!t) {
            if (st.view(key)) return sql_error("0A000", std::format("LIKE of a view (\"{}\") is not supported", l.name));
            return sql_error_at("42P01", std::format("relation \"{}\" does not exist", Storage::shown(l.schema, l.name)), l.pos);
        }
        for (size_t i = 0; i < t->cols.size(); i++) {
            const auto& c = t->cols[i];
            // An identity column: its kind and its sequence's options with
            // INCLUDING IDENTITY (a new sequence), its default never (SQ3).
            std::string identity;
            if (c.identity && (l.including & ast::LikeIdentity)) {
                for (const auto& q: st.contents().sequences) {
                    if (q->identity && q->owner == t->oid && q->owner_col == attnum_of(*t, i)) identity = identity_text(c.identity, sequence_options(*q));
                }
            }
            elems.push_back(std::format("{} {}{}{}{}", sql_ident(c.name), type_name(c.type), c.not_null ? " NOT NULL" : "",
                                        (l.including & ast::LikeDefaults) && c.default_ && !c.identity ? " DEFAULT " + expr_text(*c.default_) : "",
                                        identity));
        }
        if (l.including & ast::LikeConstraints) {
            for (const auto& c: t->checks) elems.push_back(std::format("CONSTRAINT {} CHECK ({})", sql_ident(c.name), expr_text(*c.expr)));
        }
        if (l.including & ast::LikeIndexes) {
            for (const auto& u: t->uniques) {
                // A CREATE UNIQUE INDEX's is copied as an index, named as
                // CREATE INDEX names it (Q-R30: a UNIQUE constraint, t_b_key).
                if (std::ranges::any_of(st.contents().indexes, [&](const Index* ix) { return ix->table == key && ix->name == u.name; })) continue;
                std::string cols;
                for (int i: u.cols) cols += (cols.empty() ? "" : ", ") + sql_ident(t->cols[size_t(i)].name);
                elems.push_back(std::format("{} ({})", u.primary ? "PRIMARY KEY" : "UNIQUE", cols));
            }
        }
        return {};
    };
    for (size_t i = 0; i <= s.columns.size(); i++) {
        for (const auto& l: s.likes) {
            if (l.at == i) {
                LOGOS_TRY_VOID(like(l));
            }
        }
        if (i < s.columns.size()) {
            LOGOS_TRY_VOID(own(s.columns[i]));
        }
    }
    for (size_t k = 0; k < s.unique_keys.size(); k++) {
        std::string cols;
        for (const auto& c: s.unique_keys[k]) cols += (cols.empty() ? "" : ", ") + sql_ident(c);
        const std::string name = k < s.key_names.size() && !s.key_names[k].empty() ? "CONSTRAINT " + sql_ident(s.key_names[k]) + " " : "";
        elems.push_back(std::format("{}{} ({})", name, s.has_pk && k == 0 ? "PRIMARY KEY" : "UNIQUE", cols));
    }
    for (const auto& c: s.checks) {
        elems.push_back(std::format("{}CHECK ({})", c.name.empty() ? "" : "CONSTRAINT " + sql_ident(c.name) + " ", expr_text(*c.expr)));
    }
    std::string sql = "CREATE TABLE " + sql_ident(s.name) + " (";
    for (size_t i = 0; i < elems.size(); i++) sql += (i ? ", " : "") + elems[i];
    sql += ")";
    LOGOS_TRY(auto parsed, parse_sql(sql));
    if (parsed.size() != 1 || parsed[0]->kind != SK::create_table) {
        return sql_error("XX000", std::format("CREATE TABLE ... LIKE written out wrongly: {}", sql));
    }
    auto r = parsed[0];
    r->text = sql;
    r->schema = s.schema;
    r->temp = s.temp;
    r->on_commit = s.on_commit;
    r->if_not_exists = s.if_not_exists;
    r->name_pos = s.name_pos;
    r->multiple_pk = r->multiple_pk || s.multiple_pk;
    return r;
}

// An identity column's int2, int4 or int8 (SQ3).
static bool is_identity_type(TypeId id) noexcept
{
    return id == TypeId::int2 || id == TypeId::int4 || id == TypeId::int8;
}

// A column's GENERATED ... AS IDENTITY (SQ3): its kind, NOT NULL; its default
// is its sequence's (made by the statement's run, a load's link).
static Expected<void> identity_column(Column& col, const ast::ColumnDef& c, std::string_view table, bool serial)
{
    if (!c.identity) return {};
    if (serial || c.default_) {
        return sql_error("42601", std::format("both default and identity specified for column \"{}\" of table \"{}\"", c.name, table));
    }
    if (!is_identity_type(col.type.id)) return sql_error("22023", "identity column type must be smallint, integer, or bigint");
    col.identity = c.identity;
    col.not_null = true;
    return {};
}

Expected<std::shared_ptr<Table>> table_of(const Stmt& s)
{
    if (s.columns.size() > MaxColumns) {
        return sql_error("54011", std::format("tables can have at most {} columns", MaxColumns));
    }
    auto t = std::make_shared<Table>();
    t->name = s.name;
    t->sql = s.text;
    for (const auto& c: s.columns) {
        if (t->find(c.name) >= 0) {
            return sql_error("42701", std::format("column \"{}\" specified more than once", c.name));
        }
        // serial: its integer, NOT NULL; its default nextval of the sequence
        // the CREATE makes (a load: the sequence's link, SQ2).
        const auto serial = serial_type(c.type.name);
        if (serial && c.default_) {
            return sql_error("42601", std::format("multiple default values specified for column \"{}\" of table \"{}\"", c.name, s.name));
        }
        LOGOS_TRY(auto type, serial ? Expected<SqlType>(SqlType{*serial}) : type_named(c.type));
        LOGOS_TRY_VOID(storable(c.name, type));
        Column col;
        col.name = c.name;
        col.type = type;
        col.not_null = c.not_null || c.primary || serial;
        col.default_ = default_of(c.default_);
        LOGOS_TRY_VOID(identity_column(col, c, s.name, bool(serial)));
        t->cols.push_back(std::move(col));
    }
    if (s.multiple_pk) {
        return sql_error("42P16", std::format("multiple primary keys for table \"{}\" are not allowed", s.name));
    }
    for (size_t k = 0; k < s.unique_keys.size(); k++) {
        UniqueKey u;
        const bool pk = s.has_pk && k == 0;
        std::string name;   // the columns' names, joined by _
        for (const auto& c: s.unique_keys[k]) {
            const int i = t->find(c);
            if (i < 0) {
                return sql_error("42703", std::format("column \"{}\" named in key does not exist", c));
            }
            u.cols.push_back(i);
            if (pk) t->cols[size_t(i)].not_null = true;
            name += (name.empty() ? "" : "_") + c;
        }
        if (u.cols.size() > MaxIndexColumns) {
            return sql_error("54011", std::format("cannot use more than {} columns in an index", MaxIndexColumns));
        }
        LOGOS_TRY_VOID(keyable(*t, u.cols));
        u.primary = pk;
        auto in_table = [&](const std::string& n) {
            return std::ranges::any_of(t->uniques, [&](const UniqueKey& x) { return x.name == n; });
        };
        if (k < s.key_names.size() && !s.key_names[k].empty()) {
            u.name = s.key_names[k];
            if (in_table(u.name)) {
                return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", u.name, s.name));
            }
        }
        else {
            // Numbered past the table's own keys' names (from its SQL alone:
            // the same at each load).
            u.name = choose_name(s.name, pk ? std::string_view{} : std::string_view(name), pk ? "pkey" : "key",
                                 [&](const std::string& n) { return in_table(n) || n == s.name; });
        }
        t->uniques.push_back(std::move(u));
    }
    // CHECK constraints: an unnamed one is <table>_<column>_check when it
    // reads one column, else <table>_check, numbered when taken (PostgreSQL's
    // ChooseConstraintName).
    auto taken = [&](const std::string& n) {
        for (const auto& c: t->checks) {
            if (c.name == n) return true;
        }
        for (const auto& u: t->uniques) {
            if (u.name == n) return true;
        }
        return false;
    };
    for (const auto& c: s.checks) {
        std::string name = c.name;
        if (!name.empty() && taken(name)) {
            return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", name, s.name));
        }
        if (name.empty()) {
            std::vector<std::string> cols;
            auto walk = [&](this auto& self, const ast::Expr& e) -> void {
                if (e.kind == ast::EK::column && t->find(e.text) >= 0
                    && std::find(cols.begin(), cols.end(), e.text) == cols.end()) {
                    cols.push_back(e.text);
                }
                for (const auto& a: e.args) {
                    if (a) self(*a);
                }
                if (e.else_) self(*e.else_);
            };
            walk(*c.expr);
            name = choose_name(s.name, cols.size() == 1 ? std::string_view(cols[0]) : std::string_view{}, "check", taken);
        }
        t->checks.push_back(Table::Check{name, c.expr});
    }
    number_columns(*t);
    return t;
}

namespace {

ast::ExprP clone_expr(const ast::ExprP& e)
{
    if (!e) return e;
    auto c = std::make_shared<ast::Expr>(*e);
    for (auto& a: c->args) a = clone_expr(a);
    c->else_ = clone_expr(c->else_);
    return c;
}

bool reads_column(const ast::Expr& e, std::string_view col)
{
    if (e.kind == ast::EK::column && e.text == col) return true;
    for (const auto& a: e.args) {
        if (a && reads_column(*a, col)) return true;
    }
    return e.else_ && reads_column(*e.else_, col);
}

void rename_column(ast::Expr& e, std::string_view from, const std::string& to)
{
    if (e.kind == ast::EK::column && e.text == from) e.text = to;
    for (auto& a: e.args) {
        if (a) rename_column(*a, from, to);
    }
    if (e.else_) rename_column(*e.else_, from, to);
}

}

// statement_timeout's text: a number with an optional unit (ms by default),
// PostgreSQL's (us, ms, s, min, h, d); 0 or not a duration: none.
std::chrono::milliseconds timeout_of(std::string_view t)
{
    double n = 0;
    auto [q, ec] = std::from_chars(t.data(), t.data() + t.size(), n);
    if (ec != std::errc{} || !(n > 0)) return std::chrono::milliseconds(0);
    std::string_view unit(q, size_t(t.data() + t.size() - q));
    while (!unit.empty() && unit[0] == ' ') unit.remove_prefix(1);
    double ms = n;
    if (unit == "us") ms = n / 1000;
    else if (unit == "ms" || unit.empty()) ms = n;
    else if (unit == "s") ms = n * 1000;
    else if (unit == "min") ms = n * 60000;
    else if (unit == "h") ms = n * 3600000;
    else if (unit == "d") ms = n * 86400000;
    else return std::chrono::milliseconds(0);
    return std::chrono::milliseconds(int64_t(std::min(std::ceil(ms), 2147483647.0)));
}

Expected<void> apply_alter(Table& t, const Stmt& s)
{
    // The checks copied: the table this one replaces keeps its own.
    for (auto& c: t.checks) c.expr = clone_expr(c.expr);
    if (s.alter_op == "add") {
        const auto& c = s.columns.at(0);
        if (t.find(c.name) >= 0) {
            return sql_error("42701", std::format("column \"{}\" of relation \"{}\" already exists", c.name, t.name));
        }
        if (!s.unique_keys.empty()) {
            return sql_error("0A000", "ADD COLUMN with PRIMARY KEY or UNIQUE is not supported: add the column, then CREATE UNIQUE INDEX");
        }
        const auto serial = serial_type(c.type.name);
        if (serial && c.default_) {
            return sql_error("42601", std::format("multiple default values specified for column \"{}\" of table \"{}\"", c.name, t.name));
        }
        LOGOS_TRY(auto type, serial ? Expected<SqlType>(SqlType{*serial}) : type_named(c.type));
        LOGOS_TRY_VOID(storable(c.name, type));
        if (t.cols.size() >= MaxColumns) {
            return sql_error("54011", std::format("tables can have at most {} columns", MaxColumns));
        }
        Column col;
        col.name = c.name;
        col.type = type;
        col.not_null = c.not_null || serial;
        col.default_ = default_of(c.default_);
        LOGOS_TRY_VOID(identity_column(col, c, t.name, bool(serial)));
        number_columns(t);
        if (size_t(t.natts) >= MaxColumns) {
            // PostgreSQL's: the dropped columns count (their attnums are not reused).
            return sql_error("54011", std::format("tables can have at most {} columns", MaxColumns));
        }
        col.attnum = int16_t(t.natts + 1);
        t.natts = col.attnum;
        t.cols.push_back(std::move(col));
        auto taken = [&](const std::string& n) {
            return std::ranges::any_of(t.checks, [&](const Table::Check& x) { return x.name == n; })
                || std::ranges::any_of(t.uniques, [&](const UniqueKey& x) { return x.name == n; });
        };
        for (const auto& k: s.checks) {
            std::string name = k.name;
            if (!name.empty() && taken(name)) {
                return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", name, t.name));
            }
            if (name.empty()) {
                name = choose_name(t.name, c.name, "check", taken);
            }
            t.checks.push_back(Table::Check{name, k.expr});
        }
    }
    else if (s.alter_op == "drop") {
        const int i = t.find(s.column);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", s.column, t.name));
        }
        t.cols.erase(t.cols.begin() + i);
        // Its keys and checks go with it (PostgreSQL's); the later columns move up.
        std::erase_if(t.uniques, [&](const UniqueKey& u) { return std::ranges::find(u.cols, i) != u.cols.end(); });
        for (auto& u: t.uniques) {
            for (auto& c: u.cols) {
                if (c > i) c--;
            }
        }
        std::erase_if(t.checks, [&](const Table::Check& c) { return reads_column(*c.expr, s.column); });
    }
    else if (s.alter_op == "default") {
        const int i = t.find(s.column);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", s.column, t.name));
        }
        if (t.cols[size_t(i)].identity) {
            return sql_error_detail_hint("42601", std::format("column \"{}\" of relation \"{}\" is an identity column", s.column, t.name), "",
                                         s.default_ ? "" : "Use ALTER TABLE ... ALTER COLUMN ... DROP IDENTITY instead.");
        }
        t.cols[size_t(i)].default_ = default_of(s.default_);
    }
    else if (s.alter_op.starts_with("identity_")) {
        // SQ3: the column's kind; its sequence is the caller's (the
        // statement's run), its default the sequence's.
        const int i = t.find(s.column);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", s.column, t.name));
        }
        auto& col = t.cols[size_t(i)];
        if (s.alter_op == "identity_add") {
            if (!is_identity_type(col.type.id)) return sql_error("22023", "identity column type must be smallint, integer, or bigint");
            if (!col.not_null) {
                return sql_error("55000", std::format("column \"{}\" of relation \"{}\" must be declared NOT NULL before identity can be added",
                                                      col.name, t.name));
            }
            if (col.identity) return sql_error("55000", std::format("column \"{}\" of relation \"{}\" is already an identity column", col.name, t.name));
            if (col.default_) return sql_error("55000", std::format("column \"{}\" of relation \"{}\" already has a default value", col.name, t.name));
            col.identity = s.identity;
        }
        else {
            if (!col.identity) return sql_error("55000", std::format("column \"{}\" of relation \"{}\" is not an identity column", col.name, t.name));
            if (s.alter_op == "identity_drop") {
                col.identity = 0;
                col.default_ = nullptr;
            }
            else if (s.identity) {
                col.identity = s.identity;
            }
        }
    }
    else {
        const int i = t.find(s.column);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" does not exist", s.column));
        }
        if (t.find(s.target) >= 0) {
            return sql_error("42701", std::format("column \"{}\" of relation \"{}\" already exists", s.target, t.name));
        }
        t.cols[size_t(i)].name = s.target;
        for (auto& c: t.checks) rename_column(*c.expr, s.column, s.target);
    }
    t.sql += ";\n" + s.text;
    return {};
}

namespace {

// A relation of that name in the schema (relations share one namespace a schema).
Unexpected no_foreign_keys()
{
    return sql_error("0A000", "foreign keys (REFERENCES) are not supported yet");
}

bool name_taken(const Storage& st, uint64_t schema, std::string_view name)
{
    const auto key = rel_key(schema, name);
    return st.table(key) || st.view(key) || st.index(key) || st.sequence(key) || st.external(key) || st.key_named(schema, name);
}

std::string index_name(const Table& t, const std::vector<std::string>& cols, const Storage& st)
{
    std::string joined;
    for (const auto& c: cols) joined += (joined.empty() ? "" : "_") + c;
    return choose_name(t.name, joined, "idx", [&](const std::string& n) { return name_taken(st, t.schema, n); });
}

// Unique keys: the key's values of a row, or none when a value is NULL.
std::optional<Row> key_of(const UniqueKey& u, RowRef row)
{
    Row k;
    for (int c: u.cols) {
        if (row[size_t(c)].null) return std::nullopt;
        k.push_back(row[size_t(c)]);
    }
    return k;
}

std::string key_text(const Table& t, const UniqueKey& u, const Row& row)
{
    std::string cols, vals;
    for (size_t i = 0; i < u.cols.size(); i++) {
        cols += (i ? ", " : "") + t.cols[size_t(u.cols[i])].name;
        vals += (i ? ", " : "") + format(row[size_t(u.cols[i])]).value_or("null");
    }
    return std::format("Key ({})=({}) already exists.", cols, vals);
}

Unexpected duplicate(const Table& t, const UniqueKey& u, const Row& row)
{
    return sql_error_detail("23505", std::format("duplicate key value violates unique constraint \"{}\"", u.name),
                            key_text(t, u, row));
}

// PostgreSQL's DETAIL of a row refused by a constraint.
std::string failing_row(const Row& row)
{
    std::string r = "Failing row contains (";
    for (size_t i = 0; i < row.size(); i++) r += (i ? ", " : "") + format(row[i]).value_or("null");
    return r + ").";
}

// A unique key's values of the statement's rows (6.3).
// A new row's constraints, PostgreSQL's ExecConstraints: NOT NULL, then CHECK
// (NULL passes).
Expected<void> check_row(const Table& t, const Row& row, const Binder::Checks& checks, Ctx& ctx)
{
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (row[i].null && t.cols[i].not_null) {
            return sql_error_detail("23502", std::format("null value in column \"{}\" of relation \"{}\" violates not-null constraint",
                                                         t.cols[i].name, t.name),
                                    failing_row(row));
        }
    }
    for (const auto& [name, e]: checks) {
        LOGOS_TRY(auto v, eval(*e, row, ctx));
        if (!v.null && !v.b) {
            return sql_error_detail("23514", std::format("new row for relation \"{}\" violates check constraint \"{}\"", t.name, name),
                                    failing_row(row));
        }
    }
    return {};
}

RowSet key_set(const Table& t, const UniqueKey& u)
{
    std::vector<SqlType> types;
    for (int c: u.cols) types.push_back(t.cols[size_t(c)].type);
    return RowSet(types);
}

std::vector<SqlType> types_of(const Table& t)
{
    std::vector<SqlType> r;
    for (const auto& c: t.cols) r.push_back(c.type);
    return r;
}

}

// ---- statements

namespace {

Expected<void> run_insert(Prepared& p, Ctx& ctx);
void describe_dml(Prepared& p);
Expected<void> run_update_delete(Prepared& p, Ctx& ctx);

std::string lower_ascii(std::string_view s)
{
    std::string r(s);
    for (auto& c: r) c = char(std::tolower(uint8_t(c)));
    return r;
}

// The session's settings (settings.hpp): search_path the storage's, the
// others the engine's texts.
Expected<std::string> show_setting(const Engine& e, std::string_view name)
{
    if (lower_ascii(name) == "search_path") {
        // PostgreSQL's text of the list: its names quoted where they must be.
        std::string text;
        for (const auto& n: e.st->search_path()) {
            text += (text.empty() ? "" : ", ") + sql_ident(n);
        }
        return text;
    }
    const ParamDef* def = find_param(name);
    if (!def) {
        return sql_error("42704", std::format("unrecognized configuration parameter \"{}\"", name));
    }
    const auto key = lower_ascii(def->name);
    auto it = e.settings.find(key);
    if (it != e.settings.end()) return it->second;
    // A transaction's mode not set: its default_ parameter's (Q-R27).
    if (key.starts_with("transaction_")) {
        if (auto d = e.settings.find("default_" + key); d != e.settings.end()) return d->second;
    }
    return std::string(def->value);
}

// A transaction's mode changed in it: PostgreSQL's checks (check_transaction_
// read_only, _isolation, _deferrable; review Q-R5). `value`: the new one.
Expected<void> check_transaction_mode(Engine& e, std::string_view key, std::string_view value)
{
    if (!e.st->in_transaction()) return {};
    auto current = [&](std::string_view k, std::string_view def) {
        auto it = e.settings.find(std::string(k));
        return it != e.settings.end() ? it->second : std::string(def);
    };
    const bool sub = !e.sp_settings.empty();
    if (key == "transaction_read_only") {
        if (current(key, "off") == "on" && value == "off") {
            if (sub) return sql_error("25001", "cannot set transaction read-write mode inside a read-only transaction");
            if (e.txn_queried) return sql_error("25001", "transaction read-write mode must be set before any query");
        }
    }
    else if (key == "transaction_isolation") {
        if (current(key, "serializable") != value) {
            if (e.txn_queried) return sql_error("25001", "SET TRANSACTION ISOLATION LEVEL must be called before any query");
            if (sub) return sql_error("25001", "SET TRANSACTION ISOLATION LEVEL must not be called in a subtransaction");
        }
    }
    else if (key == "transaction_deferrable") {
        if (sub) return sql_error("25001", "SET TRANSACTION [NOT] DEFERRABLE cannot be called within a subtransaction");
        if (e.txn_queried) return sql_error("25001", "SET TRANSACTION [NOT] DEFERRABLE must be called before any query");
    }
    return {};
}

// SET name = values; RESET name (no values).
Expected<void> set_text(Engine& e, std::string_view name, std::string_view value);

Expected<void> set_setting(Engine& e, std::string_view name, const std::vector<std::string>& values)
{
    if (values.empty() && e.session) {
        // A startup's value is the session's default.
        const ParamDef* d = lower_ascii(name) == "search_path" ? nullptr : find_param(name);
        const auto k = d ? lower_ascii(d->name) : lower_ascii(name);
        if (auto it = e.session->reset_values.find(k); it != e.session->reset_values.end()) {
            const std::string v = it->second;
            return set_text(e, name, v);
        }
    }
    if (lower_ascii(name) == "search_path") {
        e.st->set_search_path(values.empty() ? std::vector<std::string>{"$user", "public"} : values);
        return {};
    }
    const ParamDef* def = find_param(name);
    if (!def) {
        return sql_error("42704", std::format("unrecognized configuration parameter \"{}\"", name));
    }
    const auto key = lower_ascii(def->name);
    if (values.empty()) {
        if (def->kind == ParamDef::Kind::fixed) {
            return sql_error("55P02", std::format("parameter \"{}\" cannot be changed", def->name));
        }
        // GUC_NO_RESET (Q-R27: taken).
        if (key == "transaction_isolation" || key == "transaction_read_only" || key == "transaction_deferrable") {
            return sql_error("0A000", std::format("parameter \"{}\" cannot be reset", def->name));
        }
        e.settings.erase(key);
        e.identity_stale = true;
        if (key == "session_authorization") e.st->user_changed();
        return {};
    }
    // A list only for a list's parameter (Q-R27: `SET application_name = a, b`).
    if (values.size() > 1 && key != "datestyle") {
        return sql_error("42601", std::format("SET {} takes only one argument", def->name));
    }
    std::string text;
    for (const auto& v: values) text += (text.empty() ? "" : ", ") + v;
    LOGOS_TRY(auto v, check_setting(*def, text));
    // A transaction's mode outside one: no effect (PostgreSQL's: the
    // statement's own transaction has it; Q-R9: it stuck to the session).
    if ((key == "transaction_read_only" || key == "transaction_isolation" || key == "transaction_deferrable")
        && (!e.st->in_transaction())) {
        return {};
    }
    LOGOS_TRY_VOID(check_transaction_mode(e, key, v));
    e.settings[key] = std::move(v);
    e.identity_stale = true;
    if (key == "session_authorization") e.st->user_changed();
    return {};
}

// SET's text form: search_path's list split as SET's.
Expected<void> set_text(Engine& e, std::string_view name, std::string_view value)
{
    if (lower_ascii(name) == "search_path") {
        // PostgreSQL's SplitIdentifierString (Q-R27: an empty text was RESET,
        // names not folded, `a b` taken as ab): names at commas, spaces
        // around them; unquoted ones in lower case, quoted ones with "" a
        // quote; each cut to 63 bytes. An empty text: an empty path.
        auto bad = [&] {
            return sql_error_detail("22023", std::format("invalid value for parameter \"search_path\": \"{}\"", value),
                                    "List syntax is invalid.");
        };
        auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
        std::vector<std::string> path;
        size_t i = 0;
        while (i < value.size() && space(value[i])) i++;
        if (i < value.size()) {
            while (true) {
                std::string cur;
                if (value[i] == '"') {
                    i++;
                    while (true) {
                        if (i >= value.size()) return bad();
                        if (value[i] == '"') {
                            if (i + 1 < value.size() && value[i + 1] == '"') {
                                cur += '"';
                                i += 2;
                                continue;
                            }
                            i++;
                            break;
                        }
                        cur += value[i++];
                    }
                }
                else {
                    const size_t from = i;
                    while (i < value.size() && value[i] != ',' && !space(value[i])) cur += char(std::tolower(uint8_t(value[i++])));
                    if (i == from) return bad();
                }
                if (cur.size() > 63) {
                    size_t n = 63;
                    while (n > 0 && (uint8_t(cur[n]) & 0xC0) == 0x80) n--;
                    cur.resize(n);
                }
                path.push_back(std::move(cur));
                while (i < value.size() && space(value[i])) i++;
                if (i == value.size()) break;
                if (value[i] != ',') return bad();
                i++;
                while (i < value.size() && space(value[i])) i++;
            }
        }
        e.st->set_search_path(std::move(path));
        return {};
    }
    return set_setting(e, name, {std::string(value)});
}

// The session's cursor of that name (34000 when there is none).
Expected<Cursor*> find_cursor(Engine& e, const std::string& name)
{
    if (e.cursors) {
        if (auto it = e.cursors->by_name.find(name); it != e.cursors->by_name.end()) return it->second.get();
    }
    return sql_error("34000", std::format("cursor \"{}\" does not exist", name));
}

// The session's prepared statement of that name (26000 when there is none).
Expected<std::shared_ptr<Prepared>> find_prepared(Engine& e, std::string_view name)
{
    if (e.prepared) {
        if (auto it = e.prepared->by_name.find(name); it != e.prepared->by_name.end()) return it->second.p;
    }
    return sql_error("26000", std::format("prepared statement \"{}\" does not exist", name));
}

// The session's entry in the registry, made on the first need (embedded: the
// process's ID).
int64_t wall_clock_tstz()
{
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch());
    return int64_t(us.count()) - int64_t(946684800) * 1000000;   // from 2000-01-01, PostgreSQL's epoch
}

SessionEntry& session_of(Engine& e)
{
    if (!e.session) {
        e.session = std::make_shared<SessionEntry>();
        e.session->pid = int32_t(::getpid());
        e.session->backend_start = wall_clock_tstz();
        e.session->state_change = e.session->backend_start;
        e.registry->add(e.session);
    }
    return *e.session;
}

// The session's user and application_name, as its entry shows them (pg_stat_activity).
void note_identity(Engine& e, SessionEntry& me)
{
    e.identity_stale = false;
    auto value = [&](std::string_view key) -> std::string_view {
        if (auto it = e.settings.find(std::string(key)); it != e.settings.end()) return it->second;
        const ParamDef* d = find_param(key);
        return d ? d->value : std::string_view{};
    };
    std::lock_guard lk(me.mutex);
    if (auto u = value("session_authorization"); me.user != u) me.user = u;
    if (auto a = value("application_name"); me.application != a) me.application = a;
}

// A NOTIFY of the transaction (PostgreSQL's limits; one of a channel and
// payload already sent in it: sent once).
Expected<void> queue_notify(Engine& e, std::string_view channel, std::string_view payload)
{
    if (channel.empty()) return sql_error("22023", "channel name cannot be empty");
    if (channel.size() >= 64) return sql_error("22023", "channel name too long");
    if (payload.size() >= 8000) return sql_error("22023", "payload string too long");
    session_of(e);
    std::pair<std::string, std::string> n{std::string(channel), std::string(payload)};
    if (!e.note_set.insert(n).second) return {};
    e.notes.push_back(std::move(n));
    return {};
}

// The transaction's end (N-2): at a commit its LISTEN operations apply and its
// NOTIFYs go to the listening sessions' inboxes, their wakes called after; at
// a rollback all dropped.
void deliver(Engine& e, const std::vector<std::pair<char, std::string>>& listens,
             const std::vector<std::pair<std::string, std::string>>& notes);

void notify_at_end(Engine& e, bool committed)
{
    auto notes = std::exchange(e.notes, {});
    auto listens = std::exchange(e.listens, {});
    e.note_set.clear();
    e.sp_notify.clear();
    e.sp_cursors.clear();
    e.sp_sub.clear();
    e.created_in.clear();
    e.truncated_in.clear();
    e.top_sub = ++e.sub_seq;
    if (!committed || (notes.empty() && listens.empty())) return;
    deliver(e, listens, notes);
}

// A committed transaction's LISTEN operations applied, its NOTIFYs delivered.
void deliver(Engine& e, const std::vector<std::pair<char, std::string>>& listens,
             const std::vector<std::pair<std::string, std::string>>& notes)
{
    auto& me = session_of(e);
    {
        std::lock_guard lk(me.mutex);
        for (auto& [op, ch]: listens) {
            if (op == 'l') me.channels.insert(ch);
            else if (ch.empty()) me.channels.clear();
            else if (auto it = me.channels.find(ch); it != me.channels.end()) me.channels.erase(it);
        }
    }
    if (notes.empty()) return;
    std::vector<std::function<void()>> woken;
    for (auto& t: e.registry->live()) {
        std::lock_guard lk(t->mutex);
        bool got = false;
        for (const auto& [ch, pl]: notes) {
            if (!t->channels.contains(ch)) continue;
            t->inbox.push_back(Notification{me.pid, ch, pl});
            t->pending.store(true, std::memory_order_release);
            got = true;
        }
        if (got && t->wake) woken.push_back(t->wake);
    }
    // Outside the entries' locks: a wake may post to another thread.
    for (auto& w: woken) w();
}

// ROLLBACK TO: the work after savepoint `i` dropped.
void notify_rollback_to(Engine& e, size_t i)
{
    if (i >= e.sp_notify.size()) return;
    const auto [n, l] = e.sp_notify[i];
    e.notes.resize(std::min(n, e.notes.size()));
    e.listens.resize(std::min(l, e.listens.size()));
    e.note_set = {e.notes.begin(), e.notes.end()};
}

// Before a SET (LOCAL or not) of a setting: a local one's value before it,
// put back at the transaction's end; a plain one after SET LOCAL is the
// session's from now.
void remember_session_set(Engine& e, std::string_view name, bool local)
{
    const bool path = lower_ascii(name) == "search_path";
    const ParamDef* def = path ? nullptr : find_param(name);
    const std::string key = def ? lower_ascii(def->name) : std::string();
    if (local) {
        if (path && !e.local_search_path) e.local_search_path = e.st->search_path();
        if (def && !e.local_saved.contains(key)) {
            const auto it = e.settings.find(key);
            e.local_saved[key] = it == e.settings.end() ? std::nullopt : std::optional<std::string>(it->second);
        }
    }
    else {
        if (path) e.local_search_path.reset();
        if (def) e.local_saved.erase(key);
    }
}

class EngineSession final: public Session {
public:
    explicit EngineSession(Engine& e) noexcept: e_(e) {}
    Expected<std::string> show(std::string_view name) const override { return show_setting(e_, name); }
    Expected<void> set(std::string_view name, std::string_view value) override { return set_text(e_, name, value); }
    Expected<std::string> set_config(std::string_view name, std::optional<std::string_view> value, bool local) override
    {
        // Outside a transaction a local one is the statement's (put back at its
        // end), or a server's implicit block's (Q-R27: put back at once, the
        // statement's current_setting saw the old value).
        remember_session_set(e_, name, local);
        LOGOS_TRY_VOID(value ? set_text(e_, name, *value) : set_setting(e_, name, {}));
        return show_setting(e_, name);
    }
    const Cursors* cursors() const override { return e_.cursors.get(); }
    Expected<void> notify(std::string_view channel, std::string_view payload) override
    {
        return queue_notify(e_, channel, payload);
    }
    std::vector<std::shared_ptr<SessionEntry>> activity() const override
    {
        session_of(e_);
        return e_.registry->live();
    }
    std::vector<DatabaseActivity> databases(bool with_sessions) const override
    {
        if (!e_.domains || !e_.domains->databases) return {};
        std::vector<DatabaseActivity> r;
        for (auto& d: e_.domains->databases()) {
            DatabaseActivity a{d.name, d.oid, {}, d.db ? DatabaseAccess::disk_size(*d.db) : 0};
            if (with_sessions && d.db) a.sessions = DatabaseAccess::registry(*d.db).live();
            r.push_back(std::move(a));
        }
        return r;
    }
    int32_t backend_pid() const override { return session_of(e_).pid; }
    Expected<bool> signal_backend(int32_t pid, bool terminate) override
    {
        if (pid == session_of(e_).pid) {
            if (terminate) return sql_error("57P01", "terminating connection due to administrator command");
            return sql_error("57014", "canceling statement due to user request");
        }
        bool live = false;
        for (const auto& s: e_.registry->live()) live |= s->pid == pid;
        // A session of another of the server's databases (D5).
        if (!live && (!e_.domains || !e_.domains->databases)) return false;
        if (!e_.domains || !e_.domains->signal) {
            return sql_error("0A000", "another session's statement is cancelled by a server (msqld): this database's sessions are its program's");
        }
        // The server's sessions are of several threads: the call may wait
        // for another (the thread's other fibers run statements meanwhile).
        StackSuspend suspend;
        return e_.domains->signal(pid, terminate);
    }
    std::vector<Database::DomainRow> domains() const override
    {
        if (!e_.domains || !e_.domains->list) return {};
        return e_.domains->list();
    }
    int32_t thread() const override
    {
        if (!e_.domains || !e_.domains->thread) return -1;
        return e_.domains->thread();
    }
    std::vector<Database::CacheRow> caches() const override
    {
        if (!e_.domains || !e_.domains->caches) return {};
        return e_.domains->caches();
    }
    std::vector<Database::WorkerRow> workers() const override
    {
        if (!e_.domains || !e_.domains->workers) return {};
        return e_.domains->workers();
    }
    Expected<std::string> set_domains(std::string_view spec) override
    {
        if (!e_.domains || !e_.domains->set) {
            return sql_error("0A000", "domains are a server's (msqld): this database has none to change");
        }
        Expected<std::string> r = std::string{};
        {
            StackSuspend suspend;   // P-R10: it waits for the home thread
            r = e_.domains->set(spec);
        }
        if (!r) return sql_error("22023", sql_message(r.error()));
        return std::move(*r);
    }
    std::optional<store::DomainCacheStats> domain_cache_stats(int key) const override
    {
        return e_.st->domain_cache_stats(key);
    }
    std::vector<std::string> listening_channels() const override
    {
        if (!e_.session) return {};
        std::lock_guard lk(e_.session->mutex);
        return {e_.session->channels.begin(), e_.session->channels.end()};
    }
    std::vector<PreparedInfo> prepared() const override
    {
        std::vector<PreparedInfo> r;
        if (!e_.prepared) return r;
        for (const auto& [name, n]: e_.prepared->by_name) {
            describe_dml(*n.p);
            r.push_back(PreparedInfo{name, n.p->text, n.p->param_types, n.p->types, n.from_sql});
        }
        return r;
    }

private:
    Engine& e_;
};

// A parameter's value for its type `t`: an untyped literal through the
// type's input, a value of another type cast; as it is when `t` is unknown.
Expected<Value> param_value(const Value& v, SqlType t, TextPool& pool)
{
    if (t.id == TypeId::unknown || (v.type == t.id && t.id != TypeId::array)) {
        return v;
    }
    if (v.null) {
        return Value::null_of(t.id);
    }
    if (v.type == TypeId::unknown) {
        return parse_value(v.s, t, pool);
    }
    return cast(v, t, pool);
}

// A DML statement binds when it runs: the values bound before (their types
// unknown then) converted to the types its binding inferred.
Expected<void> settle_params(Prepared& p)
{
    const size_t n = std::min(p.params.size(), p.param_types.size());
    for (size_t i = 0; i < n; i++) {
        const SqlType t = p.param_types[i];
        if (t.id == TypeId::unknown || (p.params[i].type == t.id && t.id != TypeId::array)) [[likely]] continue;
        LOGOS_TRY(p.params[i], param_value(p.params[i], t, p.param_pool));
    }
    return {};
}

Expected<void> rebind(Prepared& p);
Expected<void> check_shape(Prepared& p);

// COPY's checks in DoCopy's and BeginCopyTo's order (docs/sql-copy-design.md):
// the server's files, the relation, the options, the columns; COPY TO's
// statement prepared (a table's: SELECT of its columns).
Expected<void> bind_copy(Prepared& p)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const CopyDef& c = *s.copy;
    const bool from = c.from;
    const char* hint = "Anyone can COPY to stdout or from stdin. psql's \\copy command also works for anyone.";
    if (c.program && c.stdio) {
        auto e = sql_error("42601", "STDIN/STDOUT not allowed with PROGRAM");
        if (!c.program_stdio_pos) return e;
        return Unexpected(with_position(std::move(e.error()), uint32_t(*c.program_stdio_pos)));
    }
    if (!from && s.where) {
        return Unexpected(with_position(std::move(sql_error_detail_hint("42601", "WHERE clause not allowed with COPY TO", "",
                                                                         "Try the COPY (SELECT ... WHERE ...) TO variant.").error()),
                                        uint32_t(c.where_pos)));
    }
    if (c.program) {
        return sql_error_fields("42501", "permission denied to COPY to or from an external program",
                                "Only roles with privileges of the \"pg_execute_server_program\" role may COPY to or from an external program.",
                                hint, "");
    }
    if (!c.stdio && !p.engine->server_files) {
        return from ? sql_error_fields("42501", "permission denied to COPY from a file",
                                       "Only roles with privileges of the \"pg_read_server_files\" role may COPY from a file.", hint, "")
                    : sql_error_fields("42501", "permission denied to COPY to a file",
                                       "Only roles with privileges of the \"pg_write_server_files\" role may COPY to a file.", hint, "");
    }
    std::shared_ptr<Table> t;
    if (!s.name.empty()) {
        const auto key = st.resolve(s.schema, s.name);
        t = st.table(key);
        if (!t && !st.view(key)) {
            return sql_error("42P01", std::format("relation \"{}\" does not exist", Storage::shown(s.schema, s.name)));
        }
        if (!t) {
            if (from) {
                return sql_error_detail_hint("42809", std::format("cannot copy to view \"{}\"", s.name), "",
                                             "To enable copying to a view, provide an INSTEAD OF INSERT trigger.");
            }
            LOGOS_TRY(p.copy_opts, copy_options(c, from));
            return sql_error_detail_hint("42809", std::format("cannot copy from view \"{}\"", s.name), "",
                                         "Try the COPY (SELECT ...) TO variant.");
        }
    }
    LOGOS_TRY(p.copy_opts, copy_options(c, from));
    const auto& o = p.copy_opts;

    // CopyGetAttnums: the columns named, or all.
    p.copy_names.clear();
    if (t) {
        if (s.cols.empty()) {
            for (const auto& col: t->cols) p.copy_names.push_back(col.name);
        }
        for (const auto& name: s.cols) {
            if (t->find(name) < 0) {
                return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", name, t->name));
            }
            if (std::ranges::find(p.copy_names, name) != p.copy_names.end()) {
                return sql_error("42701", std::format("column \"{}\" specified more than once", name));
            }
            p.copy_names.push_back(name);
        }
    }
    // A FORCE option's columns: CopyGetAttnums' checks of the list (each a
    // column, once; Q-R21: a name twice was taken), then each among the COPY's.
    auto force_columns = [&](const std::vector<std::string>& list, std::string_view what) -> Expected<void> {
        for (size_t i = 0; i < list.size(); i++) {
            const auto& name = list[i];
            if (t ? t->find(name) < 0 : std::ranges::find(p.copy_names, name) == p.copy_names.end()) {
                if (!t) return sql_error("42703", std::format("column \"{}\" does not exist", name));
                return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", name, t->name));
            }
            if (std::find(list.begin(), list.begin() + ptrdiff_t(i), name) != list.begin() + ptrdiff_t(i)) {
                return sql_error("42701", std::format("column \"{}\" specified more than once", name));
            }
        }
        for (const auto& name: list) {
            if (std::ranges::find(p.copy_names, name) == p.copy_names.end()) {
                return sql_error("42P10", std::format("{} column \"{}\" not referenced by COPY", what, name));
            }
        }
        return {};
    };
    if (from) {
        LOGOS_TRY_VOID(force_columns(o.force_notnull, "FORCE_NOT_NULL"));
        LOGOS_TRY_VOID(force_columns(o.force_null, "FORCE_NULL"));
        return {};
    }

    // COPY TO's statement: the query, or SELECT of the table's columns.
    auto inner = std::make_shared<Prepared>();
    inner->engine = p.engine;
    if (t) {
        std::string q = "SELECT ";
        for (size_t i = 0; i < p.copy_names.size(); i++) q += (i ? ", " : "") + sql_ident(p.copy_names[i]);
        q += " FROM " + (s.schema.empty() ? std::string() : sql_ident(s.schema) + ".") + sql_ident(s.name);
        LOGOS_TRY(auto stmts, parse_sql(q));
        inner->stmt = stmts[0];
        inner->text = q;
    }
    else {
        const SK k = s.inner->kind;
        if ((k == SK::insert || k == SK::update || k == SK::delete_) && s.inner->returning.empty()) {
            return sql_error("0A000", "COPY query must have a RETURNING clause");
        }
        if (k != SK::select && k != SK::insert && k != SK::update && k != SK::delete_) {
            return sql_error("0A000", "COPY query must not be a utility command");
        }
        inner->stmt = s.inner;
        inner->text = p.text;
    }
    LOGOS_TRY_VOID(rebind(*inner));
    // COPY takes no parameters (PostgreSQL's analysis: 42P02 at the first;
    // Q-R21: an unbound one ran as NULL).
    if (!inner->param_types.empty()) {
        const std::string mark = std::format("${}", inner->param_types.size());
        auto e = sql_error("42P02", std::format("there is no parameter {}", mark));
        for (size_t at = p.text.find(mark); at != std::string::npos; at = p.text.find(mark, at + 1)) {
            const size_t end = at + mark.size();
            if (end < p.text.size() && std::isdigit(static_cast<unsigned char>(p.text[end]))) continue;
            return Unexpected(with_position(std::move(e.error()), uint32_t(at)));
        }
        return e;
    }
    if (!t) {
        describe_dml(*inner);
        p.copy_names = inner->names;
    }
    LOGOS_TRY_VOID(force_columns(o.force_quote, "FORCE_QUOTE"));
    p.copy_inner = std::move(inner);
    return {};
}

Expected<void> bind(Prepared& p)
{
    auto& st = *p.engine->st;
    p.plan_pool.clear();
    p.plan.reset();
    p.runs = 0;
    p.jit_tried = false;
    p.names.clear();
    p.types.clear();
    p.param_types = p.declared;
    p.version = st.version();
    p.writes_sequences = false;
    const Stmt& s = *p.stmt;
    if (s.kind == SK::select) {
        Binder b(st, p.plan_pool, p.param_types);
        LOGOS_TRY(p.plan, b.bind_query(*s.query));
        p.names = p.plan->names;
        p.types = p.plan->types;
        p.writes_sequences = b.writes_sequences;
    }
    else if (s.kind == SK::declare_cursor) {
        // Its query, run when it runs; it returns no rows itself.
        Binder b(st, p.plan_pool, p.param_types);
        LOGOS_TRY(p.plan, b.bind_query(*s.query));
        p.writes_sequences = b.writes_sequences;
    }
    else if (s.kind == SK::execute) {
        // Its statement's columns; its arguments bound as the statement's
        // parameters' types, PostgreSQL's assignment coercion.
        LOGOS_TRY(auto target, find_prepared(*p.engine, s.name));
        describe_dml(*target);
        if (s.args.size() != target->param_types.size()) {
            return sql_error_detail("42601", std::format("wrong number of parameters for prepared statement \"{}\"", s.name),
                                    std::format("Expected {} parameters but got {}.", target->param_types.size(), s.args.size()));
        }
        Binder b(st, p.plan_pool, p.param_types);
        p.exec_args.clear();
        for (size_t i = 0; i < s.args.size(); i++) {
            LOGOS_TRY(auto e, b.bind_scalar(*s.args[i]));
            const SqlType to = target->param_types[i];
            if (to.id != TypeId::unknown && !(e->type == to)) {
                auto c = b.coerce_assign(e, to, "");
                // An untyped literal's error is its text's (invalid input syntax).
                // So is a value's out of the type's range (22003; Q-R12: 42804).
                if (!c && (e->type.id == TypeId::unknown || sqlstate(c.error()).starts_with("22"))) {
                    LOGOS_TRY(e, std::move(c));
                }
                if (!c) {
                    return sql_error("42804", std::format("parameter ${} of type {} cannot be coerced to the expected type {}", i + 1,
                                                          type_name(e->type), type_name(to)));
                }
                e = *c;
            }
            p.exec_args.push_back(std::move(e));
        }
        p.exec_target = std::move(target);
        p.names = p.exec_target->names;
        p.types = p.exec_target->types;
    }
    else if (s.kind == SK::copy) {
        LOGOS_TRY_VOID(bind_copy(p));
    }
    else if (s.kind == SK::fetch && !s.fetch.move) {
        // Its cursor's columns (a protocol's Describe): the cursor must be there.
        LOGOS_TRY(Cursor* c, find_cursor(*p.engine, s.name));
        p.names = c->names;
        p.types = c->types;
    }
    else if (s.kind == SK::explain) {
        for (const auto& o: s.values) {
            if (o.starts_with("format=") && o != "format=text") {
                return sql_error("0A000", std::format("EXPLAIN (FORMAT {}) is not supported: the engine's plan is text", o.substr(7)));
            }
        }
        // The plan's lines as the rows of a VALUES.
        Binder b(st, p.plan_pool, p.param_types);
        LOGOS_TRY(auto q, b.bind_query(*s.query));
        auto v = std::make_shared<Plan>();
        v->kind = PK::values;
        v->types = {SqlType{TypeId::text}};
        v->names = {"QUERY PLAN"};
        for (auto& line: explain(*q)) {
            auto c = std::make_shared<BExpr>();
            c->kind = BK::constant;
            c->type = SqlType{TypeId::text};
            c->val = Value::of_text(TypeId::text, p.plan_pool.keep(std::move(line)));
            v->rows.push_back({c});
        }
        p.plan = v;
        p.names = v->names;
        p.types = v->types;
        p.param_types = p.declared;
    }
    else if (s.kind == SK::show) {
        LOGOS_TRY(std::string text, show_setting(*p.engine, s.name));
        auto v = std::make_shared<Plan>();
        v->kind = PK::values;
        v->types = {SqlType{TypeId::text}};
        const ParamDef* def = find_param(s.name);
        v->names = {def ? std::string(def->name) : s.name};
        auto c = std::make_shared<BExpr>();
        c->kind = BK::constant;
        c->type = SqlType{TypeId::text};
        c->val = Value::of_text(TypeId::text, p.plan_pool.keep(std::move(text)));
        v->rows.push_back({c});
        p.plan = v;
        p.names = v->names;
        p.types = v->types;
    }
    // A DML statement binds when it runs; asked before (a protocol's
    // Describe), it is bound to describe it (describe_dml).
    p.described = !(s.kind == SK::insert || s.kind == SK::update || s.kind == SK::delete_);
    return {};
}

// A DML statement's parameters' types and RETURNING's columns before it
// runs: bound as it would run, stopping before its reads and writes. An
// error is left to its run.
void describe_dml(Prepared& p)
{
    if (p.described) return;
    // A Bind's (param_count()) outside a step: the recursions' depth measured
    // from here, the thread's statement lock taken (P4: without it the binder
    // measured from another fiber's statement suspended in the store, and a
    // DML statement's parameters were lost to a 54001; P3.2's load found it).
    StackAnchor anchor;
    p.described = true;
    Ctx ctx{p.engine->st.get(), p.run_pool, p.params, {}, {}, {}};
    EngineSession session(*p.engine);
    ctx.session = &session;
    ctx.notices = &p.notices;
    p.describing = true;
    auto r = p.stmt->kind == SK::insert ? run_insert(p, ctx) : run_update_delete(p, ctx);
    p.describing = false;
    p.plan_pool.clear();
    (void)r;
}

// A DML statement's RETURNING (docs 6.6): its rows the statement's result.
struct Returner {
    Binder::Returning r;
    bool on{};

    Expected<void> init(Prepared& p, Binder& b, const Table& t, const Stmt& s)
    {
        if (s.returning.empty()) return {};
        LOGOS_TRY(r, b.bind_returning(s.returning, t, s.alias));
        on = true;
        p.names = r.names;
        p.types = r.types;
        LOGOS_TRY_VOID(check_shape(p));
        p.rows = Rows(r.types);
        return {};
    }

    Expected<void> add(Prepared& p, RowRef row, Ctx& ctx)
    {
        if (!on) return {};
        Row out(r.exprs.size());
        for (size_t i = 0; i < r.exprs.size(); i++) {
            LOGOS_TRY(out[i], eval(*r.exprs[i], row, ctx));
        }
        LOGOS_TRY(uint32_t n, p.rows.append(out));
        (void)n;
        return {};
    }
};

// SQ3: a value given for a GENERATED ALWAYS identity column (PostgreSQL's
// rewriteTargetListIU).
Unexpected insert_into_always(const Column& col)
{
    return sql_error_detail_hint("428C9", std::format("cannot insert a non-DEFAULT value into column \"{}\"", col.name),
                                 std::format("Column \"{}\" is an identity column defined as GENERATED ALWAYS.", col.name),
                                 "Use OVERRIDING SYSTEM VALUE to override.");
}

// An UPDATE's (ON CONFLICT DO UPDATE's) value for it other than DEFAULT.
Unexpected update_always(const Column& col)
{
    return sql_error_detail("428C9", std::format("column \"{}\" can only be updated to DEFAULT", col.name),
                            std::format("Column \"{}\" is an identity column defined as GENERATED ALWAYS.", col.name));
}

Expected<BExprP> column_default(Binder& b, const Column& col);

// INSERT ... ON CONFLICT (docs 6.6): the proposed rows one at a time against
// the table's state, the statement's writes included.
Expected<void> insert_on_conflict(Prepared& p, Ctx& ctx, Binder& b, Table& t, const Rows& rows, Returner& ret,
                                  const Binder::Checks& checks)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const auto& oc = *s.on_conflict;
    const size_t nk = t.uniques.size();
    const size_t w = t.cols.size();

    std::vector<bool> arbiter(nk, false);
    if (!oc.constraint.empty()) {
        bool found = false;
        // A constraint's name: not a CREATE UNIQUE INDEX's (Q-R38: taken),
        // a CHECK's has no index (42809).
        for (size_t u = 0; u < nk; u++) {
            if (t.uniques[u].name == oc.constraint && !st.index(rel_key(t.schema, oc.constraint))) arbiter[u] = found = true;
        }
        if (!found && std::ranges::any_of(t.checks, [&](const auto& c) { return c.name == oc.constraint; })) {
            return sql_error("42809", "constraint in ON CONFLICT clause has no associated index");
        }
        if (!found) {
            return sql_error("42704", std::format("constraint \"{}\" for table \"{}\" does not exist", oc.constraint, t.name));
        }
    }
    else if (!oc.cols.empty()) {
        std::vector<int> cols;
        for (const auto& c: oc.cols) {
            const int i = t.find(c);
            if (i < 0) return sql_error("42703", std::format("column \"{}\" does not exist", c));
            cols.push_back(i);
        }
        std::ranges::sort(cols);
        cols.erase(std::unique(cols.begin(), cols.end()), cols.end());
        bool found = false;
        for (size_t u = 0; u < nk; u++) {
            auto uc = t.uniques[u].cols;
            std::ranges::sort(uc);
            if (uc == cols) arbiter[u] = found = true;
        }
        if (!found) {
            return sql_error("42P10", "there is no unique or exclusion constraint matching the ON CONFLICT specification");
        }
    }
    else {
        if (oc.update) {
            return sql_error("42601", "ON CONFLICT DO UPDATE requires inference specification or constraint name");
        }
        arbiter.assign(nk, true);
    }

    std::vector<std::pair<int, BExprP>> sets;
    BExprP where;
    if (oc.update) {
        for (const auto& [name, e]: oc.sets) {
            const int i = t.find(name);
            if (i < 0) {
                return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", name, t.name));
            }
            for (const auto& x: sets) {
                if (x.first == i) return sql_error("42601", std::format("multiple assignments to same column \"{}\"", name));
            }
            if (e->kind == ast::EK::default_) {
                LOGOS_TRY(auto be, column_default(b, t.cols[size_t(i)]));
                sets.emplace_back(i, be);
                continue;
            }
            if (t.cols[size_t(i)].identity == 'a') return update_always(t.cols[size_t(i)]);
            LOGOS_TRY(auto be, b.bind_over_tables(*e, t, s.alias, "excluded"));
            LOGOS_TRY(be, b.coerce_assign(be, t.cols[size_t(i)].type, name));
            sets.emplace_back(i, be);
        }
        if (oc.where) {
            LOGOS_TRY(where, b.bind_over_tables(*oc.where, t, s.alias, "excluded"));
            if (where->type.id != TypeId::boolean) {
                return sql_error("42804", std::format("argument of WHERE must be type boolean, not type {}", type_name(where->type)));
            }
        }
    }

    // The keys without an index (C10): a set of the table's, a row id per one
    // (-1: a key no longer there).
    std::vector<RowSet> keys;
    std::vector<std::vector<std::optional<int64_t>>> key_ids(nk);
    bool scan_needed = false;
    for (const auto& u: t.uniques) {
        keys.push_back(key_set(t, u));
        scan_needed |= !u.ctr;
    }
    auto note = [&](RowRef row, int64_t id) -> Expected<void> {
        for (size_t u = 0; u < nk; u++) {
            if (t.uniques[u].ctr) continue;
            if (auto k = key_of(t.uniques[u], row)) {
                LOGOS_TRY(auto fi, keys[u].find_or_insert(*k));
                if (key_ids[u].size() <= fi.first) key_ids[u].resize(fi.first + 1);
                key_ids[u][fi.first] = id;
            }
        }
        return {};
    };
    auto forget = [&](RowRef row) {
        for (size_t u = 0; u < nk; u++) {
            if (t.uniques[u].ctr) continue;
            if (auto k = key_of(t.uniques[u], row)) {
                const int64_t i = keys[u].find(*k);
                if (i >= 0) key_ids[u][size_t(i)].reset();
            }
        }
    };
    if (scan_needed) {
        LOGOS_TRY_VOID(st.stream(t, [&](int64_t id, RowRef r) -> Expected<bool> {
            LOGOS_TRY_VOID(note(r, id));
            return true;
        }));
    }
    // The row id of the row whose key u equals row's, or none.
    using MaybeId = std::optional<int64_t>;
    auto in_way = [&](size_t u, RowRef row) -> Expected<MaybeId> {
        auto k = key_of(t.uniques[u], row);
        if (!k) return MaybeId{};
        if (t.uniques[u].ctr) {
            LOGOS_TRY(auto ids, st.lookup(t.uniques[u].ctr, *k));
            return ids.empty() ? MaybeId{} : MaybeId{ids[0]};
        }
        const int64_t i = keys[u].find(*k);
        return i < 0 || size_t(i) >= key_ids[u].size() ? MaybeId{} : key_ids[u][size_t(i)];
    };

    std::unordered_set<int64_t> touched;
    Row row(w), old(w), nr(w), both(2 * w);
    for (size_t i = 0; i < rows.size(); i++) {
        if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        rows.decode(i, row);
        MaybeId found_way;
        for (size_t u = 0; u < nk && !found_way; u++) {
            if (arbiter[u]) {
                LOGOS_TRY(found_way, in_way(u, row));
            }
        }
        if (!found_way) {
            for (size_t u = 0; u < nk; u++) {
                if (arbiter[u]) continue;
                LOGOS_TRY(MaybeId x, in_way(u, row));
                if (x) return duplicate(t, t.uniques[u], row);
            }
            LOGOS_TRY(const int64_t id, st.insert(t, row));
            LOGOS_TRY_VOID(note(row, id));
            touched.insert(id);
            p.changes++;
            LOGOS_TRY_VOID(ret.add(p, row, ctx));
            continue;
        }
        if (!oc.update) continue;
        int64_t way = *found_way;
        if (touched.contains(way)) {
            return sql_error("21000", "ON CONFLICT DO UPDATE command cannot affect row a second time");
        }
        LOGOS_TRY(auto found, st.read(t, std::span<const int64_t>(&way, 1)));
        found.first.decode(0, old);
        std::copy(old.begin(), old.end(), both.begin());
        std::copy(row.begin(), row.end(), both.begin() + ptrdiff_t(w));
        if (where) {
            LOGOS_TRY(bool hit, eval_pred(*where, both, ctx));
            if (!hit) continue;
        }
        nr = old;
        for (const auto& [c, e]: sets) {
            LOGOS_TRY(nr[size_t(c)], eval(*e, both, ctx));
        }
        LOGOS_TRY_VOID(check_row(t, nr, checks, ctx));
        for (size_t u = 0; u < nk; u++) {
            LOGOS_TRY(MaybeId x, in_way(u, nr));
            if (x && *x != way) return duplicate(t, t.uniques[u], nr);
        }
        LOGOS_TRY(way, st.update(t, way, nr, old));
        forget(old);
        LOGOS_TRY_VOID(note(nr, way));
        touched.insert(way);
        p.changes++;
        LOGOS_TRY_VOID(ret.add(p, nr, ctx));
    }
    return {};
}

// DEFAULT for a column: its default, or a null of its type.
Expected<BExprP> column_default(Binder& b, const Column& col)
{
    if (col.default_) {
        LOGOS_TRY(auto e, b.bind_scalar(*col.default_));
        return b.coerce_assign(e, col.type, col.name);
    }
    auto c = std::make_shared<BExpr>();
    c->kind = BK::constant;
    c->type = col.type;
    c->val = Value::null_of(col.type.id);
    set_key(*c);
    return c;
}

// INSERT's rows after their defaults and checks (COPY FROM's too: docs/sql-copy-design.md):
// the unique keys against each other and the table, RETURNING, the writes. An
// error of a row goes through `at_row` (COPY's CONTEXT of its line).
Expected<void> insert_rows(Prepared& p, Ctx& ctx, Table& t, Rows& rows, Returner& ret,
                           const std::function<Error(Error&&, size_t)>& at_row, Error* failed = nullptr)
{
    auto& st = *p.engine->st;
    Row row(t.cols.size());
    auto placed = [&](Unexpected e, size_t i) -> Unexpected {
        if (!at_row) return e;
        return Unexpected(at_row(std::move(e.error()), i));
    };
    if (!t.uniques.empty()) {
        // A key with an index: the rows of the statement, then the index;
        // without one (C10): the table's keys by a scan.
        std::vector<RowSet> sets;
        for (const auto& u: t.uniques) sets.push_back(key_set(t, u));
        bool scan_needed = false;
        for (const auto& u: t.uniques) scan_needed |= !u.ctr;
        if (scan_needed) {
            LOGOS_TRY_VOID(st.stream(t, [&](int64_t, RowRef r) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                for (size_t u = 0; u < t.uniques.size(); u++) {
                    if (t.uniques[u].ctr) continue;
                    if (auto k = key_of(t.uniques[u], r)) {
                        LOGOS_TRY(bool fresh, sets[u].insert(*k));
                        (void)fresh;
                    }
                }
                return true;
            }));
        }
        for (size_t i = 0; i < rows.size(); i++) {
            if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            rows.decode(i, row);
            for (size_t u = 0; u < t.uniques.size(); u++) {
                const auto& uk = t.uniques[u];
                if (auto k = key_of(uk, row)) {
                    LOGOS_TRY(bool fresh, sets[u].insert(*k));
                    if (!fresh) return placed(duplicate(t, uk, row), i);
                    if (uk.ctr) {
                        LOGOS_TRY(auto ids, st.lookup(uk.ctr, *k));
                        if (!ids.empty()) return placed(duplicate(t, uk, row), i);
                    }
                }
            }
        }
    }
    // A later row's CHECK failed: these rows' keys were checked first.
    if (failed) return std::unexpected(std::move(*failed));
    // RETURNING before the writes (Q-R4): its subqueries read the table as
    // the statement found it.
    if (ret.on) {
        for (size_t i = 0; i < rows.size(); i++) {
            rows.decode(i, row);
            LOGOS_TRY_VOID(ret.add(p, row, ctx));
        }
    }
    // Many rows: as batches (C15); a few: a row at a time (a batch's runs cost
    // a find each, docs/ctr-api-design.md 7.4).
    // P-R4: between rows and batches (never inside the store's operation)
    // the statement polls its interrupt and yields at its slice: a long
    // write ignored statement_timeout and a cancel, its thread's other
    // sessions waited for it.
    if (rows.size() >= 64) {
        constexpr size_t Batch = 1024;
        for (size_t from = 0; from < rows.size(); from += Batch) {
            LOGOS_TRY_VOID(ctx.poll_interrupt());
            const size_t n = std::min(Batch, rows.size() - from);
            LOGOS_TRY_VOID(st.append_rows(t, n, [&](size_t i, Row& r) { rows.decode(from + i, r); }));
        }
    }
    else {
        for (size_t i = 0; i < rows.size(); i++) {
            if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            rows.decode(i, row);
            LOGOS_TRY(const int64_t id, st.insert(t, row));
            (void)id;
        }
    }
    p.changes = int64_t(rows.size());
    return {};
}

// COPY's server file (Database::allow_server_files; docs/sql-copy-design.md):
// opened when the statement runs, as BeginCopyFrom's and BeginCopyTo's, with
// their errors; the streams of the statement read or write it.
struct CopyFile {
    std::FILE* f{};
    ~CopyFile()
    {
        if (f) std::fclose(f);
    }
};

// errcode_for_file_access: an errno's SQLSTATE (Q-R21: EROFS, EPERM, EISDIR
// were 58030).
std::string_view file_access_state(int err) noexcept
{
    switch (err) {
        case EPERM: case EACCES: case EROFS: return "42501";
        case ENOENT: return "58P01";
        case EEXIST: return "58P02";
        case ENOTDIR: case EISDIR: case ENOTEMPTY: return "42809";
        case ENOSPC: return "53100";
        case ENFILE: case EMFILE: return "53000";
        case EIO: return "58030";
        default: return "XX000";
    }
}

Expected<void> open_copy_file(Prepared& p, bool from, std::shared_ptr<CopyFile>& file)
{
    const std::string& name = p.stmt->copy->file;
    if (!from && !name.starts_with('/')) return sql_error("42602", "relative path not allowed for COPY to file");
    file = std::make_shared<CopyFile>();
    const mode_t old = from ? 0 : ::umask(S_IWGRP | S_IWOTH);
    file->f = std::fopen(name.c_str(), from ? "rb" : "wb");
    const int err = errno;
    if (!from) ::umask(old);
    if (!file->f) {
        const std::string state(file_access_state(err));
        const std::string hint = err == ENOENT || err == EACCES
            ? std::format("COPY {} instructs the PostgreSQL server process to {} a file. You may want a client-side facility such as psql's \\copy.",
                          from ? "FROM" : "TO", from ? "read" : "write")
            : std::string();
        return sql_error_detail_hint(state, std::format("could not open file \"{}\" for {}: {}", name, from ? "reading" : "writing",
                                                        std::strerror(err)),
                                     "", hint);
    }
    struct stat sb{};
    if (::fstat(::fileno(file->f), &sb) == 0 && S_ISDIR(sb.st_mode)) {
        return sql_error("42809", std::format("\"{}\" is a directory", name));
    }
    if (from) {
        auto buf = std::make_shared<std::string>();
        p.copy_io.in = [file, buf]() -> Expected<std::optional<std::string_view>> {
            buf->resize(65536);
            const size_t got = std::fread(buf->data(), 1, buf->size(), file->f);
            if (got == 0) {
                if (std::ferror(file->f)) {
                    const int e = errno;
                    return sql_error(file_access_state(e), std::format("could not read from COPY file: {}", std::strerror(e)));
                }
                return std::optional<std::string_view>();
            }
            return std::optional<std::string_view>(std::string_view(*buf).substr(0, got));
        };
    }
    else {
        p.copy_io.out = [file](std::string_view b) -> Expected<void> {
            if (std::fwrite(b.data(), 1, b.size(), file->f) != b.size()) {
                const int e = errno;
                return sql_error(file_access_state(e), std::format("could not write to COPY file: {}", std::strerror(e)));
            }
            return {};
        };
    }
    return {};
}

// COPY FROM (copyfrom.c, copyfromparse.c; docs/sql-copy-design.md): the
// stream's lines as rows of the table, then INSERT's keys and writes.
Expected<void> run_copy_from(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    std::shared_ptr<CopyFile> file;
    if (!s.copy->stdio) {
        LOGOS_TRY_VOID(open_copy_file(p, true, file));
    }
    // The file's stream is this run's only.
    struct Unset {
        Prepared& p;
        bool on;
        ~Unset()
        {
            if (on) p.copy_io.in = {};
        }
    } unset{p, bool(file)};
    if (!p.copy_io.in) {
        return sql_error("0A000", "COPY FROM STDIN needs a stream: the client gave none (Statement::copy_streams)");
    }
    // The client's stream may switch fibers (msqld's waits on its socket):
    // another session's statement measures its stack from its own anchor.
    auto in = [&p]() -> Expected<std::optional<std::string_view>> {
        StackSuspend suspend;
        return p.copy_io.in();
    };
    auto t = st.table(st.resolve(s.schema, s.name));
    if (!t) return sql_error("42P01", std::format("relation \"{}\" does not exist", Storage::shown(s.schema, s.name)));
    const auto& o = p.copy_opts;
    // FREEZE (copyfrom.c): rows no other transaction could have seen, so only
    // into a table created or truncated in the current subtransaction. The
    // rows are written as any others: what it promises holds.
    if (o.freeze) {
        // An open cursor could see the rows (copyfrom.c's ThereAreNoReadyPortals;
        // Q-R30: taken).
        if (p.engine->cursors && !p.engine->cursors->by_name.empty()) {
            for (;;) {
                auto c = in();
                if (!c || !*c) break;
            }
            return sql_error("25000", "cannot perform COPY FREEZE because of prior transaction activity");
        }
        auto in_current = [&](const std::map<uint64_t, uint64_t>& m) {
            const auto f = m.find(t->oid);
            return f != m.end() && f->second == p.engine->current_sub();
        };
        if (!in_current(p.engine->created_in) && !in_current(p.engine->truncated_in)) {
            // After CopyInResponse in PostgreSQL: the client's data is read
            // and dropped.
            for (;;) {
                auto c = in();
                if (!c || !*c) break;
            }
            return sql_error("55000", "cannot perform COPY FREEZE because the table was not created or truncated in the current subtransaction");
        }
    }
    const bool csv = o.format == CopyFormat::csv;
    std::vector<int> target;
    for (const auto& name: p.copy_names) target.push_back(t->find(name));
    const size_t n = target.size();

    Binder b(st, p.plan_pool, p.param_types);
    LOGOS_TRY(auto checks, b.bind_checks(*t));
    // The defaults BeginCopyFrom prepares: the columns not copied take theirs,
    // with the DEFAULT option a copied one's marker too; a copied column's is
    // not bound otherwise (its error, e.g. a value too long, does not stop it).
    std::vector<BExprP> defaults(t->cols.size());
    std::vector<bool> copied(t->cols.size());
    for (int i: target) copied[size_t(i)] = true;
    for (size_t i = 0; i < t->cols.size(); i++) {
        if (t->cols[i].default_ && (!copied[i] || p.copy_opts.default_print)) {
            LOGOS_TRY(defaults[i], column_default(b, t->cols[i]));
        }
    }
    BExprP where;
    if (s.where) {
        // transformExpr's EXPR_KIND_COPY_WHERE (Q-R21: a subquery ran).
        if (const ast::Expr* q = first_subquery(*s.where)) {
            return sql_error_at("0A000", "cannot use subquery in COPY FROM WHERE condition", uint32_t(q->pos));
        }
        LOGOS_TRY(where, b.bind_over_table(*s.where, *t, "", nullptr, "COPY FROM WHERE conditions"));
        if (where->type.id != TypeId::boolean) {
            return sql_error("42804", std::format("argument of WHERE must be type boolean, not type {}", type_name(where->type)));
        }
    }
    std::vector<bool> force_notnull(n, o.force_notnull_all), force_null(n, o.force_null_all);
    for (size_t k = 0; k < n; k++) {
        const auto& name = p.copy_names[k];
        if (std::ranges::find(o.force_notnull, name) != o.force_notnull.end()) force_notnull[k] = true;
        if (std::ranges::find(o.force_null, name) != o.force_null.end()) force_null[k] = true;
    }

    CopyReader rd(o, in);
    const std::string& rel = t->name;
    // CopyFromErrorCallback's CONTEXT: a column's value, or the line.
    const std::string* att = nullptr;
    std::optional<std::string_view> attval;
    const bool binary = o.format == CopyFormat::binary;
    auto context = [&]() -> std::string {
        if (binary) {
            // The binary format's: no value, no line.
            if (att) return std::format("COPY {}, line {}, column {}", rel, rd.lineno, *att);
            return std::format("COPY {}, line {}", rel, rd.lineno);
        }
        if (att && attval) return std::format("COPY {}, line {}, column {}: \"{}\"", rel, rd.lineno, *att, copy_printout(*attval));
        if (att) return std::format("COPY {}, line {}, column {}: null input", rel, rd.lineno, *att);
        if (rd.line_valid) return std::format("COPY {}, line {}: \"{}\"", rel, rd.lineno, copy_printout(rd.line));
        return std::format("COPY {}, line {}", rel, rd.lineno);
    };
    auto placed = [&](Error&& e) { return Unexpected(with_context(std::move(e), context())); };
#define COPY_TRY(var, expr)                                     \
    auto var##_r = (expr);                                      \
    if (!var##_r) return placed(std::move(var##_r.error()));    \
    auto var = std::move(*var##_r)

    // The header: lines skipped; MATCH's names checked.
    if (o.header != 0) {
        const int skip = o.header == CopyHeaderMatch ? 1 : o.header;
        bool done = false;
        for (int i = 0; i < skip && !done; i++) {
            rd.lineno++;
            COPY_TRY(d, rd.read_line());
            done = d;
        }
        if (o.header == CopyHeaderMatch) {
            COPY_TRY(fields, rd.split(n));
            if (fields != n) {
                return placed(std::move(sql_error("22P04", std::format("wrong number of fields in header line: got {}, expected {}", fields, n))
                                            .error()));
            }
            for (size_t k = 0; k < n; k++) {
                const auto f = rd.field(k);
                if (!f) {
                    return placed(std::move(sql_error("22P04", std::format("column name mismatch in header line field {}: got null value "
                                                                           "(\"{}\"), expected \"{}\"", k + 1, o.null_print, p.copy_names[k]))
                                                .error()));
                }
                if (*f != p.copy_names[k]) {
                    return placed(std::move(sql_error("22P04", std::format("column name mismatch in header line field {}: got \"{}\", "
                                                                           "expected \"{}\"", k + 1, *f, p.copy_names[k]))
                                                .error()));
                }
            }
        }
        if (done) {
            LOGOS_TRY_VOID(rd.drain());
            p.changes = 0;
            return {};
        }
    }

    Rows rows(types_of(*t));
    Row row(t->cols.size());
    std::vector<uint64_t> linenos;
    TextPool row_pool;
    int64_t skipped = 0;

    // FORMAT binary (ReceiveCopyBinaryHeader, CopyFromBinaryOneRow,
    // CopyReadBinaryAttribute): the header, then a tuple at a time.
    std::string raw;
    std::vector<std::string> keeps(n);
    auto bad_binary = [](std::string m) { return sql_error("22P04", std::move(m)); };
    if (binary) {
        static constexpr std::string_view Signature{"PGCOPY\n\377\r\n\0", 11};
        raw.clear();
        LOGOS_TRY(size_t got, rd.read_raw(11, raw));
        if (got != 11 || raw != Signature) return bad_binary("COPY file signature not recognized");
        raw.clear();
        LOGOS_TRY(got, rd.read_raw(4, raw));
        if (got != 4) return bad_binary("invalid COPY file header (missing flags)");
        int32_t flags = BeReader(raw).i32();
        if (flags & (1 << 16)) return bad_binary("invalid COPY file header (WITH OIDS)");
        flags &= ~(1 << 16);
        if ((flags >> 16) != 0) return bad_binary("unrecognized critical flags in COPY file header");
        raw.clear();
        LOGOS_TRY(got, rd.read_raw(4, raw));
        const int32_t ext = got == 4 ? BeReader(raw).i32() : -1;
        if (ext < 0) return bad_binary("invalid COPY file header (missing length)");
        raw.clear();
        LOGOS_TRY(got, rd.read_raw(size_t(ext), raw));
        if (got != size_t(ext)) return bad_binary("invalid COPY file header (wrong length)");
    }
    auto binary_row = [&]() -> Expected<bool> {
        raw.clear();
        LOGOS_TRY(size_t got, rd.read_raw(2, raw));
        if (got != 2) return false;
        const int16_t count = BeReader(raw).i16();
        if (count == -1) {
            raw.clear();
            LOGOS_TRY(size_t more, rd.read_raw(1, raw));
            if (more > 0) return bad_binary("received copy data after EOF marker");
            return false;
        }
        if (size_t(count) != n || count < 0) {
            return bad_binary(std::format("row field count is {}, expected {}", count, n));
        }
        row_pool.clear();
        for (size_t k = 0; k < n; k++) {
            const auto& col = t->cols[size_t(target[k])];
            att = &col.name;
            raw.clear();
            LOGOS_TRY(got, rd.read_raw(4, raw));
            if (got != 4) return bad_binary("unexpected EOF in COPY data");
            const int32_t size = BeReader(raw).i32();
            Value& out = row[size_t(target[k])];
            if (size == -1) {
                out = Value::null_of(col.type.id);
                continue;
            }
            if (size < 0) return bad_binary("invalid field size");
            raw.clear();
            LOGOS_TRY(got, rd.read_raw(size_t(size), raw));
            if (got != size_t(size)) return bad_binary("unexpected EOF in COPY data");
            // A fixed-size type's bytes: fewer is pq_getmsg*'s error, more
            // ReceiveFunctionCall's.
            const size_t fixed = binary_fixed_size(pg_type_oid(col.type));
            if (fixed && raw.size() < fixed) return sql_error("08P01", "insufficient data left in message");
            if (fixed && raw.size() > fixed) return sql_error("22P03", "incorrect binary data format");
            LOGOS_TRY(Value v, from_binary(pg_type_oid(col.type), raw, keeps[k]));
            if (v.type != col.type.id || col.type.mod >= 0) {
                LOGOS_TRY(v, cast(v, col.type, row_pool, true));
            }
            out = v;
        }
        att = nullptr;
        return true;
    };

    while (true) {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        rd.lineno++;
        bool done = false, skip = false;
        if (binary) {
            COPY_TRY(more, binary_row());
            if (!more) break;
        }
        else {
            COPY_TRY(line_done, rd.read_line());
            done = line_done;
            if (done && rd.line.empty()) break;
            COPY_TRY(fields, rd.split(n));
            for (size_t k = 0; k < std::min(fields, n); k++) {
                if (rd.is_default(k) && !defaults[size_t(target[k])]) {
                    return placed(std::move(sql_error_detail("22P04", "unexpected default marker in COPY data",
                                                             std::format("Column \"{}\" has no default value.", p.copy_names[k]))
                                                .error()));
                }
            }
            if (n > 0 && fields > n) return placed(std::move(sql_error("22P04", "extra data after last expected column").error()));
            row_pool.clear();
            bool nulled = false;   // ON_ERROR set_null set a column of the row
            for (size_t k = 0; k < n; k++) {
                const auto& col = t->cols[size_t(target[k])];
                if (k >= fields) {
                    return placed(std::move(sql_error("22P04", std::format("missing data for column \"{}\"", col.name)).error()));
                }
                std::optional<std::string_view> v = rd.field(k);
                if (csv) {
                    if (!v && force_notnull[k]) v = o.null_print;
                    else if (v && force_null[k] && *v == o.null_print) v = std::nullopt;
                }
                att = &col.name;
                attval = v;
                Value& out = row[size_t(target[k])];
                if (rd.is_default(k)) {
                    COPY_TRY(dv, eval(*defaults[size_t(target[k])], RowRef{}, ctx));
                    out = dv;
                }
                else if (!v) {
                    out = Value::null_of(col.type.id);
                }
                else {
                    // varchar(n)'s and char(n)'s input function: an overlong value an
                    // error (parse_value's cut is an explicit cast's).
                    const bool sized = (col.type.id == TypeId::varchar || col.type.id == TypeId::bpchar) && col.type.mod >= 0;
                    auto parsed = parse_value(*v, sized ? SqlType{col.type.id} : col.type, row_pool);
                    if (parsed && sized) parsed = cast(*parsed, col.type, row_pool, true);
                    if (!parsed) {
                        if (o.on_error == CopyOnError::stop) return placed(std::move(parsed.error()));
                        if (o.on_error == CopyOnError::set_null) {
                            // A row counted once, each column's NOTICE (Q-R21:
                            // counted a column).
                            out = Value::null_of(col.type.id);
                            if (!nulled) skipped++;
                            nulled = true;
                            if (o.log_verbosity == CopyVerbosity::verbose) {
                                p.notices.push_back(Notice{"NOTICE", "00000",
                                                           std::format("setting to null due to data type incompatibility at line {} for column \"{}\": \"{}\"",
                                                                       rd.lineno, col.name, copy_printout(*v)),
                                                           {}, std::format("COPY {}", rel)});
                            }
                        }
                        else {
                            skipped++;
                            if (o.log_verbosity == CopyVerbosity::verbose) {
                                p.notices.push_back(Notice{"NOTICE", "00000",
                                                           std::format("skipping row due to data type incompatibility at line {} for column \"{}\": \"{}\"",
                                                                       rd.lineno, col.name, copy_printout(*v)),
                                                           {}, std::format("COPY {}", rel)});
                            }
                            skip = true;
                            break;
                        }
                    }
                    else {
                        out = *parsed;
                    }
                }
                att = nullptr;
                attval.reset();
            }
            att = nullptr;
            attval.reset();
        }
        if (skip) {
            if (o.reject_limit > 0 && skipped > o.reject_limit) {
                return placed(std::move(sql_error("22P02", std::format("skipped more than REJECT_LIMIT ({}) rows due to data type "
                                                                       "incompatibility", o.reject_limit)).error()));
            }
            continue;
        }
        for (size_t i = 0; i < t->cols.size(); i++) {
            if (copied[i]) continue;
            if (defaults[i]) {
                COPY_TRY(dv, eval(*defaults[i], RowRef{}, ctx));
                row[i] = dv;
            }
            else {
                row[i] = Value::null_of(t->cols[i].type.id);
            }
        }
        if (where) {
            COPY_TRY(keep, eval(*where, row, ctx));
            if (keep.null || !keep.b) continue;
        }
        if (auto c = check_row(*t, row, checks, ctx); !c) return placed(std::move(c.error()));
        LOGOS_TRY(uint32_t at, rows.append(row));
        (void)at;
        linenos.push_back(rd.lineno);
        if (done) break;
    }
#undef COPY_TRY
    LOGOS_TRY_VOID(rd.drain());
    Returner ret;
    rd.line_valid = false;
    LOGOS_TRY_VOID(insert_rows(p, ctx, *t, rows, ret, [&](Error&& e, size_t i) {
        return with_context(std::move(e), std::format("COPY {}, line {}", rel, linenos[i]));
    }));
    if (skipped > 0 && o.log_verbosity != CopyVerbosity::silent) {
        const bool ignore = o.on_error == CopyOnError::ignore;
        std::string m = ignore ? std::format("{} {} skipped due to data type incompatibility", skipped,
                                             skipped == 1 ? "row was" : "rows were")
                               : std::format("in {} {}, columns were set to null due to data type incompatibility", skipped,
                                             skipped == 1 ? "row" : "rows");
        p.notices.push_back(Notice{"NOTICE", "00000", std::move(m), {}, {}});
    }
    return {};
}

// A data-changing statement's target that is no table (Q-R38: all were 42P01
// "does not exist"): a view's 55000 (no view is updatable here), a system
// catalog's 42501, another relation's 42809.
Unexpected no_dml_target(const Storage& st, const Stmt& s)
{
    const auto key = st.resolve(s.schema, s.name);
    const char* verb = s.kind == SK::insert ? "insert into" : s.kind == SK::update ? "update" : s.kind == SK::delete_ ? "delete from" : "truncate";
    if (!key.empty() && st.view(key)) {
        return sql_error_detail_hint("55000", std::format("cannot {} view \"{}\"", verb, s.name), "Views are not automatically updatable here.", "");
    }
    if (!key.empty() && st.external(key)) {
        return sql_error("42501", std::format("permission denied: \"{}\" is a system catalog", s.name));
    }
    if (!key.empty() && st.sequence(key) && s.kind != SK::truncate) {
        return sql_error("42809", std::format("cannot change sequence \"{}\"", s.name));
    }
    if (!key.empty()) return sql_error("42809", std::format("\"{}\" is not a table", s.name));
    return sql_error("42P01", std::format("relation \"{}\" does not exist", Storage::shown(s.schema, s.name)));
}

Expected<void> run_insert(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    auto t = st.table(st.resolve(s.schema, s.name));
    if (!t) return no_dml_target(st, s);
    std::vector<int> target;
    if (s.cols.empty()) {
        for (size_t i = 0; i < t->cols.size(); i++) target.push_back(int(i));
    }
    else {
        for (const auto& c: s.cols) {
            const int i = t->find(c);
            if (i < 0) {
                return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", c, t->name));
            }
            if (std::find(target.begin(), target.end(), i) != target.end()) {
                return sql_error("42701", std::format("column \"{}\" specified more than once", c));
            }
            target.push_back(i);
        }
    }

    TextPool& pool = p.plan_pool;
    Binder b(st, pool, p.param_types);
    const Query& q = *s.query;
    Returner ret;
    LOGOS_TRY_VOID(ret.init(p, b, *t, s));
    LOGOS_TRY(auto checks, b.bind_checks(*t));

    // The rows: a VALUES list is bound against the columns' types, a query
    // is converted by assignment.
    std::vector<std::vector<BExprP>> value_rows;
    PlanP plan;
    const bool plain_values = q.is_values && q.order.empty() && !q.limit && !q.offset && q.with.empty();
    // Without a column list: the first N columns, N the rows' width
    // (PostgreSQL's; more than the table has is an error below).
    if (s.cols.empty()) {
        size_t width = target.size();
        if (plain_values && !q.values.empty()) {
            width = q.values[0].size();
        }
        else if (!plain_values) {
            LOGOS_TRY(plan, b.bind_query(q));
            width = plan->types.size();
        }
        if (width < target.size()) target.resize(width);
    }
    if (plain_values) {
        for (const auto& row: q.values) {
            if (row.size() != q.values[0].size()) {
                return sql_error("42601", "VALUES lists must all be the same length");
            }
            if (row.size() > target.size()) {
                return sql_error("42601", "INSERT has more expressions than target columns");
            }
            if (row.size() < target.size()) {
                return sql_error("42601", "INSERT has more target columns than expressions");
            }
            std::vector<BExprP> r;
            for (size_t i = 0; i < row.size(); i++) {
                const auto& col = t->cols[size_t(target[i])];
                if (row[i]->kind == ast::EK::default_) {
                    LOGOS_TRY(auto e, column_default(b, col));
                    r.push_back(e);
                    continue;
                }
                if (col.identity == 'a' && !s.overriding) return insert_into_always(col);
                if (col.identity && s.overriding == 'u') {
                    // OVERRIDING USER VALUE: the sequence's (the value bound, not used).
                    LOGOS_TRY(auto e, column_default(b, col));
                    r.push_back(e);
                    continue;
                }
                LOGOS_TRY(auto e, b.bind_scalar(*row[i]));
                LOGOS_TRY(e, b.coerce_assign(e, col.type, col.name));
                r.push_back(e);
            }
            value_rows.push_back(std::move(r));
        }
    }
    else {
        if (!plan) {
            LOGOS_TRY(plan, b.bind_query(q));
        }
        if (plan->types.size() > target.size()) {
            return sql_error("42601", "INSERT has more expressions than target columns");
        }
        // SQ3: a query's rows into an ALWAYS identity column; OVERRIDING
        // USER VALUE's columns their sequences' (below, as not given).
        for (size_t i = 0; i < std::min(target.size(), plan->types.size()); i++) {
            const auto& col = t->cols[size_t(target[i])];
            if (col.identity == 'a' && !s.overriding) return insert_into_always(col);
        }
        if (plan->types.size() < target.size()) {
            return sql_error("42601", "INSERT has more target columns than expressions");
        }
        auto pr = std::make_shared<Plan>();
        pr->kind = PK::project;
        pr->in = plan;
        for (size_t i = 0; i < target.size(); i++) {
            auto c = std::make_shared<BExpr>();
            c->kind = BK::column;
            c->index = int(i);
            c->type = plan->types[i];
            set_key(*c);
            const auto& col = t->cols[size_t(target[i])];
            LOGOS_TRY(auto e, b.coerce_assign(c, col.type, col.name));
            pr->exprs.push_back(e);
            pr->types.push_back(col.type);
            pr->names.push_back(col.name);
        }
        plan = pr;
    }

    // Defaults of the columns not given; OVERRIDING USER VALUE's identity
    // columns of a query's rows (SQ3: the given value dropped).
    std::vector<BExprP> defaults(t->cols.size());
    std::vector<uint8_t> overridden(t->cols.size());
    for (size_t i = 0; i < t->cols.size(); i++) {
        const auto& col = t->cols[i];
        if (!plain_values && s.overriding == 'u' && col.identity) overridden[i] = 1;
        if (!overridden[i] && std::find(target.begin(), target.end(), int(i)) != target.end()) continue;
        if (col.default_) {
            LOGOS_TRY(auto e, b.bind_scalar(*col.default_));
            LOGOS_TRY(defaults[i], b.coerce_assign(e, col.type, col.name));
        }
    }
    if (p.describing) return {};
    LOGOS_TRY_VOID(settle_params(p));

    // The new rows, then the checks, then the writes.
    std::optional<Error> failed;
    Rows rows(types_of(*t));
    Row row(t->cols.size());
    auto make_row = [&](RowRef given) -> Expected<bool> {
        for (size_t i = 0; i < t->cols.size(); i++) {
            if (defaults[i]) {
                LOGOS_TRY(row[i], eval(*defaults[i], RowRef{}, ctx));
            }
            else {
                row[i] = Value::null_of(t->cols[i].type.id);
            }
        }
        for (size_t i = 0; i < target.size(); i++) {
            if (!overridden[size_t(target[i])]) row[size_t(target[i])] = given[i];
        }
        // A row's CHECK or NOT NULL failing: the rows before it go on to their
        // keys first, PostgreSQL's row at a time (Q-R38: this error came
        // before an earlier row's 23505).
        if (auto c = check_row(*t, row, checks, ctx); !c) {
            failed = std::move(c.error());
            return false;
        }
        LOGOS_TRY(uint32_t n, rows.append(row));
        (void)n;
        return true;
    };
    if (plain_values) {
        Row given;
        for (const auto& r: value_rows) {
            given.clear();
            for (const auto& e: r) {
                LOGOS_TRY(auto v, eval(*e, RowRef{}, ctx));
                given.push_back(v);
            }
            LOGOS_TRY(bool ok, make_row(given));
            if (!ok) break;
        }
    }
    else {
        LOGOS_TRY(bool ok, run(*plan, ctx, make_row));
        (void)ok;
    }
    if (s.on_conflict) {
        LOGOS_TRY_VOID(insert_on_conflict(p, ctx, b, *t, rows, ret, checks));
        if (failed) return std::unexpected(std::move(*failed));
        return {};
    }

    LOGOS_TRY_VOID(insert_rows(p, ctx, *t, rows, ret, {}, failed ? &*failed : nullptr));
    p.changes = int64_t(rows.size());
    return {};
}

Expected<void> run_update_delete(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    auto t = st.table(st.resolve(s.schema, s.name));
    if (!t) return no_dml_target(st, s);
    Binder b(st, p.plan_pool, p.param_types);
    BExprP where;
    // The columns WHERE reads (a prefilter's, below).
    auto where_used = std::make_shared<std::vector<uint8_t>>(t->cols.size(), uint8_t(0));
    if (s.where) {
        LOGOS_TRY(where, b.bind_over_table(*s.where, *t, s.alias, where_used));
        if (where->type.id != TypeId::boolean) {
            return sql_error("42804", std::format("argument of WHERE must be type boolean, not type {}", type_name(where->type)));
        }
    }
    std::vector<std::pair<int, BExprP>> sets;
    for (const auto& [name, e]: s.sets) {
        const int i = t->find(name);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", name, t->name));
        }
        for (const auto& x: sets) {
            if (x.first == i) return sql_error("42601", std::format("multiple assignments to same column \"{}\"", name));
        }
        if (e->kind == ast::EK::default_) {
            LOGOS_TRY(auto be, column_default(b, t->cols[size_t(i)]));
            sets.emplace_back(i, be);
            continue;
        }
        if (t->cols[size_t(i)].identity == 'a') return update_always(t->cols[size_t(i)]);
        LOGOS_TRY(auto be, b.bind_over_table(*e, *t, s.alias));
        LOGOS_TRY(be, b.coerce_assign(be, t->cols[size_t(i)].type, name));
        sets.emplace_back(i, be);
    }
    Returner ret;
    LOGOS_TRY_VOID(ret.init(p, b, *t, s));
    LOGOS_TRY(auto checks, b.bind_checks(*t));
    if (p.describing) return {};
    LOGOS_TRY_VOID(settle_params(p));

    // The table read first (the statement writes to it): the rows an index
    // finds by WHERE's equalities (C5), else the table whole; the rows hit,
    // their new values, and the rows kept when a key has no index (6.3).
    bool keep_whole = false;
    for (const auto& u: t->uniques) keep_whole |= !u.ctr && s.kind == SK::update;
    IndexRead by_index;
    if (where && !keep_whole) {
        by_index = choose_index(st, *t, column_equalities(where), SIZE_MAX, column_ranges(where));
    }
    std::pair<Rows, std::vector<int64_t>> table{Rows(types_of(*t)), {}};
    if (by_index.ctr) {
        LOGOS_TRY(auto hits, index_row_ids(st, by_index.ctr, by_index.vals, by_index.lo, by_index.lo_strict, by_index.hi,
                                           by_index.hi_strict, by_index.in_items, RowRef{}, ctx));
        LOGOS_TRY(table, st.read(*t, hits));
    }
    else if (where && !keep_whole && t->large) {
        // A table with values moved out (T6): the rows WHERE hits found
        // reading only its columns, then read whole (Q-R8: a row's UPDATE read
        // every large value of the table into memory).
        std::vector<int64_t> hits;
        LOGOS_TRY_VOID(st.stream(*t, [&](int64_t id, RowRef r) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            LOGOS_TRY(bool hit, eval_pred(*where, r, ctx));
            if (hit) hits.push_back(id);
            return true;
        }, where_used.get()));
        LOGOS_TRY(table, st.read(*t, hits));
    }
    else {
        // The table whole, polling (P-R4: as a scan's).
        LOGOS_TRY_VOID(st.stream(*t, [&](int64_t id, RowRef row) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            LOGOS_TRY(uint32_t n, table.first.append(row));
            (void)n;
            table.second.push_back(id);
            return true;
        }));
    }
    const auto& [all, all_ids] = table;
    const auto types = types_of(*t);
    Rows olds(types), news(types), kept(types);
    std::vector<int64_t> ids;
    bool keep_needed = false;
    for (const auto& u: t->uniques) keep_needed |= !u.ctr;
    Row r(t->cols.size()), nr(t->cols.size());
    for (size_t i = 0; i < all.size(); i++) {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        all.decode(i, r);
        bool hit = true;
        if (where) {
            LOGOS_TRY(hit, eval_pred(*where, r, ctx));
        }
        if (!hit) {
            if (s.kind == SK::update && keep_needed) {
                LOGOS_TRY(uint32_t n, kept.append(r));
                (void)n;
            }
            continue;
        }
        ids.push_back(all_ids[i]);
        LOGOS_TRY(uint32_t n1, olds.append(r));
        (void)n1;
        if (s.kind == SK::delete_) continue;
        nr = r;
        for (const auto& [c, e]: sets) {
            LOGOS_TRY(nr[size_t(c)], eval(*e, r, ctx));
        }
        LOGOS_TRY_VOID(check_row(*t, nr, checks, ctx));
        LOGOS_TRY(uint32_t n2, news.append(nr));
        (void)n2;
    }

    if (s.kind == SK::delete_) {
        // RETURNING before the writes (Q-R4): its subqueries read the table
        // as the statement found it (PostgreSQL's snapshot), not as the
        // removals left it.
        for (size_t i = 0; i < ids.size(); i++) {
            olds.decode(i, r);
            LOGOS_TRY_VOID(ret.add(p, r, ctx));
        }
        for (size_t i = 0; i < ids.size(); i++) {
            if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            olds.decode(i, r);
            LOGOS_TRY_VOID(st.remove(*t, ids[i], r));
        }
        p.changes = int64_t(ids.size());
        return {};
    }

    // Unique keys over the state after the update: the changed rows' new keys
    // among themselves, and against the rows not changed (by the index, or
    // the rows kept by the scan).
    std::unordered_set<int64_t> changed_ids(ids.begin(), ids.end());
    for (const auto& u: t->uniques) {
        RowSet set = key_set(*t, u);
        if (!u.ctr) {
            for (size_t i = 0; i < kept.size(); i++) {
                kept.decode(i, r);
                if (auto k = key_of(u, r)) {
                    LOGOS_TRY(bool fresh, set.insert(*k));
                    (void)fresh;
                }
            }
        }
        for (size_t i = 0; i < news.size(); i++) {
            news.decode(i, nr);
            if (auto k = key_of(u, nr)) {
                LOGOS_TRY(bool fresh, set.insert(*k));
                if (!fresh) return duplicate(*t, u, nr);
                if (u.ctr) {
                    LOGOS_TRY(auto found, st.lookup(u.ctr, *k));
                    for (auto x: found) {
                        if (!changed_ids.contains(x)) return duplicate(*t, u, nr);
                    }
                }
            }
        }
    }
    // RETURNING before the writes (Q-R4), as DELETE's.
    for (size_t i = 0; i < ids.size(); i++) {
        news.decode(i, nr);
        LOGOS_TRY_VOID(ret.add(p, nr, ctx));
    }
    // Rows whose RID changes (a clustered table's key) are removed first, then
    // inserted: one moving onto another's old key finds it gone (T-f).
    std::vector<uint8_t> moved(ids.size());
    for (size_t i = 0; i < ids.size(); i++) {
        if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        olds.decode(i, r);
        news.decode(i, nr);
        if (st.moves(*t, r, nr)) {
            moved[i] = 1;
            LOGOS_TRY_VOID(st.remove(*t, ids[i], r));
        }
    }
    for (size_t i = 0; i < ids.size(); i++) {
        if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        olds.decode(i, r);
        news.decode(i, nr);
        if (moved[i]) {
            LOGOS_TRY(const int64_t id, st.insert(*t, nr));
            (void)id;
        }
        else {
            LOGOS_TRY(const int64_t id, st.update(*t, ids[i], nr, r));
            (void)id;
        }
    }
    p.changes = int64_t(ids.size());
    return {};
}

// An identifier as SQL text: quoted when it is not a plain lower-case name.

// The schema a CREATE makes its relation in (docs/sql-temp-tables-design.md):
// a temporary one's is the session's temporary schema, made on the first.
Expected<uint64_t> creation_schema(Storage& st, const Stmt& s, bool temp, bool implied = false)
{
    const bool own = s.schema == "pg_temp" || (!s.schema.empty() && st.temp() && s.schema == st.temp()->name);
    if (st.other_temp(s.schema)) {
        return sql_error_at("42P16", "cannot create relations in temporary schemas of other sessions", s.name_pos);
    }
    if (temp && !s.schema.empty() && !own) {
        // (A view made temporary by what it reads: no position, PostgreSQL's.)
        if (implied) return sql_error("42P16", "cannot create temporary relation in non-temporary schema");
        return sql_error_at("42P16", "cannot create temporary relation in non-temporary schema", s.name_pos);
    }
    if (temp || own) return st.temp_creation_schema();
    if (s.on_commit) return sql_error("42P16", "ON COMMIT can only be used on temporary tables");
    // The path's first schema that exists, "pg_temp" the session's temporary
    // one (Q-R27: skipped); pg_catalog refused, PostgreSQL's.
    if (s.schema.empty()) {
        for (const auto& n: st.search_path()) {
            if (n == "pg_temp") return st.temp_creation_schema();
            if (n == "$user" || st.schema_oid(n)) break;   // the storage's choice
        }
    }
    LOGOS_TRY(uint64_t oid, st.creation_schema(s.schema));
    if (st.schema_oid("pg_catalog") == oid) {
        return sql_error_detail("42501", std::format("permission denied to create \"pg_catalog.{}\"", s.name),
                                "System catalog modifications are currently disallowed.");
    }
    return oid;
}

// A temporary table's ON COMMIT action kept by the session's schema.
void keep_on_commit(Storage& st, const Stmt& s, const Table& t)
{
    if (s.on_commit != 'd' && s.on_commit != 'x') return;
    st.temp()->on_commit[rel_key(t.schema, t.name)] =
        TempSchema::Action{s.on_commit == 'd' ? TempSchema::OnCommit::delete_rows : TempSchema::OnCommit::drop, t.oid};
}

// CREATE TABLE ... AS: a table of the query's columns (unknown types as text),
// its rows the query's. The catalog keeps the table's columns as a CREATE
// TABLE, not the query (a load does not run it again).
Expected<void> create_table_as(Prepared& p, Ctx& ctx)
{
    auto& st = *ctx.st;
    const Stmt& s = *p.stmt;
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    LOGOS_TRY(auto plan, b.bind_query(*s.query));
    if (s.names.size() > plan->types.size()) {
        return sql_error("42601", "too many column names were specified");
    }
    auto t = std::make_shared<Table>();
    t->name = s.name;
    LOGOS_TRY(t->schema, creation_schema(st, s, s.temp));
    std::string sql = "CREATE TABLE " + sql_ident(s.name) + " (";
    for (size_t i = 0; i < plan->types.size(); i++) {
        Column col;
        col.name = i < s.names.size() ? s.names[i] : plan->names[i];
        col.type = plan->types[i].id == TypeId::unknown ? SqlType{TypeId::text} : plan->types[i];
        LOGOS_TRY_VOID(storable(col.name, col.type));
        if (t->find(col.name) >= 0) {
            return sql_error("42701", std::format("column \"{}\" specified more than once", col.name));
        }
        sql += (i ? ", " : "") + sql_ident(col.name) + " " + type_name(col.type);
        t->cols.push_back(std::move(col));
    }
    t->sql = sql + ")";

    std::vector<SqlType> types;
    for (const auto& c: t->cols) types.push_back(c.type);
    Rows rows(types);
    LOGOS_TRY(bool done, run(*plan, ctx, [&](RowRef row) -> Expected<bool> {
        LOGOS_TRY(uint32_t n, rows.append(row));
        (void)n;
        return true;
    }));
    (void)done;
    number_columns(*t);
    LOGOS_TRY_VOID(st.create_table(t));
    keep_on_commit(st, s, *t);
    auto tab = st.table(rel_key(t->schema, t->name));
    // COPY FREEZE's rule: created here (Q-R30: CREATE TABLE AS's was not).
    p.engine->created_in[tab->oid] = p.engine->current_sub();
    if (rows.size() > 0) {
        LOGOS_TRY_VOID(st.append_rows(*tab, rows.size(), [&](size_t i, Row& r) { rows.decode(i, r); }));
    }
    p.changes = int64_t(rows.size());
    return {};
}

// Relations dropped (DROP TABLE | VIEW | INDEX, DROP SCHEMA): RESTRICT
// refuses while a view not dropped with them reads one (T7's reverse
// references); CASCADE drops those views and the views that read them first,
// the later made first, then the relations.
// A relation as PostgreSQL's notices name it: its kind, its name, qualified
// when the search path does not find it.
std::string described(Storage& st, const std::string& key)
{
    const auto* v = st.view(key);
    auto t = st.table(key);
    auto q = st.sequence(key);
    const std::string name = v ? v->name : t ? t->name : q ? q->name : key;
    const std::string shown = st.resolve("", name) == key ? sql_ident(name) : sql_ident(st.schema_name(key_schema(key))) + "." + sql_ident(name);
    return std::string(v ? "view " : q ? "sequence " : "table ") + shown;
}

// A view's columns as its query binds now: names (its own list's first),
// types; none when it does not bind.
struct ViewShape {
    std::vector<std::string> names;
    std::vector<std::pair<TypeId, TypeId>> types;
    bool operator==(const ViewShape&) const = default;
};

std::optional<ViewShape> view_shape(Storage& st, const View& v)
{
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    auto p = b.bind_query(*v.query);
    if (!p) return std::nullopt;
    ViewShape r{(*p)->names, {}};
    for (size_t i = 0; i < v.cols.size() && i < r.names.size(); i++) r.names[i] = v.cols[i];
    for (const auto& t: (*p)->types) r.types.emplace_back(t.id, t.elem);
    return r;
}

// `dropped`: the relations dropped besides `keys` (CASCADE's), in the order
// they were made; with `all`, `keys`' tables and views too (DROP SCHEMA's).
// ---- sequences' links (docs/sql-sequences-design.md, SQ2)

// A serial column's sequence: <table>_<column>_seq (PostgreSQL's
// ChooseRelationName), of the column's type; its key. `also`: names the
// statement takes besides the catalog's.
// `opts`: an identity column's options (SQ3; its SEQUENCE NAME the name).
Expected<std::string> make_serial_sequence(Storage& st, uint64_t schema, const std::string& table, const std::string& column,
                                           TypeId type, const std::function<bool (const std::string&)>& also,
                                           std::span<const ast::SeqOpt> opts = {})
{
    std::vector<ast::SeqOpt> all(1);
    all[0].name = "as";
    all[0].type = ast::TypeName{std::string(sequence_type_name(type))};
    std::string name;
    for (const auto& o: opts) {
        if (o.name == "owned_by") {
            return sql_error_detail("0A000", "cannot change ownership of identity sequence",
                                    std::format("Sequence for column \"{}\" of table \"{}\" is owned by it.", column, table));
        }
        if (o.name != "sequence_name") {
            all.push_back(o);
            continue;
        }
        if (!name.empty()) return sql_error_at("42601", "conflicting or redundant options", o.pos);
        name = o.names.back();
        if (o.names.size() == 2) {
            const auto named = st.schema_oid(o.names[0]);
            if (!named) return sql_error("3F000", std::format("schema \"{}\" does not exist", o.names[0]));
            schema = *named;
        }
        if (name_taken(st, schema, name) || (also && also(name))) {
            return sql_error("42P07", std::format("relation \"{}\" already exists", name));
        }
    }
    if (name.empty()) {
        name = choose_name(table, column, "seq", [&](const std::string& n) {
            return name_taken(st, schema, n) || (also && also(n));
        });
    }
    LOGOS_TRY(auto def, sequence_of(all, nullptr, std::nullopt, nullptr));
    def.name = name;
    def.schema = schema;
    def.sql = sequence_sql(def, st.schema_name(schema));
    LOGOS_TRY_VOID(st.create_sequence(std::make_shared<Sequence>(std::move(def))));
    return rel_key(schema, name);
}

// A column's default of the sequence: its name as PostgreSQL shows a
// regclass (bare in public and the temporary schema).
ast::ExprP serial_default(const Storage& st, const Sequence& q)
{
    const auto schema = st.schema_name(q.schema);
    const bool bare = schema.empty() || schema == "public" || Storage::is_temp_schema(schema);
    return nextval_default(bare ? sql_ident(q.name) : sql_ident(schema) + "." + sql_ident(q.name));
}

// The sequence a column default is nextval of: nextval('name') or
// nextval('name'::regclass), a literal name; null for another default.
std::shared_ptr<const Sequence> default_sequence(const Storage& st, const ast::Expr* e)
{
    if (!e || e->kind != ast::EK::func || e->op != "nextval" || e->args.size() != 1 || !e->qual.empty()) return nullptr;
    const ast::Expr* a = e->args[0].get();
    // 'name' or 'name'::regclass: bound when the default is made. A text
    // ('name'::text) is looked up at each call: no dependency (PostgreSQL's;
    // S-R12: DROP SEQUENCE of it was refused).
    if (a && a->kind == ast::EK::cast) {
        if (a->type.name != "regclass" || a->args.empty()) return nullptr;
        a = a->args[0].get();
    }
    if (!a || a->kind != ast::EK::literal || a->lit != ast::Lit::string) return nullptr;
    const auto parts = name_parts(a->text);
    if (parts.empty() || parts.size() > 2) return nullptr;
    const auto key = parts.size() == 2 ? st.resolve(parts[0], parts[1]) : st.resolve({}, parts[0]);
    return key.empty() ? nullptr : st.sequence(key);
}

std::string seq_key(const Sequence& q) { return rel_key(q.schema, q.name); }

std::string column_named(const Table& t, int16_t attnum)
{
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (attnum_of(t, i) == attnum) return t.cols[i].name;
    }
    return {};
}

// The table's columns (one, or all) no longer defaults of any sequence.
Expected<void> unlink_defaults(Storage& st, uint64_t toid, std::optional<int16_t> attnum)
{
    for (const auto& q: st.contents().sequences) {
        auto d = q->defaults;
        std::erase_if(d, [&](const auto& x) { return x.first == toid && (!attnum || x.second == *attnum); });
        if (d.size() != q->defaults.size()) {
            LOGOS_TRY_VOID(st.relink_sequence(seq_key(*q), q->owner, q->owner_col, std::move(d), q->identity));
        }
    }
    return {};
}

// A column whose default is nextval of a sequence: its link.
Expected<void> link_default(Storage& st, uint64_t toid, int16_t attnum, const ast::Expr* def)
{
    auto q = default_sequence(st, def);
    if (!q) return {};
    auto d = q->defaults;
    if (std::ranges::find(d, std::pair{toid, attnum}) != d.end()) return {};
    d.emplace_back(toid, attnum);
    return st.relink_sequence(seq_key(*q), q->owner, q->owner_col, std::move(d), q->identity);
}

// A column's identity sequence (SQ3); null when none.
std::shared_ptr<const Sequence> identity_sequence(const Storage& st, uint64_t toid, int16_t attnum)
{
    for (const auto& q: st.contents().sequences) {
        if (q->identity && q->owner == toid && q->owner_col == attnum) return q;
    }
    return nullptr;
}

// The sequences the table (its column) owns: dropped with it, PostgreSQL's
// automatic dependency (no notice).
Expected<void> drop_owned(Storage& st, uint64_t toid, std::optional<int16_t> attnum)
{
    std::vector<std::string> keys;
    for (const auto& q: st.contents().sequences) {
        if (q->owner == toid && (!attnum || q->owner_col == *attnum)) keys.push_back(seq_key(*q));
    }
    for (const auto& k: keys) {
        LOGOS_TRY_VOID(st.drop_sequence(k));
    }
    return {};
}

// A table changed by an ALTER TABLE of its own (its SQL's next statement).
Expected<void> alter_by_text(Storage& st, const Table& t, const std::string& text)
{
    LOGOS_TRY(auto stmts, parse_sql(text));
    auto nt = std::make_shared<Table>(t);
    LOGOS_TRY_VOID(apply_alter(*nt, *stmts.at(0)));
    return st.redefine(rel_key(t.schema, t.name), nt);
}

Expected<void> drop_relations(Storage& st, const std::vector<std::string>& keys, bool cascade, const char* kind,
                              std::vector<std::string>* dropped = nullptr, bool all = false)
{
    // An identity column's sequence goes with its column only (SQ3: PostgreSQL's
    // internal dependency, CASCADE too).
    for (const auto& key: keys) {
        auto q = st.sequence(key);
        if (!q || !q->identity) continue;
        auto t = st.table_of_rid(q->owner);
        if (!t || std::find(keys.begin(), keys.end(), rel_key(t->schema, t->name)) != keys.end()) continue;
        const auto col = column_named(*t, q->owner_col);
        return sql_error_detail_hint("2BP01", std::format("cannot drop sequence {} because column {} of table {} requires it", q->name, col, t->name),
                                     "", std::format("You can drop column {} of table {} instead.", col, t->name));
    }
    std::vector<std::pair<std::string, uint64_t>> readers;
    // Without CASCADE: what depends on what, for the error's DETAIL (Q-R37;
    // reportDependentObjects'): (the dependent's oid, its line).
    std::vector<std::pair<uint64_t, std::string>> why;
    std::optional<std::string> refused;
    for (const auto& key: keys) {
        if (st.index(key)) continue;
        std::vector<std::string> todo{key};
        while (!todo.empty()) {
            const std::string at = std::move(todo.back());
            todo.pop_back();
            LOGOS_TRY(auto deps, st.dependents(at));
            for (auto& d: deps) {
                if (std::find(keys.begin(), keys.end(), d.first) != keys.end()) continue;
                if (!cascade && !refused) {
                    const auto* v = st.view(key);
                    auto t = st.table(key);
                    refused = std::format("cannot drop {} {} because other objects depend on it", kind,
                                          v ? v->name : t ? t->name : key);
                }
                if (std::find(readers.begin(), readers.end(), d) == readers.end()) {
                    if (!cascade) why.emplace_back(d.second, described(st, d.first) + " depends on " + described(st, at));
                    todo.push_back(d.first);
                    readers.push_back(std::move(d));
                }
            }
        }
    }
    // A sequence's defaults (SQ2): a column's default of a table not dropped
    // with it depends on it; CASCADE drops the default.
    std::vector<std::pair<std::shared_ptr<const Table>, int16_t>> lost_defaults;
    // The sequences dropped: those named, and those a table dropped owns
    // (their dependents are the table's: the error names the table).
    std::vector<std::pair<std::shared_ptr<const Sequence>, std::string>> seqs_gone;
    for (const auto& key: keys) {
        if (auto q = st.sequence(key)) seqs_gone.emplace_back(q, std::format("sequence {}", q->name));
        else if (auto t = st.table(key)) {
            for (const auto& q: st.contents().sequences) {
                if (q->owner == t->oid) seqs_gone.emplace_back(q, std::format("{} {}", kind, t->name));
            }
        }
    }
    for (const auto& [q, whose]: seqs_gone) {
        for (const auto& [toid, attnum]: q->defaults) {
            auto t = st.table_of_rid(toid);
            if (!t || std::find(keys.begin(), keys.end(), rel_key(t->schema, t->name)) != keys.end()) continue;
            if (!cascade && !refused) refused = std::format("cannot drop {} because other objects depend on it", whose);
            if (!cascade) why.emplace_back(q->oid, std::format("default value for column {} of table {} depends on sequence {}",
                                                              column_named(*t, attnum), t->name, q->name));
            lost_defaults.emplace_back(t, attnum);
        }
    }
    if (refused) {
        std::ranges::sort(why);
        std::string detail;
        for (const auto& [oid, line]: why) detail += (detail.empty() ? "" : "\n") + line;
        return sql_error_detail_hint("2BP01", std::move(*refused), detail, "Use DROP ... CASCADE to drop the dependent objects too.");
    }
    if (dropped) {
        std::vector<std::pair<uint64_t, std::string>> named;
        for (const auto& d: readers) named.emplace_back(d.second, described(st, d.first));
        if (all) {
            for (const auto& key: keys) {
                if (const auto* v = st.view(key)) named.emplace_back(v->oid, described(st, key));
                else if (auto t = st.table(key)) named.emplace_back(t->oid, described(st, key));
                else if (auto q = st.sequence(key)) {
                    // One its table owns goes with the table, unnamed (PostgreSQL's automatic dependency).
                    auto owner = q->owner ? st.table_of_rid(q->owner) : nullptr;
                    if (owner && std::find(keys.begin(), keys.end(), rel_key(owner->schema, owner->name)) != keys.end()) continue;
                    named.emplace_back(q->oid, described(st, key));
                }
            }
        }
        std::ranges::sort(named);
        for (auto& [oid, d]: named) dropped->push_back(std::move(d));
        for (const auto& [t, attnum]: lost_defaults) {
            dropped->push_back(std::format("default value for column {} of table {}", column_named(*t, attnum), t->name));
        }
    }
    for (const auto& [t, attnum]: lost_defaults) {
        auto now = st.table_of_rid(t->oid);
        if (!now) continue;
        LOGOS_TRY_VOID(alter_by_text(st, *now, std::format("ALTER TABLE {}.{} ALTER COLUMN {} DROP DEFAULT",
                                                           sql_ident(st.schema_name(now->schema)), sql_ident(now->name),
                                                           sql_ident(column_named(*now, attnum)))));
    }
    std::ranges::sort(readers, std::greater<>{}, [](const auto& d) { return d.second; });
    for (const auto& d: readers) {
        if (st.view(d.first)) {
            LOGOS_TRY_VOID(st.drop_view(d.first));
        }
    }
    // The views among them first, the later made first: one may read another.
    std::vector<std::pair<uint64_t, std::string>> views;
    for (const auto& key: keys) {
        if (const auto* v = st.view(key)) views.emplace_back(v->oid, key);
    }
    std::ranges::sort(views, std::greater<>{});
    for (const auto& [oid, key]: views) {
        LOGOS_TRY_VOID(st.drop_view(key));
    }
    for (const auto& key: keys) {
        if (auto t = st.table(key)) {
            const uint64_t toid = t->oid;
            LOGOS_TRY_VOID(st.drop_table(key));
            // Its sequences go with it; its defaults' links too.
            LOGOS_TRY_VOID(drop_owned(st, toid, std::nullopt));
            LOGOS_TRY_VOID(unlink_defaults(st, toid, std::nullopt));
        }
        else if (st.index(key)) {
            LOGOS_TRY_VOID(st.drop_index(key));
        }
        else if (st.sequence(key)) {
            LOGOS_TRY_VOID(st.drop_sequence(key));   // (dropped with its table above: not there)
        }
    }
    return {};
}

// PostgreSQL's command tag of a statement run (CommandComplete's; psql prints it).
std::string command_tag(const Stmt& s, int64_t changes, int64_t rows, bool was_aborted)
{
    auto kind_word = [&]() -> std::string {
        const std::string& k = s.object_kind;
        return k == "view" ? "VIEW" : k == "index" ? "INDEX" : k == "sequence" ? "SEQUENCE" : "TABLE";
    };
    switch (s.kind) {
        case SK::select: return std::format("SELECT {}", rows);
        case SK::explain: return "EXPLAIN";
        case SK::show: return "SHOW";
        case SK::insert: return std::format("INSERT 0 {}", changes);
        case SK::update: return std::format("UPDATE {}", changes);
        case SK::delete_: return std::format("DELETE {}", changes);
        case SK::create_table: return s.query ? std::format("SELECT {}", changes) : "CREATE TABLE";
        case SK::drop_table: return "DROP TABLE";
        case SK::create_index: return "CREATE INDEX";
        case SK::drop_index: return "DROP INDEX";
        case SK::create_view: return "CREATE VIEW";
        case SK::drop_view: return "DROP VIEW";
        case SK::create_sequence: return "CREATE SEQUENCE";
        case SK::alter_sequence: return "ALTER SEQUENCE";
        case SK::drop_sequence: return "DROP SEQUENCE";
        case SK::begin: {
            // START TRANSACTION's own tag (PostgreSQL's; S-R12).
            const auto w = s.text.find_first_not_of(" \t\r\n");
            const bool start = w != std::string::npos && s.text.size() >= w + 5
                && std::ranges::equal(std::string_view(s.text).substr(w, 5), std::string_view("start"),
                                      [](char a, char b) { return (a | 0x20) == b; });
            return start ? "START TRANSACTION" : "BEGIN";
        }
        case SK::commit: return was_aborted ? "ROLLBACK" : "COMMIT";
        case SK::rollback: return "ROLLBACK";
        case SK::savepoint: return "SAVEPOINT";
        case SK::rollback_to: return "ROLLBACK";
        case SK::release: return "RELEASE";
        case SK::truncate: return "TRUNCATE TABLE";
        case SK::rename: return "ALTER " + kind_word();
        case SK::alter_table: return "ALTER TABLE";
        case SK::create_schema: return "CREATE SCHEMA";
        case SK::drop_schema: return "DROP SCHEMA";
        case SK::set: return s.values.empty() && s.text.size() >= 5 && (s.text[0] == 'r' || s.text[0] == 'R') ? "RESET" : "SET";
        case SK::checkpoint: return "CHECKPOINT";
        case SK::create_database: return "CREATE DATABASE";
        case SK::drop_database: return "DROP DATABASE";
        case SK::alter_database: return "ALTER DATABASE";
        case SK::listen: return "LISTEN";
        case SK::unlisten: return "UNLISTEN";
        case SK::notify: return "NOTIFY";
        case SK::copy: return std::format("COPY {}", changes);
        case SK::discard: {
            std::string w = s.object_kind;
            for (char& c: w) c = char(std::toupper(uint8_t(c)));
            return "DISCARD " + w;
        }
        case SK::deallocate: return s.name.empty() ? "DEALLOCATE ALL" : "DEALLOCATE";
        case SK::prepare: return "PREPARE";
        case SK::execute: return "EXECUTE";
        case SK::declare_cursor: return "DECLARE CURSOR";
        case SK::fetch: return std::format("{} {}", s.fetch.move ? "MOVE" : "FETCH", s.fetch.move ? changes : rows);
        case SK::close_cursor: return s.name.empty() ? "CLOSE CURSOR ALL" : "CLOSE CURSOR";
        case SK::maintenance: {
            std::string w = s.object_kind;
            for (char& c: w) c = char(std::toupper(uint8_t(c)));
            return w;
        }
        case SK::set_transaction: return "SET";
    }
    return "";
}

// A notice of the statement's run (S2).
void notice(Prepared& p, std::string_view state, std::string message, std::string detail = {}, const char* severity = "NOTICE")
{
    p.notices.push_back(Notice{severity, std::string(state), std::move(message), std::move(detail)});
}

// PostgreSQL's notice of a CASCADE's drops: one named, or their count and
// each in its DETAIL.
void cascade_notice(Prepared& p, const std::vector<std::string>& dropped)
{
    if (dropped.empty()) return;
    if (dropped.size() == 1) {
        notice(p, "00000", "drop cascades to " + dropped[0]);
        return;
    }
    std::string detail;
    for (const auto& d: dropped) detail += (detail.empty() ? "" : "\n") + ("drop cascades to " + d);
    notice(p, "00000", std::format("drop cascades to {} other objects", dropped.size()), std::move(detail));
}

// The session's temporary relations dropped, their schema too (DISCARD TEMP,
// the session's end); the schema's name kept for the next.
Expected<void> discard_temp(Storage& st)
{
    const auto t = st.temp();
    if (!t) return {};
    t->on_commit.clear();
    if (t->name.empty()) return {};
    const auto oid = st.schema_oid(t->name);
    if (!oid) return {};
    LOGOS_TRY_VOID(drop_relations(st, st.relations_in(*oid), true, "schema", nullptr, true));
    return st.drop_schema(t->name);
}

// The ON COMMIT actions kept by the tables' keys: a renamed table's moved to
// its new key (Q-R26: its action was lost), a gone one's forgotten.
void rekey_on_commit(Storage& st, TempSchema& t)
{
    std::optional<Storage::Contents> all;
    std::vector<std::pair<std::string, TempSchema::Action>> moved;
    for (auto it = t.on_commit.begin(); it != t.on_commit.end();) {
        auto tab = st.table(it->first);
        if (tab && tab->oid == it->second.rid) {
            ++it;
            continue;
        }
        if (!all) all = st.contents();
        for (const auto& x: all->tables) {
            if (x->oid == it->second.rid) {
                moved.emplace_back(rel_key(x->schema, x->name), it->second);
                break;
            }
        }
        it = t.on_commit.erase(it);
    }
    for (auto& [k, a]: moved) t.on_commit.insert_or_assign(std::move(k), a);
}

// A commit's ON COMMIT actions, in its transaction before the store's commit:
// DELETE ROWS's tables emptied, DROP's dropped (an action of a table gone forgotten).
Expected<void> on_commit_actions(Storage& st)
{
    const auto t = st.temp();
    if (!t) return {};
    if (!t->on_commit.empty()) rekey_on_commit(st, *t);
    for (auto it = t->on_commit.begin(); it != t->on_commit.end();) {
        auto tab = st.table(it->first);
        if (!tab || tab->oid != it->second.rid) {
            it = t->on_commit.erase(it);
            continue;
        }
        if (it->second.what == TempSchema::OnCommit::delete_rows) {
            LOGOS_TRY_VOID(st.truncate(*tab));
            ++it;
            continue;
        }
        const std::string key = it->first;
        it = t->on_commit.erase(it);
        LOGOS_TRY_VOID(drop_relations(st, {key}, true, "table"));
    }
    return {};
}

// After a rollback: the actions of tables it took away forgotten.
void forget_rolled_back(Storage& st)
{
    const auto t = st.temp();
    if (t && !t->on_commit.empty()) rekey_on_commit(st, *t);
}

Expected<void> reset_all(Engine& e, bool user);

// DROP of another kind's relation: PostgreSQL's hint of the right DROP.
std::string drop_hint(const Storage& st, const std::string& key)
{
    if (st.table(key)) return "Use DROP TABLE to remove a table.";
    if (st.view(key)) return "Use DROP VIEW to remove a view.";
    if (st.index(key)) return "Use DROP INDEX to remove an index.";
    if (st.sequence(key)) return "Use DROP SEQUENCE to remove a sequence.";
    return {};
}

// CREATE SEQUENCE (docs/sql-sequences-design.md, SQ1).
// OWNED BY table.column | NONE: the column's table RID and attnum (0: NONE),
// PostgreSQL's process_owned_by checks.
Expected<std::pair<uint64_t, int16_t>> owned_by_of(const Storage& st, const ast::SeqOpt& o, uint64_t seq_schema)
{
    if (o.names.size() == 1 && o.names[0] == "none") return std::pair<uint64_t, int16_t>{0, 0};
    if (o.names.size() < 2 || o.names.size() > 3) {
        return sql_error_detail_hint("42601", "invalid OWNED BY option", "", "Specify OWNED BY table.column or OWNED BY NONE.");
    }
    const std::string column = o.names.back();
    const std::string schema = o.names.size() == 3 ? o.names[0] : std::string();
    const std::string table = o.names[o.names.size() - 2];
    const auto key = st.resolve(schema, table);
    if (key.empty()) return sql_error("42P01", std::format("relation \"{}\" does not exist", Storage::shown(schema, table)));
    auto t = st.table(key);
    if (!t) {
        // PostgreSQL's DETAIL names the kind (S-R12).
        const char* kind = st.index(key) ? "indexes" : st.view(key) ? "views" : st.sequence(key) ? "sequences" : nullptr;
        if (kind) {
            return sql_error_detail("42809", std::format("sequence cannot be owned by relation \"{}\"", table),
                                    std::format("This operation is not supported for {}.", kind));
        }
        return sql_error("42809", std::format("sequence cannot be owned by relation \"{}\"", table));
    }
    if (t->schema != seq_schema) return sql_error("55000", "sequence must be in same schema as table it is linked to");
    const int i = t->find(column);
    if (i < 0) return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", column, table));
    return std::pair<uint64_t, int16_t>{t->oid, attnum_of(*t, size_t(i))};
}

Expected<void> create_sequence(Prepared& p)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    LOGOS_TRY(uint64_t schema, creation_schema(st, s, s.temp));
    if (name_taken(st, schema, s.name)) {
        if (s.if_not_exists) {
            notice(p, "42P07", std::format("relation \"{}\" already exists, skipping", s.name));
            return {};
        }
        return sql_error("42P07", std::format("relation \"{}\" already exists", s.name));
    }
    LOGOS_TRY(auto def, sequence_of(s.seq, nullptr, std::nullopt, nullptr));
    auto q = std::make_shared<Sequence>(std::move(def));
    q->name = s.name;
    q->schema = schema;
    q->sql = sequence_sql(*q, st.schema_name(schema));
    for (const auto& o: s.seq) {
        if (o.name != "owned_by") continue;
        LOGOS_TRY(auto owner, owned_by_of(st, o, schema));
        q->owner = owner.first;
        q->owner_col = owner.second;
    }
    return st.create_sequence(std::move(q));
}

// ALTER SEQUENCE: the definition (transactional), RESTART the state (not).
// ALTER SEQUENCE's options (OWNED BY aside) and RESTART applied to a
// sequence; an identity column's ALTER COLUMN SET option | RESTART (SQ3).
Expected<void> change_sequence(Storage& st, const std::string& key, const Sequence& old, std::span<const ast::SeqOpt> opts)
{
    LOGOS_TRY(auto now, st.sequence_value(old));
    std::optional<int64_t> restart;
    LOGOS_TRY(auto def, sequence_of(opts, &old, now.last, &restart));
    def.sql = sequence_sql(def, st.schema_name(def.schema));
    if (def.sql != old.sql) {
        LOGOS_TRY_VOID(st.redefine_sequence(key, std::make_shared<Sequence>(def)));
    }
    if (restart) {
        LOGOS_TRY_VOID(st.setval(def, *restart, false, false));
    }
    return {};
}

Expected<void> alter_sequence(Prepared& p)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const auto key = st.resolve(s.schema, s.name);
    const auto shown = Storage::shown(s.schema, s.name);
    if (key.empty()) {
        if (s.if_exists) {
            notice(p, "00000", std::format("relation \"{}\" does not exist, skipping", shown));
            return {};
        }
        return sql_error("42P01", std::format("relation \"{}\" does not exist", shown));
    }
    auto old = st.sequence(key);
    if (!old) return sql_error("42809", std::format("\"{}\" is not a sequence", shown));
    for (const auto& o: s.seq) {
        if (o.name != "owned_by") continue;
        if (old->identity) {
            // SQ3: PostgreSQL's process_owned_by.
            auto t = st.table_of_rid(old->owner);
            return sql_error_detail("0A000", "cannot change ownership of identity sequence",
                                    std::format("Sequence \"{}\" is linked to table \"{}\".", old->name, t ? t->name : std::string()));
        }
        LOGOS_TRY(auto owner, owned_by_of(st, o, old->schema));
        LOGOS_TRY_VOID(st.relink_sequence(key, owner.first, owner.second, old->defaults));
        old = st.sequence(key);
    }
    return change_sequence(st, key, *old, s.seq);
}

Expected<void> run_ddl(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    switch (s.kind) {
        case SK::discard: {
            // PostgreSQL's DISCARD ALL: CLOSE ALL, DEALLOCATE ALL, RESET ALL,
            // DISCARD TEMP; PLANS and SEQUENCES: nothing kept to discard.
            if (s.object_kind == "all") {
                if (st.in_transaction()) return sql_error("25001", "DISCARD ALL cannot run inside a transaction block");
                if (p.engine->cursors) p.engine->cursors->by_name.clear();
                if (p.engine->prepared) p.engine->prepared->by_name.clear();
                p.engine->listens.emplace_back('u', std::string());
                // SET SESSION AUTHORIZATION DEFAULT; RESET ALL (Q-R26: kept).
                LOGOS_TRY_VOID(reset_all(*p.engine, true));
            }
            // ALL and SEQUENCES: the session's currval and lastval (SQ1).
            if (s.object_kind == "all" || s.object_kind == "sequences") st.forget_sequences();
            if (s.object_kind == "all" || s.object_kind == "temp") return discard_temp(st);
            return {};
        }
        case SK::create_table: {
            if (s.references) return no_foreign_keys();
            LOGOS_TRY(uint64_t schema, creation_schema(st, s, s.temp));
            if (name_taken(st, schema, s.name)) {
                if (s.if_not_exists) {
                    notice(p, "42P07", std::format("relation \"{}\" already exists, skipping", s.name));
                    if (s.query) p.tag_override = "CREATE TABLE AS";   // PostgreSQL's tag of one skipped
                    return {};
                }
                return sql_error("42P07", std::format("relation \"{}\" already exists", s.name));
            }
            if (s.query) return create_table_as(p, ctx);
            StmtP expanded;
            if (!s.likes.empty()) {
                LOGOS_TRY(expanded, expand_like(st, s));
            }
            {
                // A NULL default is dropped (default_of), PostgreSQL's after its
                // type's check (Q-R30: `int default null::text` was taken).
                TextPool pool;
                std::vector<SqlType> pts;
                Binder b(st, pool, pts);
                for (const auto& c: (expanded ? *expanded : s).columns) {
                    if (!c.default_ || default_of(c.default_)) continue;
                    LOGOS_TRY(SqlType type, type_named(c.type));
                    type.mod = -1;
                    LOGOS_TRY(auto e, b.bind_scalar(*c.default_));
                    LOGOS_TRY_VOID(b.coerce_assign(e, type, c.name, true));
                }
            }
            LOGOS_TRY(auto t, table_of(expanded ? *expanded : s));
            t->schema = schema;
            // Its keys' names are relations' (their indexes'): one taken is
            // 42P07 (Q-R7: two of a name in pg_class, one OID). PostgreSQL
            // numbers an unnamed key's (t_a_key1); the name here is made from
            // the table's SQL again at each load, so it is refused.
            for (const auto& u: t->uniques) {
                if (u.name == s.name || name_taken(st, schema, u.name)) {
                    return sql_error("42P07", std::format("relation \"{}\" already exists", u.name));
                }
            }
            // serial columns: their sequences first (PostgreSQL's order), owned
            // by the columns once the table is made (SQ2).
            std::vector<std::pair<size_t, std::string>> serials;
            {
                const auto& src = expanded ? *expanded : s;
                for (size_t i = 0; i < src.columns.size(); i++) {
                    // An identity column's (SQ3): of its type, its options.
                    const bool identity = t->cols[i].identity;
                    const auto type = identity ? std::optional<TypeId>(t->cols[i].type.id) : serial_type(src.columns[i].type.name);
                    if (!type) continue;
                    LOGOS_TRY(auto key, make_serial_sequence(st, schema, t->name, t->cols[i].name, *type, [&](const std::string& n) {
                        return n == t->name || std::ranges::any_of(t->uniques, [&](const UniqueKey& u) { return u.name == n; });
                    }, src.columns[i].identity_opts));
                    t->cols[i].default_ = serial_default(st, *st.sequence(key));
                    serials.emplace_back(i, std::move(key));
                }
            }
            // The CHECKs and DEFAULTs bind now, so a bad one fails the CREATE.
            TextPool pool;
            std::vector<SqlType> pts;
            Binder b(st, pool, pts);
            LOGOS_TRY(auto checks, b.bind_checks(*t));
            (void)checks;
            unqualify_checks(*t);
            LOGOS_TRY_VOID(st.create_table(t));
            for (size_t i = 0; i < t->cols.size(); i++) {
                const int16_t attnum = attnum_of(*t, i);
                auto it = std::ranges::find(serials, i, &std::pair<size_t, std::string>::first);
                if (it != serials.end() && t->cols[i].identity) {
                    LOGOS_TRY_VOID(st.relink_sequence(it->second, t->oid, attnum, {}, true));
                }
                else if (it != serials.end()) {
                    LOGOS_TRY_VOID(st.relink_sequence(it->second, t->oid, attnum, {{t->oid, attnum}}));
                }
                else {
                    LOGOS_TRY_VOID(link_default(st, t->oid, attnum, t->cols[i].default_.get()));
                }
            }
            p.engine->created_in[t->oid] = p.engine->current_sub();
            keep_on_commit(st, s, *t);
            for (const auto& c: t->cols) {
                if (!c.default_) continue;
                if (expr_has_subquery(*c.default_)) return sql_error("0A000", "cannot use subquery in DEFAULT expression");
                LOGOS_TRY(auto e, b.bind_scalar(*c.default_));
                // The type is checked here, its modifier when the default is
                // used, as PostgreSQL's (a length coercion is not folded).
                SqlType bare = c.type;
                bare.mod = -1;
                LOGOS_TRY(e, b.coerce_assign(e, bare, c.name, true));
            }
            // LIKE ... INCLUDING INDEXES: the tables' other indexes too, named as
            // CREATE INDEX names them (Q-R25: only the keys were copied).
            for (const auto& l: s.likes) {
                if (!(l.including & ast::LikeIndexes)) continue;
                const auto src_key = st.resolve(l.schema, l.name);
                auto src = st.table(src_key);
                if (!src) continue;
                std::vector<std::string> sqls;
                for (const Index* ix: st.contents().indexes) {
                    if (ix->table != src_key) continue;
                    std::string sql = std::format("CREATE {}INDEX ON {}.{} {}(", ix->unique ? "UNIQUE " : "", sql_ident(st.schema_name(t->schema)),
                                                  sql_ident(t->name), ix->gin ? "USING gin " : "");
                    for (size_t i = 0; i < ix->cols.size(); i++) sql += (i ? ", " : "") + sql_ident(src->cols[size_t(ix->cols[i])].name);
                    if (ix->gin && !ix->opclass.empty()) sql += " " + ix->opclass;
                    sqls.push_back(sql + ")");
                }
                for (const auto& sql: sqls) {
                    LOGOS_TRY(auto parsed, parse_sql(sql));
                    // (run as this statement's part: its Prepared, the statement swapped)
                    auto own = std::exchange(p.stmt, parsed.at(0));
                    auto r = run_ddl(p, ctx);
                    p.stmt = std::move(own);
                    LOGOS_TRY_VOID(std::move(r));
                }
            }
            return {};
        }
        case SK::alter_table: {
            if (s.references) return no_foreign_keys();
            const auto key = st.resolve(s.schema, s.name);
            const auto shown = Storage::shown(s.schema, s.name);
            auto t = st.table(key);
            if (!t) {
                if (!key.empty()) return sql_error("42809", std::format("\"{}\" is not a table", shown));
                if (s.if_exists) {
                    notice(p, "00000", std::format("relation \"{}\" does not exist, skipping", shown));
                    return {};
                }
                return sql_error("42P01", std::format("relation \"{}\" does not exist", shown));
            }
            if (s.alter_op == "add" && s.column_if && t->find(s.columns.at(0).name) >= 0) {
                notice(p, "42701", std::format("column \"{}\" of relation \"{}\" already exists, skipping", s.columns.at(0).name, t->name));
                return {};
            }
            if (s.alter_op == "drop" && s.column_if && t->find(s.column) < 0) {
                notice(p, "00000", std::format("column \"{}\" of relation \"{}\" does not exist, skipping", s.column, t->name));
                return {};
            }
            if (s.alter_op == "identity_drop" && s.column_if && t->find(s.column) >= 0 && !t->cols[size_t(t->find(s.column))].identity) {
                notice(p, "00000", std::format("column \"{}\" of relation \"{}\" is not an identity column, skipping", s.column, t->name));
                return {};
            }
            auto nt = std::make_shared<Table>(*t);
            LOGOS_TRY_VOID(apply_alter(*nt, s));
            // SQ2: a serial column's sequence, a default's link; a dropped
            // column's sequences and links.
            if (s.alter_op == "add" && nt->cols.back().identity) {
                auto& col = nt->cols.back();
                LOGOS_TRY(auto key, make_serial_sequence(st, t->schema, t->name, col.name, col.type.id, nullptr, s.columns.at(0).identity_opts));
                col.default_ = serial_default(st, *st.sequence(key));
                LOGOS_TRY_VOID(st.relink_sequence(key, t->oid, col.attnum, {}, true));
            }
            else if (s.alter_op == "add") {
                auto& col = nt->cols.back();
                if (const auto type = serial_type(s.columns.at(0).type.name)) {
                    LOGOS_TRY(auto key, make_serial_sequence(st, t->schema, t->name, col.name, *type, nullptr));
                    col.default_ = serial_default(st, *st.sequence(key));
                    LOGOS_TRY_VOID(st.relink_sequence(key, t->oid, col.attnum, {{t->oid, col.attnum}}));
                }
                else {
                    LOGOS_TRY_VOID(link_default(st, t->oid, col.attnum, col.default_.get()));
                }
            }
            else if (s.alter_op == "drop") {
                const int16_t attnum = attnum_of(*t, size_t(t->find(s.column)));
                LOGOS_TRY_VOID(drop_owned(st, t->oid, attnum));
                LOGOS_TRY_VOID(unlink_defaults(st, t->oid, attnum));
            }
            else if (s.alter_op == "default") {
                const int i = t->find(s.column);
                const int16_t attnum = attnum_of(*t, size_t(i));
                const auto& col = nt->cols[size_t(i)];
                if (col.default_) {
                    if (expr_has_subquery(*col.default_)) return sql_error("0A000", "cannot use subquery in DEFAULT expression");
                    TextPool dpool;
                    std::vector<SqlType> dpts;
                    Binder db(st, dpool, dpts);
                    LOGOS_TRY(auto e, db.bind_scalar(*col.default_));
                    SqlType bare = col.type;
                    bare.mod = -1;
                    LOGOS_TRY_VOID(db.coerce_assign(e, bare, col.name, true));
                }
                LOGOS_TRY_VOID(unlink_defaults(st, t->oid, attnum));
                LOGOS_TRY_VOID(link_default(st, t->oid, attnum, col.default_.get()));
                return st.redefine(key, nt);
            }
            else if (s.alter_op.starts_with("identity_")) {
                // SQ3: the column's sequence made, changed or dropped.
                const int i = t->find(s.column);
                const int16_t attnum = attnum_of(*t, size_t(i));
                auto& col = nt->cols[size_t(i)];
                if (s.alter_op == "identity_add") {
                    LOGOS_TRY(auto qk, make_serial_sequence(st, t->schema, t->name, col.name, col.type.id, nullptr, s.seq));
                    col.default_ = serial_default(st, *st.sequence(qk));
                    LOGOS_TRY_VOID(st.relink_sequence(qk, t->oid, attnum, {}, true));
                }
                else if (auto q = identity_sequence(st, t->oid, attnum)) {
                    if (s.alter_op == "identity_drop") {
                        LOGOS_TRY_VOID(st.drop_sequence(seq_key(*q)));
                    }
                    else if (!s.seq.empty()) {
                        LOGOS_TRY_VOID(change_sequence(st, seq_key(*q), *q, s.seq));
                    }
                }
                return st.redefine(key, nt);
            }

            // The views reading the table: their columns (names, types) now;
            // a view the change breaks or changes is the column's reader
            // (Q-R7: was a match of the name in their SQL, literals and
            // other tables' columns too, and a regex of the name).
            std::vector<std::pair<std::string, std::optional<ViewShape>>> readers;
            if (s.alter_op != "add") {
                LOGOS_TRY(auto deps, st.dependents(key));
                for (const auto& [vk, oid]: deps) {
                    if (const auto* v = st.view(vk)) readers.emplace_back(vk, view_shape(st, *v));
                }
            }
            // After the change: the readers it broke. RENAME is refused for
            // them (their SQL names the old column); DROP drops them with
            // CASCADE, else is refused. The statement's error undoes it.
            auto check_readers = [&]() -> Expected<void> {
                std::vector<std::string> views;
                for (const auto& [vk, before]: readers) {
                    const auto* v = st.view(vk);
                    if (!v) continue;
                    if (!before || view_shape(st, *v) != before) views.push_back(vk);
                }
                if (views.empty()) return {};
                const auto* v = st.view(views[0]);
                if (s.alter_op == "rename") {
                    return sql_error("0A000", std::format("cannot rename column {} of table {}: view {} reads it",
                                                          s.column, t->name, v->name));
                }
                if (!s.cascade) {
                    return sql_error("2BP01", std::format("cannot drop column {} of table {} because other objects depend on it",
                                                          s.column, t->name));
                }
                std::vector<std::string> dropped;
                LOGOS_TRY_VOID(drop_relations(st, views, true, "view", &dropped, true));
                cascade_notice(p, dropped);
                return {};
            };
            TextPool pool;
            std::vector<SqlType> pts;
            Binder b(st, pool, pts);
            LOGOS_TRY(auto checks, b.bind_checks(*nt));
            unqualify_checks(*nt);
            if (s.alter_op == "rename") {
                LOGOS_TRY_VOID(st.redefine(key, nt));
                return check_readers();
            }
            LOGOS_TRY(auto all, st.read(*t));
            const auto& rows = all.first;
            if (s.alter_op == "add") {
                const auto& col = nt->cols.back();
                BExprP def;
                if (col.default_) {
                    if (expr_has_subquery(*col.default_)) return sql_error("0A000", "cannot use subquery in DEFAULT expression");
                    LOGOS_TRY(auto e, b.bind_scalar(*col.default_));
                    // A default's words; its value now (PostgreSQL's missing
                    // value: `smallint default 100000` fails on an empty table too).
                    LOGOS_TRY_VOID(b.coerce_assign(e, col.type, col.name, true));
                    LOGOS_TRY(def, b.coerce_assign(e, col.type, col.name));
                }
                if (!def && (rows.size() == 0 || !col.not_null) && checks.empty()) {
                    return st.redefine(key, nt);   // the rows read the new column as NULL
                }
                // The rows with the column's value: evaluated a row at a time.
                Rows out(types_of(*nt));
                Row r(t->cols.size()), nr(nt->cols.size());
                for (size_t i = 0; i < rows.size(); i++) {
                    rows.decode(i, r);
                    std::copy(r.begin(), r.end(), nr.begin());
                    nr.back() = Value::null_of(col.type.id);
                    if (def) {
                        LOGOS_TRY(nr.back(), eval(*def, RowRef{}, ctx));
                    }
                    if (nr.back().null && col.not_null) {
                        return sql_error("23502", std::format("column \"{}\" of relation \"{}\" contains null values", col.name, t->name));
                    }
                    LOGOS_TRY_VOID(check_row(*nt, nr, checks, ctx));
                    LOGOS_TRY(uint32_t k, out.append(nr));
                    (void)k;
                }
                return st.rebuild(key, nt, out.size(), [&](size_t i, Row& row) { out.decode(i, row); }, all.second);
            }
            // DROP: the rows without the column.
            const size_t gone = size_t(t->find(s.column));
            Row r(t->cols.size());
            LOGOS_TRY_VOID(st.rebuild(key, nt, rows.size(), [&](size_t i, Row& row) {
                rows.decode(i, r);
                for (size_t c = 0, o = 0; c < r.size(); c++) {
                    if (c != gone) row[o++] = r[c];
                }
            }, all.second));
            return check_readers();
        }
        case SK::truncate: {
            std::vector<std::shared_ptr<Table>> ts;
            for (size_t i = 0; i < s.names.size(); i++) {
                const auto key = st.resolve(s.schemas[i], s.names[i]);
                auto t = st.table(key);
                if (!t) {
                    // A view's or a catalog's (Q-R38: "does not exist").
                    if (!key.empty() && st.external(key)) {
                        return sql_error("42501", std::format("permission denied: \"{}\" is a system catalog", s.names[i]));
                    }
                    if (!key.empty()) return sql_error("42809", std::format("\"{}\" is not a table", s.names[i]));
                    return sql_error("42P01", std::format("relation \"{}\" does not exist", Storage::shown(s.schemas[i], s.names[i])));
                }
                ts.push_back(t);
            }
            for (auto& t: ts) {
                LOGOS_TRY_VOID(st.truncate(*t));
                p.engine->truncated_in[t->oid] = p.engine->current_sub();
            }
            // RESTART IDENTITY: the tables' sequences at their start, rolled
            // back with the transaction (PostgreSQL's new relfilenode, T1).
            if (s.restart_identity) {
                for (const auto& q: st.contents().sequences) {
                    if (std::ranges::none_of(ts, [&](const auto& t) { return t->oid == q->owner; })) continue;
                    LOGOS_TRY_VOID(st.setval(*q, q->start, false, false));
                }
            }
            return {};
        }
        case SK::drop_table:
        case SK::drop_view:
        case SK::drop_index: {
            // The relations named, each of the statement's kind (a name not
            // there skipped under IF EXISTS).
            const char* kind = s.kind == SK::drop_table ? "table" : s.kind == SK::drop_view ? "view" : "index";
            std::vector<std::string> keys;
            for (size_t i = 0; i < s.names.size(); i++) {
                const auto key = st.resolve(s.schemas[i], s.names[i]);
                const bool of_kind = s.kind == SK::drop_table ? bool(st.table(key))
                                   : s.kind == SK::drop_view ? bool(st.view(key)) : bool(st.index(key));
                const auto shown = Storage::shown(s.schemas[i], s.names[i]);
                if (key.empty()) {
                    if (s.if_exists) {
                        notice(p, "00000", std::format("{} \"{}\" does not exist, skipping", kind, shown));
                        continue;
                    }
                    return sql_error(s.kind == SK::drop_index ? "42704" : "42P01",
                                     std::format("{} \"{}\" does not exist", kind, shown));
                }
                if (!of_kind) {
                    return sql_error_detail_hint("42809", std::format("\"{}\" is not a{} {}", shown, s.kind == SK::drop_index ? "n" : "", kind),
                                                 "", drop_hint(st, key));
                }
                if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
            }
            std::vector<std::string> dropped;
            LOGOS_TRY_VOID(drop_relations(st, keys, s.cascade, kind, &dropped));
            cascade_notice(p, dropped);
            return {};
        }
        case SK::create_sequence: return create_sequence(p);
        case SK::alter_sequence: return alter_sequence(p);
        case SK::drop_sequence: {
            std::vector<std::string> keys;
            for (size_t i = 0; i < s.names.size(); i++) {
                const auto key = st.resolve(s.schemas[i], s.names[i]);
                const auto shown = Storage::shown(s.schemas[i], s.names[i]);
                if (key.empty()) {
                    if (s.if_exists) {
                        notice(p, "00000", std::format("sequence \"{}\" does not exist, skipping", shown));
                        continue;
                    }
                    return sql_error("42P01", std::format("sequence \"{}\" does not exist", shown));
                }
                if (!st.sequence(key)) {
                    return sql_error_detail_hint("42809", std::format("\"{}\" is not a sequence", shown), "", drop_hint(st, key));
                }
                if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
            }
            std::vector<std::string> dropped;
            LOGOS_TRY_VOID(drop_relations(st, keys, s.cascade, "sequence", &dropped));
            cascade_notice(p, dropped);
            return {};
        }
        case SK::create_schema: {
            if (st.schema_oid(s.name)) {
                if (s.if_not_exists) {
                    notice(p, "42P06", std::format("schema \"{}\" already exists, skipping", s.name));
                    return {};
                }
                return sql_error("42P06", std::format("schema \"{}\" already exists", s.name));
            }
            if (s.name.starts_with("pg_")) {
                return sql_error("42939", std::format("unacceptable schema name \"{}\"", s.name));
            }
            return st.create_schema(s.name);
        }
        case SK::drop_schema: {
            for (const auto& name: s.names) {
                const auto oid = st.schema_oid(name);
                if (!oid) {
                    if (s.if_exists) {
                        notice(p, "00000", std::format("schema \"{}\" does not exist, skipping", name));
                        continue;
                    }
                    return sql_error("3F000", std::format("schema \"{}\" does not exist", name));
                }
                if (*oid == PgCatalogOid) {
                    return sql_error("2BP01", std::format("cannot drop schema {} because it is required by the database system", name));
                }
                const auto rels = st.relations_in(*oid);
                if (!rels.empty() && !s.cascade) {
                    return sql_error("2BP01", std::format("cannot drop schema {} because other objects depend on it", name));
                }
                std::vector<std::string> dropped;
                LOGOS_TRY_VOID(drop_relations(st, rels, true, "schema", &dropped, true));
                cascade_notice(p, dropped);
                LOGOS_TRY_VOID(st.drop_schema(name));
            }
            return {};
        }
        case SK::rename: {
            // PostgreSQL's: ALTER TABLE and ALTER INDEX rename any relation,
            // ALTER VIEW only a view.
            const auto key = st.resolve(s.schema, s.name);
            const auto shown = Storage::shown(s.schema, s.name);
            if (key.empty()) {
                if (s.if_exists) {
                    notice(p, "00000", std::format("relation \"{}\" does not exist, skipping", shown));
                    return {};
                }
                return sql_error("42P01", std::format("relation \"{}\" does not exist", shown));
            }
            if (s.object_kind == "view" && !st.view(key)) {
                return sql_error("42809", std::format("\"{}\" is not a view", shown));
            }
            if (s.object_kind == "sequence" && !st.sequence(key)) {
                return sql_error("42809", std::format("\"{}\" is not a sequence", shown));
            }
            if (st.external(key)) {
                return sql_error("42809", std::format("\"{}\" is not a table", shown));
            }
            if (name_taken(st, key_schema(key), s.target)) {
                return sql_error("42P07", std::format("relation \"{}\" already exists", s.target));
            }
            return st.rename(key, s.target);
        }
        case SK::create_index: {
            const auto tkey = st.resolve(s.table_schema, s.table);
            auto t = st.table(tkey);
            if (!t) {
                return sql_error("42P01", std::format("relation \"{}\" does not exist", Storage::shown(s.table_schema, s.table)));
            }
            Index ix;
            ix.table = tkey;
            ix.unique = s.unique;
            if (s.cols.size() > MaxIndexColumns) {
                return sql_error("54011", std::format("cannot use more than {} columns in an index", MaxIndexColumns));
            }
            for (const auto& c: s.cols) {
                const int i = t->find(c);
                if (i < 0) return sql_error("42703", std::format("column \"{}\" does not exist", c));
                ix.cols.push_back(i);
            }
            if (s.object_kind == "gin") {
                // GIN (docs/sql-gin-design.md, G2): one column of jsonb or an array.
                if (ix.unique) return sql_error("0A000", "access method \"gin\" does not support unique indexes");
                if (ix.cols.size() != 1) return sql_error("0A000", "a gin index of more than one column is not supported");
                const auto& col = t->cols[size_t(ix.cols[0])];
                const std::string oc = s.opclasses.empty() ? std::string{} : s.opclasses[0];
                const auto c = gin_opclass(oc, col.type.id);
                if (!c) {
                    if (!oc.empty()) {
                        return sql_error("42704", std::format("operator class \"{}\" does not exist for access method \"gin\"", oc));
                    }
                    return sql_error_detail_hint("42704", std::format("data type {} has no default operator class for access method \"gin\"",
                                                                      type_name(col.type)), {},
                                                 "You must specify an operator class for the index or define a default operator class for the data type.");
                }
                const bool fits = *c == GinOpclass::array_ops ? col.type.id == TypeId::array : col.type.id == TypeId::jsonb;
                if (!fits) {
                    return sql_error("42804", std::format("operator class \"{}\" does not accept data type {}", oc, type_name(col.type)));
                }
                ix.gin = true;
                ix.opclass = oc;
            }
            else {
                LOGOS_TRY_VOID(keyable(*t, ix.cols));
            }
            if (!s.object_kind.empty() && s.object_kind != "btree" && s.object_kind != "hash" && s.object_kind != "gin") {
                // The engine's indexes are ordered B+trees: hash's is one too.
                const auto& m = s.object_kind;
                if (m == "gist" || m == "spgist" || m == "brin") {
                    return sql_error("0A000", std::format("access method \"{}\" is not supported", m));
                }
                return sql_error("42704", std::format("access method \"{}\" does not exist", m));
            }
            ix.name = s.name.empty() ? index_name(*t, s.cols, st) : s.name;
            if (name_taken(st, t->schema, ix.name)) {
                if (s.if_not_exists) {
                    notice(p, "42P07", std::format("relation \"{}\" already exists, skipping", ix.name));
                    return {};
                }
                return sql_error("42P07", std::format("relation \"{}\" already exists", ix.name));
            }
            ix.sql = s.text;
            if (s.name.empty()) {
                // The catalog's SQL names the index.
                ix.sql = std::format("CREATE {}INDEX {} ON {}.{} {}(", ix.unique ? "UNIQUE " : "", sql_ident(ix.name),
                                     sql_ident(st.schema_name(t->schema)), sql_ident(t->name), ix.gin ? "USING gin " : "");
                for (size_t i = 0; i < s.cols.size(); i++) ix.sql += (i ? ", " : "") + s.cols[i];
                if (ix.gin && !ix.opclass.empty()) ix.sql += " " + ix.opclass;
                ix.sql += ")";
            }
            if (ix.unique) {
                UniqueKey u{ix.name, ix.cols};
                RowSet set = key_set(*t, u);
                bool dup = false;
                LOGOS_TRY_VOID(st.stream(*t, [&](int64_t, RowRef r) -> Expected<bool> {
                    if (auto k = key_of(u, r)) {
                        LOGOS_TRY(bool fresh, set.insert(*k));
                        if (!fresh) {
                            dup = true;
                            return false;
                        }
                    }
                    return true;
                }));
                if (dup) {
                    return sql_error("23505", std::format("could not create unique index \"{}\"", ix.name));
                }
            }
            return st.create_index(std::move(ix));
        }
        case SK::create_view: {
            // A view reading a temporary relation is temporary (PostgreSQL's, with a NOTICE).
            bool temp = s.temp;
            if (!temp) {
                LOGOS_TRY(auto read, st.temp_relation_read(s.text));
                if (read) {
                    temp = true;
                    notice(p, "00000", std::format("view \"{}\" will be a temporary view", s.name),
                           std::format("It depends on temporary {} {}.", read->first, read->second));
                }
            }
            LOGOS_TRY(uint64_t schema, creation_schema(st, s, temp, temp && !s.temp));
            const auto key = rel_key(schema, s.name);
            const View* old = s.or_replace ? st.view(key) : nullptr;
            if (!old && name_taken(st, schema, s.name)) {
                if (s.or_replace && (st.table(key) || st.index(key))) {
                    return sql_error("42809", std::format("\"{}\" is not a view", s.name));
                }
                return sql_error("42P07", std::format("relation \"{}\" already exists", s.name));
            }
            TextPool pool;
            std::vector<SqlType> pts;
            Binder b(st, pool, pts);
            LOGOS_TRY(auto plan, b.bind_query(*s.query));
            if (s.cols.size() > plan->names.size()) {
                return sql_error("42601", "CREATE VIEW specifies more column names than columns");
            }
            // A view's columns are a relation's: their names distinct (Q-R37;
            // CheckAttributeNamesTypes').
            for (size_t i = 0; i < plan->names.size(); i++) {
                const std::string& ni = i < s.cols.size() ? s.cols[i] : plan->names[i];
                for (size_t j = 0; j < i; j++) {
                    if ((j < s.cols.size() ? s.cols[j] : plan->names[j]) == ni) {
                        return sql_error("42701", std::format("column \"{}\" specified more than once", ni));
                    }
                }
            }
            // A view's columns are a relation's: no pseudo-type (Q-R28; CheckAttributeType's).
            for (size_t i = 0; i < plan->types.size(); i++) {
                const SqlType t = plan->types[i];
                if (t.id == TypeId::record || (t.id == TypeId::array && t.elem == TypeId::record)) {
                    LOGOS_TRY_VOID(storable(i < s.cols.size() ? s.cols[i] : plan->names[i], t));
                }
            }
            View v;
            v.name = s.name;
            v.schema = schema;
            v.cols = s.cols;
            v.query = s.query;
            v.sql = s.text;
            if (old) {
                // PostgreSQL's rule: the old columns stay, in their places, of
                // their names and types; new ones may follow.
                TextPool opool;
                std::vector<SqlType> opts;
                Binder ob(st, opool, opts);
                LOGOS_TRY(auto oplan, ob.bind_query(*old->query));
                auto names_of = [](const Plan& p, const std::vector<std::string>& cols) {
                    auto n = p.names;
                    for (size_t i = 0; i < cols.size() && i < n.size(); i++) n[i] = cols[i];
                    return n;
                };
                const auto on = names_of(*oplan, old->cols), nn = names_of(*plan, s.cols);
                if (nn.size() < on.size()) return sql_error("42P16", "cannot drop columns from view");
                for (size_t i = 0; i < on.size(); i++) {
                    if (on[i] != nn[i]) {
                        return sql_error("42P16", std::format("cannot change name of view column \"{}\" to \"{}\"", on[i], nn[i]));
                    }
                    if (oplan->types[i].id != plan->types[i].id || oplan->types[i].elem != plan->types[i].elem) {
                        return sql_error("42P16", std::format("cannot change data type of view column \"{}\" from {} to {}", on[i],
                                                              type_name(oplan->types[i]), type_name(plan->types[i])));
                    }
                }
                return st.replace_view(key, std::move(v));
            }
            return st.create_view(std::move(v));
        }
        default: break;
    }
    return {};
}

// CREATE, DROP, ALTER DATABASE (docs/msqld-databases-design.md, D3): the
// options checked here, the rest the server's (ServerHooks).
Expected<void> database_statement(Prepared& p)
{
    const Stmt& s = *p.stmt;
    Storage& st = *p.engine->st;
    const char* what = s.kind == SK::create_database ? "CREATE DATABASE" : s.kind == SK::drop_database ? "DROP DATABASE" : "ALTER DATABASE";
    if (st.in_transaction() || p.engine->implicit_block) {
        return sql_error("25001", std::format("{} cannot run inside a transaction block", what));
    }
    std::string templ;
    if (s.kind == SK::create_database) {
        std::set<std::string> seen;
        for (const auto& o: s.db_opts) {
            auto bad = [&] { return sql_error_at("22023", std::format("invalid value for option \"{}\"", o.name), o.pos); };
            if (!seen.insert(o.name).second) {
                return sql_error_at("42601", "conflicting or redundant options", o.pos);
            }
            const bool dflt = o.kind == 'd' || o.kind == 0;
            auto text = [&] { std::string v = o.value; for (char& c: v) c = char(std::tolower(uint8_t(c))); return v; };
            if (o.name == "template") {
                if (!dflt) templ = o.value;
            }
            else if (o.name == "owner" || o.name == "strategy" || o.name == "oid" || o.name == "icu_locale" || o.name == "icu_rules" ||
                     o.name == "collation_version" || o.name == "builtin_locale") {
                // Taken: one owner (roles are the server's), one strategy.
            }
            else if (o.name == "encoding") {
                const auto v = text();
                if (!dflt && v != "utf8" && v != "utf-8" && v != "unicode" && v != "6") {
                    return sql_error_detail_hint("0A000", std::format("encoding \"{}\" is not supported", o.value), "",
                                                 "A Memoria database is in UTF8.");
                }
            }
            else if (o.name == "locale" || o.name == "lc_collate" || o.name == "lc_ctype") {
                const auto v = text();
                if (!dflt && v != "c" && v != "posix" && v != "c.utf8" && v != "c.utf-8") {
                    return sql_error_detail_hint("0A000", std::format("{} \"{}\" is not supported", o.name, o.value),
                                                 "", "A Memoria database is in the C locale.");
                }
            }
            else if (o.name == "locale_provider") {
                if (!dflt && text() != "libc" && text() != "builtin") {
                    return sql_error_at("0A000", std::format("locale provider \"{}\" is not supported", o.value), o.pos);
                }
            }
            else if (o.name == "tablespace") {
                if (!dflt && o.value != "pg_default") {
                    return sql_error_at("42704", std::format("tablespace \"{}\" does not exist", o.value), o.pos);
                }
            }
            else if (o.name == "is_template" || o.name == "allow_connections") {
                const auto v = text();
                const bool t = v == "true" || v == "on" || v == "1" || v == "yes", f = v == "false" || v == "off" || v == "0" || v == "no";
                if (!dflt && !t && !f) return bad();
                if (!dflt && t != (o.name == "allow_connections")) {
                    return sql_error_at("0A000", std::format("{} {} is not supported: a database has no settings of its own yet", o.name, o.value), o.pos);
                }
            }
            else if (o.name == "connection_limit") {
                if (!dflt && o.value != "-1") {
                    if (o.kind != 'n') return bad();
                    return sql_error_at("0A000", "CONNECTION LIMIT is not supported: a database has no settings of its own yet", o.pos);
                }
            }
            else {
                return sql_error_at("42601", std::format("option \"{}\" not recognized", o.name), o.pos);
            }
        }
    }
    else if (s.kind == SK::drop_database) {
        for (const auto& w: s.values) {
            if (w != "force") return sql_error("42601", std::format("unrecognized DROP DATABASE option \"{}\"", w));
        }
    }
    const auto* hooks = p.engine->domains.get();
    const int32_t pid = p.engine->session ? p.engine->session->pid : 0;
    auto none = [&] {
        return sql_error_detail_hint("0A000", std::format("{} needs a server of many databases", what),
                                     "This database is its program's, or its server's only one.",
                                     "Start msqld with --data DIR.");
    };
    StackSuspend suspend;   // the server's work may wait for other threads
    switch (s.kind) {
        case SK::create_database:
            if (!hooks || !hooks->create_database) return none();
            return hooks->create_database(pid, s.name, templ);
        case SK::drop_database: {
            if (!hooks || !hooks->drop_database) return none();
            LOGOS_TRY(bool was, hooks->drop_database(pid, s.name, !s.values.empty()));
            if (!was) {
                if (!s.if_exists) return sql_error("3D000", std::format("database \"{}\" does not exist", s.name));
                notice(p, "00000", std::format("database \"{}\" does not exist, skipping", s.name));
            }
            return {};
        }
        default:
            if (!hooks || !hooks->rename_database) return none();
            return hooks->rename_database(pid, s.name, s.target);
    }
}

Expected<void> execute_statement(Prepared& p);


// A statement starts: its deadline is the earlier of the budget and
// statement_timeout; a request made before it fails it (docs/sql-interrupt.md, I3).
Expected<void> arm_interrupt(Engine& e, Ctx& ctx)
{
    ctx.interrupt = e.interrupt.get();
    auto budget = e.interrupt->budget();
    if (auto it = e.settings.find("statement_timeout"); it != e.settings.end()) {
        const auto t = timeout_of(it->second);
        if (t.count() > 0 && (budget.count() == 0 || t < budget)) budget = t;
    }
    if (budget.count() > 0) ctx.deadline = std::chrono::steady_clock::now() + budget;
    return ctx.poll_interrupt();
}

// The end of a transaction: its modes' settings dropped; a rollback's
// settings as at its BEGIN (Q-R5).
// SET LOCAL's settings put back (a transaction's, a statement's, a block's end).
void restore_locals(Engine& e)
{
    if (e.local_saved.empty() && !e.local_search_path) return;
    e.identity_stale = true;
    for (auto& [k, v]: e.local_saved) {
        if (v) e.settings[k] = std::move(*v);
        else e.settings.erase(k);
    }
    if (e.local_search_path) e.st->set_search_path(std::move(*e.local_search_path));
    e.local_saved.clear();
    e.local_search_path.reset();
}

// SET LOCAL can last: in the session's transaction, or a server's implicit block.
bool in_local_scope(const Engine& e)
{
    return e.st->in_transaction() || e.implicit_block;
}

void end_transaction_modes(Engine& e, bool rolled_back = false)
{
    e.identity_stale = true;
    e.txn_now = INT64_MIN;
    if (rolled_back && e.st->in_transaction()) {
        e.settings = e.txn_settings;
        e.local_saved.clear();
        e.local_search_path.reset();
    }
    else {
        restore_locals(e);
    }
    e.txn_settings.clear();
    e.sp_settings.clear();
    e.txn_queried = false;
    e.settings.erase("transaction_isolation");
    e.settings.erase("transaction_read_only");
    e.settings.erase("transaction_deferrable");
}

// A transaction ended: a CHECKPOINT of it written now; an error then is a
// WARNING (the transaction's end done).
void checkpoint_at_end(Prepared& p)
{
    if (!std::exchange(p.engine->checkpoint_pending, false)) return;
    if (auto c = p.engine->st->save(); !c) {
        notice(p, sqlstate(c.error()), std::format("CHECKPOINT not done: {}", sql_message(c.error())), {}, "WARNING");
    }
}

// A statement; an error in a transaction aborts it (Storage::abort).
Expected<void> execute_run(Prepared& p);

// RESET ALL: every setting the session set, its user (unless `user`) and the
// transaction's modes apart (PostgreSQL's); a startup's value its default.
Expected<void> reset_all(Engine& e, bool user)
{
    std::vector<std::string> keys;
    for (const auto& [k, v]: e.settings) {
        if ((user || k != "session_authorization") && !k.starts_with("transaction_")) keys.push_back(k);
    }
    if (e.session) {
        for (const auto& [k, v]: e.session->reset_values) {
            if ((user || k != "session_authorization") && std::ranges::find(keys, k) == keys.end()) keys.push_back(k);
        }
    }
    if (std::ranges::find(keys, std::string("search_path")) == keys.end()) keys.push_back("search_path");
    for (const auto& k: keys) {
        remember_session_set(e, k, false);
        LOGOS_TRY_VOID(set_setting(e, k, {}));
    }
    return {};
}

// A statement's run, its session's activity kept around it (pg_stat_activity).
Expected<void> execute(Prepared& p)
{
    auto& e = *p.engine;
    auto& me = session_of(e);
    const int64_t start = wall_clock_tstz();
    {
        std::lock_guard lk(me.mutex);
        if (!e.st->in_transaction()) me.xact_start = start;
        me.state = SessionEntry::State::active;
        me.query = me.client_query.empty() ? p.text : me.client_query;
        me.query_start = start;
        me.state_change = start;
    }
    auto r = execute_run(p);
    // A statement's own transaction: its SET LOCALs end with it.
    if (!in_local_scope(e)) restore_locals(e);
    // A transaction aborted: its settings as at its BEGIN or its innermost
    // savepoint now, not at its ROLLBACK (PostgreSQL's Abort(Sub)Transaction;
    // Q-R27: the client was told at the ROLLBACK).
    if (!r && e.st->in_transaction() && e.st->aborted()) {
        const auto& at = e.sp_settings.empty() ? e.txn_settings : e.sp_settings.back().settings;
        if (e.settings != at) {
            e.settings = at;
            e.identity_stale = true;
        }
    }
    if (e.session) {   // the run may end the session's entry's use (it stays the engine's)
        auto& m = *e.session;
        {
            std::lock_guard lk(m.mutex);
            m.state = !e.st->in_transaction() ? SessionEntry::State::idle
                    : e.st->aborted() ? SessionEntry::State::idle_in_transaction_aborted
                    : SessionEntry::State::idle_in_transaction;
            if (m.state == SessionEntry::State::idle) m.xact_start = 0;
            m.state_change = wall_clock_tstz();
        }
        if (e.identity_stale) note_identity(e, m);
    }
    return r;
}

Expected<void> execute_run(Prepared& p)
{
    auto& st = *p.engine->st;
    const SK kind = p.stmt->kind;
    p.tag.clear();
    if (st.aborted()) {
        if (kind == SK::commit) {
            // PostgreSQL's: COMMIT of an aborted transaction rolls back
            end_transaction_modes(*p.engine, true);
            LOGOS_TRY_VOID(st.rollback());
            forget_rolled_back(st);
            notify_at_end(*p.engine, false);
            if (p.engine->cursors) cursors_at_end(*p.engine->cursors, false);
            checkpoint_at_end(p);
            p.tag = "ROLLBACK";
            return {};
        }
        if (kind != SK::rollback && kind != SK::rollback_to) {
            return sql_error("25P02", "current transaction is aborted, commands ignored until end of transaction block");
        }
    }
    // A query fixes the transaction's modes (PostgreSQL's first snapshot);
    // the statements of the transaction itself and the settings do not.
    if (st.in_transaction()) {
        switch (kind) {
            case SK::begin: case SK::commit: case SK::rollback: case SK::savepoint: case SK::rollback_to:
            case SK::release: case SK::set: case SK::show: case SK::set_transaction: case SK::deallocate:
            case SK::prepare: case SK::checkpoint: case SK::close_cursor:
            case SK::create_database: case SK::drop_database: case SK::alter_database:
                break;
            default:
                p.engine->txn_queried = true;
        }
    }
    auto r = execute_statement(p);
    if (!r && kind != SK::rollback && kind != SK::commit) {
        st.abort();
    }
    if (r) p.tag = p.tag_override.empty() ? command_tag(*p.stmt, p.changes, int64_t(p.rows.size()), false) : p.tag_override;
    return r;
}

// DECLARE: its query's rows now, kept by the session (S3).
Expected<void> declare_cursor(Prepared& p, Ctx& ctx)
{
    const Stmt& s = *p.stmt;
    auto& e = *p.engine;
    // PostgreSQL's order (PerformCursorOpen): the transaction block, the name.
    if (!s.cursor.hold && !e.st->in_transaction()) {
        return sql_error("25P01", "DECLARE CURSOR can only be used in transaction blocks");
    }
    if (e.cursors && e.cursors->by_name.contains(s.name)) {
        return sql_error("42P03", std::format("cursor \"{}\" already exists", s.name));
    }
    if (s.cursor.binary) return sql_error("0A000", "binary cursors are not supported (a protocol's binary results are its Bind's formats)");
    auto c = std::make_unique<Cursor>();
    c->name = s.name;
    c->statement = s.text;
    c->names = p.plan->names;
    c->types = p.plan->types;
    c->rows = Rows(p.plan->types);
    LOGOS_TRY(bool ok, run(*p.plan, ctx, [&](RowRef row) -> Expected<bool> {
        LOGOS_TRY(uint32_t n, c->rows.append(row));
        (void)n;
        return true;
    }));
    (void)ok;
    c->hold = s.cursor.hold;
    c->scroll = s.cursor.scroll >= 0;
    c->in_txn = e.st->in_transaction();
    (void)ctx;
    c->created = int64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::system_clock::now().time_since_epoch()).count()) +
                 UNIX_EPOCH_DAYS * USECS_PER_DAY;   // a timestamptz, as now()
    if (!e.cursors) e.cursors = std::make_shared<Cursors>();
    c->seq = e.cursors->next_seq++;
    e.cursors->by_name.emplace(s.name, std::move(c));
    return {};
}

// FETCH: the rows of the move as its result; MOVE: their count.
Expected<void> fetch_cursor(Prepared& p)
{
    const Stmt& s = *p.stmt;
    LOGOS_TRY(Cursor* c, find_cursor(*p.engine, s.name));
    LOGOS_TRY(auto rows, cursor_fetch(*c, s.fetch));
    if (s.fetch.move) {
        p.changes = int64_t(rows.size());
        return {};
    }
    // The cursor's columns now (one closed and declared again since the prepare may differ).
    p.names = c->names;
    p.types = c->types;
    p.rows = Rows(c->types);
    Row values;
    values.resize(c->types.size());
    for (size_t i: rows) {
        c->rows.decode(i, values);
        LOGOS_TRY(uint32_t n, p.rows.append(RowRef(values)));
        (void)n;
    }
    return {};
}

// PREPARE: the statement bound now (its errors are PREPARE's), kept by the
// session until DEALLOCATE; not undone by a rollback (PostgreSQL's).
// A statement re-planned (the catalog changed since its bind). One of a
// fixed result whose columns' types change is PostgreSQL's "cached plan must
// not change result type", at each run until it is prepared again (Q-R16:
// rows of the new shape under the client's old description).
// A statement prepared with its result's description: a re-plan that
// changes its columns' types or names is 0A000 (Q-R16; Q-R38: names, and a
// DML statement's RETURNING, which ran with the new columns).
Expected<void> check_shape(Prepared& p)
{
    if (!p.fixed_shape) return {};
    if (p.shape.empty() && p.shape_names.empty()) {
        p.shape = p.types;
        p.shape_names = p.names;
    }
    else if (p.types != p.shape || p.names != p.shape_names) {
        p.version = 0;
        return sql_error("0A000", "cached plan must not change result type");
    }
    return {};
}

Expected<void> rebind(Prepared& p)
{
    LOGOS_TRY_VOID(bind(p));
    if (p.stmt->kind == SK::select) {
        LOGOS_TRY_VOID(check_shape(p));
    }
    return {};
}

Expected<void> prepare_named(Prepared& p)
{
    const Stmt& s = *p.stmt;
    auto& e = *p.engine;
    if (e.prepared && e.prepared->by_name.contains(s.name)) {
        return sql_error("42P05", std::format("prepared statement \"{}\" already exists", s.name));
    }
    auto t = std::make_shared<Prepared>();
    t->engine = p.engine;
    t->stmt = s.inner;
    t->text = s.text;
    for (const auto& n: s.types) {
        LOGOS_TRY(auto type, type_named(n));
        t->declared.push_back(type);
    }
    t->fixed_shape = true;
    LOGOS_TRY_VOID(rebind(*t));
    describe_dml(*t);   // a DML statement's RETURNING fixed now, as PostgreSQL's resultDesc (Q-R38)
    if (!e.prepared) e.prepared = std::make_shared<NamedStatements>();
    e.prepared->by_name.emplace(s.name, NamedStatement{std::move(t), true});
    return {};
}

// EXECUTE: its arguments' values the statement's parameters, its run this
// statement's (rows, changes, tag, notices).
// COPY TO (copyto.c): its statement run, each row in the format to the
// stream, in chunks of 64 KiB.
Expected<void> run_copy_to(Prepared& p)
{
    auto& st = *p.engine->st;
    // Its columns and query are the catalog's now (Q-R21: a prepared COPY TO
    // kept those of its Parse after ALTER TABLE).
    if (p.version != st.version()) {
        LOGOS_TRY_VOID(rebind(p));
    }
    std::shared_ptr<CopyFile> file;
    if (!p.stmt->copy->stdio) {
        LOGOS_TRY_VOID(open_copy_file(p, false, file));
    }
    struct Unset {
        Prepared& p;
        bool on;
        ~Unset()
        {
            if (on) p.copy_io.out = {};
        }
    } unset{p, bool(file)};
    if (!p.copy_io.out) {
        return sql_error("0A000", "COPY TO STDOUT needs a stream: the client gave none (Statement::copy_streams)");
    }
    auto& t = *p.copy_inner;
    if (t.version != st.version()) {
        LOGOS_TRY_VOID(rebind(t));
    }
    t.params.clear();
    auto r = execute_run(t);
    p.notices = std::move(t.notices);
    t.notices.clear();
    LOGOS_TRY_VOID(std::move(r));

    const auto& o = p.copy_opts;
    const size_t n = p.copy_names.size();
    std::vector<bool> forced(n, o.force_quote_all);
    for (const auto& name: o.force_quote) {
        forced[size_t(std::ranges::find(p.copy_names, name) - p.copy_names.begin())] = true;
    }
    // One chunk a row, as copyto.c's CopyData messages (the protocol: "the
    // backend's messages correspond to single data rows"; psycopg reads them
    // so): a header line, FORCE_ARRAY's brackets each one; binary's header goes
    // with the first row, its trailer alone.
    std::string buf;
    auto flush = [&]() -> Expected<void> {
        if (buf.empty()) return {};
        {
            StackSuspend suspend;   // the client's stream may switch fibers
            LOGOS_TRY_VOID(p.copy_io.out(buf));
        }
        buf.clear();
        return {};
    };
    if (o.header == 1) {
        for (size_t i = 0; i < n; i++) {
            if (i) buf += o.delim;
            if (o.format == CopyFormat::csv) copy_out_csv(buf, p.copy_names[i], o, false, n == 1);
            else copy_out_text(buf, p.copy_names[i], o.delim);
        }
        buf += '\n';
        LOGOS_TRY_VOID(flush());
    }
    if (o.format == CopyFormat::json && o.force_array) {
        buf += "[\n";
        LOGOS_TRY_VOID(flush());
    }
    const bool binary = o.format == CopyFormat::binary;
    if (binary) {
        // copyto.c's: the signature, the flags, the header extension's length.
        buf.append("PGCOPY\n\377\r\n\0", 11);
        put_be(buf, 0, 4);
        put_be(buf, 0, 4);
    }
    Row row(t.types.size());
    int64_t count = 0;
    for (size_t k = 0; k < t.rows.size(); k++) {
        t.rows.decode(k, row);
        if (binary) {
            put_be(buf, uint16_t(n), 2);
            for (size_t i = 0; i < n; i++) {
                if (row[i].null) {
                    put_be(buf, uint32_t(-1), 4);
                    continue;
                }
                auto b = to_binary(row[i]);
                if (!b) {
                    return sql_error("42883", std::format("no binary output function available for type {}", type_name(t.types[i])));
                }
                put_be(buf, uint32_t(b->size()), 4);
                buf += *b;
            }
            count++;
            LOGOS_TRY_VOID(flush());
            continue;
        }
        if (o.format == CopyFormat::json) {
            if (o.force_array) buf += count ? ',' : ' ';
            buf += '{';
            for (size_t i = 0; i < n; i++) {
                if (i) buf += ',';
                json_escape(buf, p.copy_names[i]);
                buf += ':';
                LOGOS_TRY_VOID(json_text_of(buf, row[i], t.types[i]));
            }
            buf += '}';
        }
        else {
            for (size_t i = 0; i < n; i++) {
                if (i) buf += o.delim;
                if (row[i].null) {
                    buf += o.null_print;
                    continue;
                }
                const auto text = format(row[i]);
                if (o.format == CopyFormat::csv) copy_out_csv(buf, *text, o, forced[i], n == 1);
                else copy_out_text(buf, *text, o.delim);
            }
        }
        buf += '\n';
        count++;
        LOGOS_TRY_VOID(flush());
    }
    if (o.format == CopyFormat::json && o.force_array) buf += "]\n";
    if (binary) put_be(buf, uint16_t(-1), 2);   // the trailer
    LOGOS_TRY_VOID(flush());
    t.rows.clear();
    p.changes = count;
    return {};
}

Expected<void> execute_named(Prepared& p)
{
    auto& st = *p.engine->st;
    LOGOS_TRY(auto target, find_prepared(*p.engine, p.stmt->name));
    if (p.exec_target != target || p.version != st.version()) {
        LOGOS_TRY_VOID(bind(p));
        LOGOS_TRY_VOID(settle_params(p));
    }
    if (p.params.size() < p.param_types.size()) {
        p.params.resize(p.param_types.size());
        for (size_t i = 0; i < p.param_types.size(); i++) {
            if (p.params[i].type == TypeId::unknown) p.params[i] = Value::null_of(p.param_types[i].id);
        }
    }
    auto& t = *target;
    t.params.clear();
    t.param_pool.clear();
    {
        Ctx ctx{&st, p.run_pool, p.params, {}, {}, {}};
        EngineSession session(*p.engine);
        ctx.session = &session;
        ctx.notices = &t.notices;
        for (const auto& a: p.exec_args) {
            LOGOS_TRY(Value v, eval(*a, RowRef{}, ctx));
            if (!v.null && has_bytes(v.type)) v.s = t.param_pool.keep(std::string(v.s));
            t.params.push_back(v);
        }
    }
    // The target re-planned since (DDL): its arguments to its parameters'
    // types now (Q-R10).
    if (t.version != st.version()) {
        LOGOS_TRY_VOID(rebind(t));
    }
    LOGOS_TRY_VOID(settle_params(t));
    auto r = execute(t);
    p.notices = std::move(t.notices);
    t.notices.clear();
    LOGOS_TRY_VOID(std::move(r));
    p.names = t.names;
    p.types = t.types;
    p.rows = std::move(t.rows);
    t.rows.clear();
    p.changes = t.changes;
    p.tag_override = t.tag;
    return {};
}

// A statement that writes: refused in a READ ONLY transaction.
// The statements that may change the store: a writer for them (P0.1), their
// branch committed; the others read the committed snapshot.
bool may_write(SK k)
{
    switch (k) {
        case SK::select: case SK::explain: case SK::show: case SK::declare_cursor: case SK::fetch:
        case SK::maintenance: case SK::begin: case SK::commit: case SK::rollback: case SK::savepoint:
        case SK::rollback_to: case SK::release: case SK::set: case SK::checkpoint: case SK::deallocate:
        case SK::prepare: case SK::close_cursor: case SK::set_transaction: case SK::listen:
        case SK::unlisten: case SK::notify:
        case SK::create_database: case SK::drop_database: case SK::alter_database:   // the server's
            return false;
        default:
            return true;
    }
}

bool writes(SK k)
{
    switch (k) {
        case SK::insert: case SK::update: case SK::delete_: case SK::create_table: case SK::drop_table:
        case SK::create_index: case SK::drop_index: case SK::create_view: case SK::drop_view: case SK::truncate:
        case SK::rename: case SK::alter_table: case SK::create_schema: case SK::drop_schema:
        case SK::create_sequence: case SK::alter_sequence: case SK::drop_sequence:
            return true;
        default:
            return false;
    }
}

// PostgreSQL's name of a writing statement in "cannot execute ... in a read-only transaction".
std::string write_word(const Stmt& s)
{
    switch (s.kind) {
        case SK::insert: return "INSERT";
        case SK::update: return "UPDATE";
        case SK::delete_: return "DELETE";
        case SK::create_table: return s.query ? "CREATE TABLE AS" : "CREATE TABLE";
        case SK::drop_table: return "DROP TABLE";
        case SK::create_index: return "CREATE INDEX";
        case SK::drop_index: return "DROP INDEX";
        case SK::create_view: return "CREATE VIEW";
        case SK::drop_view: return "DROP VIEW";
        case SK::truncate: return "TRUNCATE TABLE";
        case SK::create_schema: return "CREATE SCHEMA";
        case SK::drop_schema: return "DROP SCHEMA";
        case SK::create_sequence: return "CREATE SEQUENCE";
        case SK::alter_sequence: return "ALTER SEQUENCE";
        case SK::drop_sequence: return "DROP SEQUENCE";
        default: return "ALTER TABLE";
    }
}

// A transaction's modes (BEGIN's, SET TRANSACTION's): the settings
// transaction_isolation, transaction_read_only, transaction_deferrable for
// the transaction; dropped at its end.
Expected<void> set_transaction_modes(Engine& e, const std::vector<std::string>& modes)
{
    for (const auto& m: modes) {
        const auto eq = m.find('=');
        LOGOS_TRY_VOID(set_setting(e, m.substr(0, eq), {m.substr(eq + 1)}));
    }
    return {};
}


Expected<void> execute_statement(Prepared& p)
{
    auto& st = *p.engine->st;
    st.refresh();   // another session's committed DDL: its plan bound again below
    const Stmt& s = *p.stmt;
    p.rows.clear();
    p.next = 0;
    p.changes = 0;
    p.run_pool.clear();
    p.notices.clear();
    p.tag_override.clear();
    for (const auto& m: s.truncated) notice(p, "42622", m);

    if (writes(s.kind) && st.in_transaction()) {
        auto ro = p.engine->settings.find("transaction_read_only");
        if (ro != p.engine->settings.end() && ro->second == "on") {
            return sql_error("25006", std::format("cannot execute {} in a read-only transaction", write_word(s)));
        }
    }
    switch (s.kind) {
        case SK::begin: {
            if (st.in_transaction()) {
                notice(p, "25001", "there is already a transaction in progress", {}, "WARNING");
                return {};
            }
            end_transaction_modes(*p.engine);
            LOGOS_TRY_VOID(st.begin());
            p.engine->txn_settings = p.engine->settings;
            return set_transaction_modes(*p.engine, s.values);
        }
        case SK::set_transaction:
            if (s.or_replace) {
                // SET SESSION CHARACTERISTICS AS TRANSACTION: the defaults.
                for (const auto& m: s.values) {
                    const auto eq = m.find('=');
                    if (m.starts_with("transaction_deferrable")) continue;
                    LOGOS_TRY_VOID(set_setting(*p.engine, "default_" + m.substr(0, eq), {m.substr(eq + 1)}));
                }
                return {};
            }
            if (!st.in_transaction()) {
                notice(p, "25P01", "SET TRANSACTION can only be used in transaction blocks", {}, "WARNING");
                return {};
            }
            return set_transaction_modes(*p.engine, s.values);
        case SK::maintenance:
            for (size_t i = 0; i < s.names.size(); i++) {
                if (st.resolve(s.schemas[i], s.names[i]).empty()) {
                    return sql_error("42P01", std::format("relation \"{}\" does not exist", Storage::shown(s.schemas[i], s.names[i])));
                }
            }
            return {};
        case SK::checkpoint:
            if (st.in_transaction()) {
                p.engine->checkpoint_pending = true;
                return {};
            }
            return st.save();
        case SK::create_database: case SK::drop_database: case SK::alter_database:
            return database_statement(p);
        case SK::commit:
        case SK::rollback:
            if (!st.in_transaction()) {
                notice(p, "25P01", "there is no transaction in progress", {}, "WARNING");
                return {};
            }
            {
                if (s.kind == SK::commit) {
                    if (auto a = on_commit_actions(st); !a) {
                        // PostgreSQL's: an error at the commit rolls it back.
                        end_transaction_modes(*p.engine, true);
                        (void)st.rollback();
                        forget_rolled_back(st);
                        notify_at_end(*p.engine, false);
                        return a;
                    }
                }
                end_transaction_modes(*p.engine, s.kind == SK::rollback);
                auto r = s.kind == SK::commit ? st.commit() : st.rollback();
                if (s.kind == SK::rollback || !r) forget_rolled_back(st);
                notify_at_end(*p.engine, s.kind == SK::commit && r);
                if (p.engine->cursors) cursors_at_end(*p.engine->cursors, r && s.kind == SK::commit);
                if (r) checkpoint_at_end(p);
                return r;
            }
        case SK::close_cursor:
            if (s.name.empty()) {
                if (p.engine->cursors) p.engine->cursors->by_name.clear();
                return {};
            }
            if (!p.engine->cursors || !p.engine->cursors->by_name.erase(s.name)) {
                return sql_error("34000", std::format("cursor \"{}\" does not exist", s.name));
            }
            return {};
        case SK::savepoint: {
            LOGOS_TRY_VOID(st.savepoint(s.name));
            p.engine->sp_settings.push_back({s.name, p.engine->settings, p.engine->local_saved, p.engine->local_search_path});
            p.engine->sp_notify.emplace_back(p.engine->notes.size(), p.engine->listens.size());
            p.engine->sp_cursors.push_back(p.engine->cursors ? p.engine->cursors->next_seq : 0);
            p.engine->sp_sub.push_back(++p.engine->sub_seq);
            return {};
        }
        case SK::rollback_to: {
            LOGOS_TRY_VOID(st.rollback_to(s.name));
            // The settings as at the savepoint (it stays; the later ones go).
            auto& sps = p.engine->sp_settings;
            auto it = std::find_if(sps.rbegin(), sps.rend(), [&](const auto& x) { return x.name == s.name; });
            if (it != sps.rend()) {
                sps.erase(it.base(), sps.end());
                p.engine->settings = sps.back().settings;
                p.engine->local_saved = sps.back().local_saved;
                p.engine->local_search_path = sps.back().local_search_path;
                p.engine->identity_stale = true;
                notify_rollback_to(*p.engine, sps.size() - 1);
                if (p.engine->sp_notify.size() > sps.size()) p.engine->sp_notify.resize(sps.size());
                auto& spc = p.engine->sp_cursors;
                if (spc.size() >= sps.size()) {
                    const uint64_t first = spc[sps.size() - 1];
                    if (p.engine->cursors) {
                        std::erase_if(p.engine->cursors->by_name, [&](const auto& kv) { return kv.second->seq >= first; });
                    }
                    spc.resize(sps.size());
                }
                // The savepoint stays, as a new subtransaction.
                auto& sub = p.engine->sp_sub;
                if (sub.size() >= sps.size()) {
                    sub.resize(sps.size());
                    // Its work and its children's undone: their numbers are
                    // the savepoint's and the later ones.
                    for (auto* m: {&p.engine->created_in, &p.engine->truncated_in}) {
                        std::erase_if(*m, [&](const auto& kv) { return kv.second >= sub.back(); });
                    }
                    sub.back() = ++p.engine->sub_seq;
                }
            }
            return {};
        }
        case SK::release: {
            LOGOS_TRY_VOID(st.release(s.name));
            auto& sps = p.engine->sp_settings;
            auto it = std::find_if(sps.rbegin(), sps.rend(), [&](const auto& x) { return x.name == s.name; });
            if (it != sps.rend()) sps.erase(std::prev(it.base()), sps.end());
            if (p.engine->sp_notify.size() > sps.size()) p.engine->sp_notify.resize(sps.size());
            if (p.engine->sp_cursors.size() > sps.size()) p.engine->sp_cursors.resize(sps.size());
            auto& sub = p.engine->sp_sub;
            if (sub.size() > sps.size()) {
                const uint64_t parent = sps.empty() ? p.engine->top_sub : sub[sps.size() - 1];
                const uint64_t first = sub[sps.size()];
                for (auto* m: {&p.engine->created_in, &p.engine->truncated_in}) {
                    for (auto& [oid, at]: *m) {
                        if (at >= first) at = parent;
                    }
                }
                sub.resize(sps.size());
            }
            return {};
        }
        case SK::listen:
        case SK::unlisten:
        case SK::notify: {
            if (s.kind == SK::notify) {
                LOGOS_TRY_VOID(queue_notify(*p.engine, s.name, s.values.empty() ? std::string_view{} : std::string_view(s.values[0])));
                if (!st.in_transaction()) notify_at_end(*p.engine, true);
                return {};
            }
            session_of(*p.engine);
            p.engine->listens.emplace_back(s.kind == SK::listen ? 'l' : 'u', s.name);
            if (!st.in_transaction()) notify_at_end(*p.engine, true);
            return {};
        }
        case SK::set: {
            Engine& e = *p.engine;
            const bool path = lower_ascii(s.name) == "search_path";
            const ParamDef* def = path ? nullptr : find_param(s.name);
            const std::string key = def ? lower_ascii(def->name) : std::string();
            if (s.local && !in_local_scope(e)) {
                // PostgreSQL's: until the transaction's end; outside one, nothing
                // (Q-R27: a session beside another's transaction took that one's).
                notice(p, "25P01", "SET LOCAL can only be used in transaction blocks", {}, "WARNING");
                return {};
            }
            if (s.local && e.implicit_warn) notice(p, "25P01", "SET LOCAL can only be used in transaction blocks", {}, "WARNING");
            if (s.values.empty() && lower_ascii(s.name) == "all") {
                // RESET ALL: every setting the session set, its user and the
                // transaction's modes apart (PostgreSQL's).
                return reset_all(e, false);
            }
            remember_session_set(e, s.name, s.local);
            if (key == "application_name" && s.values.size() == 1) {
                // The cut's NOTICE, PostgreSQL's truncate_identifier.
                const auto clean = clean_application_name(s.values[0]);
                std::string full;
                for (char c: s.values[0]) {
                    const auto b = uint8_t(c);
                    full += b < 32 || b > 126 ? std::format("\\x{:02x}", b) : std::string(1, c);
                }
                if (full.size() > 63) notice(p, "42622", std::format("identifier \"{}\" will be truncated to \"{}\"", full, clean));
            }
            return set_setting(e, s.name, s.values);
        }
        case SK::deallocate:
            if (s.name.empty()) {
                if (p.engine->prepared) p.engine->prepared->by_name.clear();
                return {};
            }
            if (!p.engine->prepared || !p.engine->prepared->by_name.erase(s.name)) {
                return sql_error("26000", std::format("prepared statement \"{}\" does not exist", s.name));
            }
            return {};
        case SK::prepare: return prepare_named(p);
        case SK::execute: return execute_named(p);
        case SK::copy:
            if (!s.copy->from) return run_copy_to(p);
            break;
        case SK::show: {
            LOGOS_TRY_VOID(bind(p));   // the value now
            break;
        }
        default: break;
    }

    if (p.version != st.version()) {
        LOGOS_TRY_VOID(rebind(p));
        // The values bound before are of the old plan's parameter types: to
        // the new ones (Q-R10: text bytes were read as an array, a crash).
        LOGOS_TRY_VOID(settle_params(p));
    }
    if ((s.kind == SK::select || s.kind == SK::explain || s.kind == SK::declare_cursor) && p.params.size() < p.param_types.size()) {
        p.params.resize(p.param_types.size());
        for (size_t i = 0; i < p.param_types.size(); i++) {
            if (p.params[i].type == TypeId::unknown) p.params[i] = Value::null_of(p.param_types[i].id);
        }
    }

    if (p.plan && !p.jit_tried && the_jit_mode != JitMode::off) {
        p.runs++;
        if (the_jit_mode == JitMode::on || p.runs >= 2 || scanned(*p.plan) >= 10000) {
            p.jit_tried = true;
            jit_compile(*p.plan);
        }
    }

    const bool writes = may_write(s.kind) || p.writes_sequences;
    if (writes) {
        // The branch's writer waited for (P0: one writer per branch).
        auto lt = std::chrono::milliseconds(0), stt = std::chrono::milliseconds(0);
        if (auto it = p.engine->settings.find("lock_timeout"); it != p.engine->settings.end()) lt = timeout_of(it->second);
        if (auto it = p.engine->settings.find("statement_timeout"); it != p.engine->settings.end()) stt = timeout_of(it->second);
        st.set_lock_timeout(lt, stt);
    }
    LOGOS_TRY_VOID(st.begin_statement(writes));
    Ctx ctx{&st, p.run_pool, p.params, {}, {}, {}};
    EngineSession session(*p.engine);
    ctx.session = &session;
    ctx.notices = &p.notices;
    if (st.in_transaction()) {
        if (p.engine->txn_now == INT64_MIN) p.engine->txn_now = wall_clock_tstz();
        ctx.now = p.engine->txn_now;
    }
    // The session's extra_float_digits, for the run and its rows' reading (F66).
    {
        int efd = 1;
        if (auto it = p.engine->settings.find("extra_float_digits"); it != p.engine->settings.end()) {
            efd = std::atoi(it->second.c_str());
        }
        p.float_digits = efd;
        set_extra_float_digits(efd);
    }
    Expected<void> r = [&]() -> Expected<void> {
        // The statement's start took the catalog committed since the bind
        // above (another session's DDL: a write waited for the writer it
        // held; P-R3: a read of another thread took a later head and catalog
        // pair, the plan's containers gone from it): bound again to it.
        if (p.version != st.version()) {
            LOGOS_TRY_VOID(rebind(p));
            LOGOS_TRY_VOID(settle_params(p));
        }
        LOGOS_TRY_VOID(arm_interrupt(*p.engine, ctx));
        switch (s.kind) {
            case SK::select:
            case SK::explain:
            case SK::show: {
                p.rows = Rows(p.plan->types);
                LOGOS_TRY(bool ok, run(*p.plan, ctx, [&](RowRef row) -> Expected<bool> {
                    LOGOS_TRY(uint32_t n, p.rows.append(row));
                    (void)n;
                    return true;
                }));
                (void)ok;
                return {};
            }
            case SK::declare_cursor: return declare_cursor(p, ctx);
            case SK::fetch: return fetch_cursor(p);
            case SK::insert:
                p.described = true;   // the run binds what describe_dml would
                return run_insert(p, ctx);
            case SK::update:
            case SK::delete_:
                p.described = true;
                return run_update_delete(p, ctx);
            case SK::copy: return run_copy_from(p, ctx);
            default: return run_ddl(p, ctx);
        }
    }();
    // The statements that may change the store: their branch is committed,
    // the others' dropped (P1 step 3: a SET, a LISTEN committed an unchanged
    // branch, the master moved under another session's open transaction,
    // whose COMMIT then failed).
    const bool wrote = writes;
    // A transaction block that wrote commits its branch; one that only read
    // drops it (P1 step 2c: committing it put back a master another
    // session's commit had replaced).
    if (wrote && st.in_transaction()) st.mark_written();
    // A statement outside a transaction block commits at its end: its ON COMMIT actions.
    if (r && wrote && !st.in_transaction()) r = on_commit_actions(st);
    auto e = st.end_statement(bool(r), wrote);
    if (!r && !st.in_transaction()) forget_rolled_back(st);
    if (!st.in_transaction()) notify_at_end(*p.engine, r && e);
    LOGOS_TRY_VOID(std::move(r));
    return e;
}

}

// ---- the API

// A wait for the writer in the session's pg_stat_activity entry: wait_event
// Lock (P4: the store's writer, PostgreSQL's transactionid lock).
static std::function<void (bool)> wait_hook(Engine& e)
{
    return [&e](bool on) {
        if (!e.session) return;
        std::lock_guard lk(e.session->mutex);
        if (on) {
            e.session->wait_event_type = "Lock";
            e.session->wait_event = "transactionid";
        }
        else {
            e.session->wait_event_type.clear();
            e.session->wait_event.clear();
        }
    };
}

Expected<Database> Database::open()
{
    if (const char* k = std::getenv("MEMORIA_SQL_STORE"); k && std::string_view(k) == "oltp") {
        static std::atomic<uint64_t> n{0};
        const char* dir = std::getenv("TMPDIR");
        const std::string path = std::format("{}/memoria-sql-{}-{}.oltp", dir && *dir ? dir : "/tmp", ::getpid(), n++);
        if (jsonb_supported()) {
            LOGOS_TRY_VOID(register_writ_numeric());
        }
        auto e = std::make_shared<Engine>(std::make_shared<Core>());
        LOGOS_TRY(e->st, Storage::create(path, true));
        e->st->set_settings_source(&e->settings);
        e->st->set_interrupt(e->interrupt.get());
        e->st->set_wait_hook(wait_hook(*e));
        return Database(std::move(e));
    }
    auto e = std::make_shared<Engine>(std::make_shared<Core>());
    LOGOS_TRY(e->st, Storage::create());
    e->st->set_settings_source(&e->settings);
    e->st->set_interrupt(e->interrupt.get());
    e->st->set_wait_hook(wait_hook(*e));
    return Database(std::move(e));
}

Expected<Database> Database::open(std::string_view path)
{
    return open(path, StoreKind::memory);
}

Expected<Database> Database::open(std::string_view path, StoreKind kind)
{
    // jsonb's numbers in the file's values and keys (Q-R23).
    if (jsonb_supported()) {
        LOGOS_TRY_VOID(register_writ_numeric());
    }
    auto e = std::make_shared<Engine>(std::make_shared<Core>());
    LOGOS_TRY(e->st, Storage::open(std::string(path), kind == StoreKind::oltp));
    e->st->set_settings_source(&e->settings);
    e->st->set_interrupt(e->interrupt.get());
    e->st->set_wait_hook(wait_hook(*e));
    Database db(std::move(e));
    // The temporary schemas a process left (it ended before its sessions did).
    for (const auto& [name, oid]: db.e_->st->contents().schemas) {
        if (Storage::is_temp_schema(name)) {
            LOGOS_TRY_VOID(db.exec(std::format("DROP SCHEMA {} CASCADE", sql_ident(name))));
        }
    }
    return db;
}

StoreKind Database::store_kind() const
{
    return e_->st->oltp() ? StoreKind::oltp : StoreKind::memory;
}

Database Database::session() const
{
    auto e = std::make_shared<Engine>(e_->core, e_->st->session());
    e->st->set_settings_source(&e->settings);
    e->st->set_interrupt(e->interrupt.get());
    e->st->set_wait_hook(wait_hook(*e));
    return Database(std::move(e));
}

Expected<void> Database::checkpoint()
{
    // A server's call outside a statement: one of the thread's (A-R1: a
    // StackSuspend inside, unanchored, put back another session's stack top).
    StackAnchor anchor;
    return e_->st->save();
}


Expected<void> Database::close()
{
    StackAnchor anchor;
    auto& st = *e_->st;
    e_->closed = true;
    if (st.path().empty()) return {};
    if (st.in_transaction()) (void)st.rollback();
    // The session's temporary relations go with it.
    if (st.temp() && !st.temp()->name.empty()) {
        LOGOS_TRY_VOID(exec("DISCARD TEMP"));
    }
    if (!st.dirty()) return {};
    return st.save();
}

bool Database::in_transaction() const
{
    return e_->st->in_transaction();
}

bool Database::portable() const
{
    const auto& t = e_->st->temp();
    return !e_->st->in_transaction() && !(t && !t->name.empty());
}

bool Database::dirty() const
{
    return e_->st->dirty();
}

bool Database::views_write_sequences() const
{
    return e_->st->views_write_sequences();
}

void Database::release_view() noexcept
{
    if (in_transaction() || !e_->st) return;
    e_->st->release_view();
}

void Database::release_thread_reads() noexcept
{
    Storage::release_thread_reads();
}

void Database::close_thread_reads_of() const noexcept
{
    e_->st->close_thread_reads_of();
}

Expected<void> Database::copy_to(const std::string& path)
{
    StackAnchor anchor;
    return e_->st->copy_to(path);
}

Database::CacheBounds Database::default_cache_bounds() noexcept
{
    CacheBounds b;
    Storage::default_cache_bounds(b.writer, b.domain, b.reader);
    return b;
}

Expected<bool> Database::set_cache_bounds(const CacheBounds& bounds)
{
    StackAnchor anchor;
    return e_->st->set_cache_bounds(bounds.writer, bounds.domain, bounds.reader);
}

std::optional<uint64_t> Database::device_reads() const
{
    return e_->st->device_reads();
}

std::optional<uint64_t> Database::cache_resident_bytes() const
{
    return e_->st->cache_resident_bytes();
}

void Database::close_thread_reads() noexcept
{
    Storage::close_thread_reads();
}

void Database::fail_transaction()
{
    if (e_->st->in_transaction()) e_->st->abort();
}

void Database::set_implicit_block(bool on, bool warn)
{
    e_->implicit_block = on;
    e_->implicit_warn = on && warn;
}

void Database::end_implicit_block()
{
    e_->implicit_block = e_->implicit_warn = false;
    restore_locals(*e_);
}

char Database::transaction_status() const
{
    if (!e_->st->in_transaction()) return 'I';
    return e_->st->aborted() ? 'E' : 'T';
}

bool Database::Settings::has_temp() const
{
    return temp && !temp->name.empty();
}

Database::Settings Database::settings() const
{
    return Settings{e_->st->search_path(), e_->settings, e_->cursors, e_->prepared, e_->st->temp(), e_->session,
                    e_->local_saved, e_->local_search_path};
}

void Database::set_settings(Settings s)
{
    if (s.search_path != e_->st->search_path()) e_->st->set_search_path(std::move(s.search_path));
    auto user = [](const std::map<std::string, std::string>& m) {
        auto it = m.find("session_authorization");
        return it == m.end() ? std::string_view() : std::string_view(it->second);
    };
    const bool other_user = user(e_->settings) != user(s.values);
    e_->settings = std::move(s.values);
    e_->identity_stale = true;
    if (other_user) e_->st->user_changed();
    e_->cursors = std::move(s.cursors);
    e_->prepared = std::move(s.prepared);
    e_->st->set_temp(std::move(s.temp));
    e_->session = std::move(s.session);
    e_->local_saved = std::move(s.local_saved);
    e_->local_search_path = std::move(s.local_search_path);
}

void Database::set_session(int32_t pid, std::function<void()> wake)
{
    auto& me = session_of(*e_);
    me.pid = pid;
    me.wake = std::move(wake);
}

std::vector<Notification> Database::take_notifications()
{
    if (!e_->session) return {};
    std::lock_guard lk(e_->session->mutex);
    auto& in = e_->session->inbox;
    std::vector<Notification> r(std::make_move_iterator(in.begin()), std::make_move_iterator(in.end()));
    in.clear();
    e_->session->pending.store(false, std::memory_order_relaxed);
    return r;
}

std::vector<Notification> Database::Settings::take_notifications() const
{
    if (!session) return {};
    std::lock_guard lk(session->mutex);
    std::vector<Notification> r(std::make_move_iterator(session->inbox.begin()), std::make_move_iterator(session->inbox.end()));
    session->inbox.clear();
    session->pending.store(false, std::memory_order_relaxed);
    return r;
}

bool Database::Settings::has_notifications() const noexcept
{
    return session && session->pending.load(std::memory_order_acquire);
}

bool Database::Settings::waiting() const
{
    if (!session) return false;
    std::lock_guard lk(session->mutex);
    return session->wait_event_type == "Lock";
}

void Database::Settings::set_waiting(bool on, bool acquired) const
{
    if (!session) return;
    auto& s = *session;
    const int64_t now = wall_clock_tstz();
    std::lock_guard lk(s.mutex);
    if (on) {
        s.state = SessionEntry::State::active;
        if (!s.xact_start) s.xact_start = now;
        s.query = s.client_query;
        s.query_start = s.state_change = now;
        s.wait_event_type = "Lock";
        s.wait_event = "transactionid";
        return;
    }
    s.wait_event_type.clear();
    s.wait_event.clear();
    if (!acquired) {
        s.state = SessionEntry::State::idle;
        s.xact_start = 0;
        s.state_change = now;
    }
}

void Database::Settings::set_client_query(std::string text) const
{
    if (!session) return;
    // pg_stat_activity.query: track_activity_query_size's 1024 less the NUL,
    // cut at a character's start (Q-R32: a 4 MB text kept whole).
    constexpr size_t Max = 1023;
    if (text.size() > Max) {
        size_t n = Max;
        while (n > 0 && (uint8_t(text[n]) & 0xC0) == 0x80) n--;
        text.resize(n);
        text.shrink_to_fit();
    }
    std::lock_guard lk(session->mutex);
    session->client_query = std::move(text);
}

void Database::Settings::end_session() const
{
    if (!session) return;
    std::function<void()> wake;
    {
        std::lock_guard lk(session->mutex);
        session->ended = true;
        wake = std::move(session->wake);   // destroyed outside the lock
        session->wake = {};
        session->channels.clear();
        session->inbox.clear();
        session->pending.store(false, std::memory_order_relaxed);
    }
}

Expected<void> Database::add_prepared(std::string_view name, const Statement& st)
{
    if (e_->prepared && e_->prepared->by_name.contains(name)) {
        return sql_error("42P05", std::format("prepared statement \"{}\" already exists", name));
    }
    if (!e_->prepared) e_->prepared = std::make_shared<NamedStatements>();
    e_->prepared->by_name.emplace(std::string(name), NamedStatement{st.p_, false});
    return {};
}

std::optional<Statement> Database::find_prepared(std::string_view name) const
{
    if (!e_->prepared) return std::nullopt;
    auto it = e_->prepared->by_name.find(name);
    if (it == e_->prepared->by_name.end()) return std::nullopt;
    return Statement(it->second.p, e_);
}

bool Database::drop_prepared(std::string_view name)
{
    if (!e_->prepared) return false;
    if (name.empty()) {
        const bool any = !e_->prepared->by_name.empty();
        e_->prepared->by_name.clear();
        return any;
    }
    auto it = e_->prepared->by_name.find(name);
    if (it == e_->prepared->by_name.end()) return false;
    e_->prepared->by_name.erase(it);
    return true;
}

Expected<void> Database::set(std::string_view name, std::string_view value)
{
    LOGOS_TRY_VOID(set_text(*e_, name, value));
    if (e_->session) note_identity(*e_, *e_->session);   // a startup's user and application
    return {};
}

Expected<void> Database::set_startup(std::string_view name, std::string_view value)
{
    LOGOS_TRY_VOID(set(name, value));
    const ParamDef* d = lower_ascii(name) == "search_path" ? nullptr : find_param(name);
    session_of(*e_).reset_values[d ? lower_ascii(d->name) : lower_ascii(name)] = std::string(value);
    return {};
}


Expected<std::string> Database::show(std::string_view name) const
{
    return show_setting(*e_, name);
}

std::shared_ptr<Interrupt> Database::interrupt() const
{
    return e_->interrupt;
}

namespace {

// The reported parameters and their keys, found once.
const std::vector<std::pair<const ParamDef*, std::string>>& reported_params()
{
    static const auto r = [] {
        std::vector<std::pair<const ParamDef*, std::string>> v;
        for (const auto& p: params()) {
            if (p.reported) v.emplace_back(&p, lower_ascii(p.name));
        }
        return v;
    }();
    return r;
}

template <typename Fn>
void each_reported_of(const std::map<std::string, std::string>& values, const std::vector<std::string>& path, Fn&& fn)
{
    for (const auto& [p, key]: reported_params()) {
        auto it = values.find(key);
        fn(p->name, it != values.end() ? std::string_view(it->second) : p->value);
    }
    std::string text;
    for (const auto& n: path) text += (text.empty() ? "" : ", ") + sql_ident(n);
    fn("search_path", text);
}

}

std::vector<std::pair<std::string, std::string>> Database::reported() const
{
    std::vector<std::pair<std::string, std::string>> r;
    each_reported_of(e_->settings, e_->st->search_path(), [&](std::string_view k, std::string_view v) { r.emplace_back(k, v); });
    return r;
}

std::vector<std::pair<std::string, std::string>> Database::reported(const Settings& s)
{
    std::vector<std::pair<std::string, std::string>> r;
    each_reported_of(s.values, s.search_path, [&](std::string_view k, std::string_view v) { r.emplace_back(k, v); });
    return r;
}

void Database::each_reported(const Settings& s, const std::function<void(std::string_view, std::string_view)>& fn)
{
    each_reported_of(s.values, s.search_path, fn);
}

void Database::each_reported(const std::function<void(std::string_view, std::string_view)>& fn) const
{
    each_reported_of(e_->settings, e_->st->search_path(), fn);
}

Expected<void> Database::attach(std::string name, std::shared_ptr<const tables::Relation> rel)
{
    LOGOS_TRY(auto e, make_external(std::move(name), std::move(rel)));
    LOGOS_TRY_VOID(e_->st->attach(std::move(e)));
    // Bound plans may name a relation of that name no longer (a view's, a table's):
    // nothing to invalidate, as a name taken is refused.
    return {};
}

Expected<Statement> Database::prepare(std::string_view sql, std::span<const SqlType> declared)
{
    StackAnchor anchor;   // the recursions' depth is measured from here (Q-R9)
    auto r = [&]() -> Expected<Statement> {
        LOGOS_TRY(auto stmts, parse_sql(sql));
        if (stmts.size() != 1) {
            return sql_error("42601", stmts.empty() ? "an empty statement" : "cannot prepare more than one statement");
        }
        e_->st->refresh();   // bound against the catalog committed now
        auto p = std::make_shared<Prepared>();
        p->engine = e_.get();
        p->stmt = stmts[0];
        p->text = std::string(sql);
        p->declared.assign(declared.begin(), declared.end());
        LOGOS_TRY_VOID(bind(*p));
        return Statement(std::move(p), e_);
    }();
    // PostgreSQL's: an error in a transaction, a statement's parse or bind's
    // too, aborts it.
    if (!r && e_->st->in_transaction()) e_->st->abort();
    return r;
}

Expected<void> Database::exec(std::string_view sql)
{
    StackAnchor anchor;   // the recursions' depth is measured from here (Q-R9)
    auto parsed = parse_sql(sql);
    if (!parsed) {
        fail_transaction();
        return std::unexpected(std::move(parsed.error()));
    }
    auto stmts = std::move(*parsed);
    for (auto& s: stmts) {
        // Bound against the catalog committed now, as prepare()'s (a session
        // made before another's DDL bound against the catalog it began with:
        // 42P01 for a table made since).
        e_->st->refresh();
        auto p = std::make_shared<Prepared>();
        p->engine = e_.get();
        p->stmt = s;
        p->text = s->text;
        if (auto b = bind(*p); !b) {
            // As prepare(): an error in a transaction aborts it.
            if (e_->st->in_transaction()) e_->st->abort();
            return b;
        }
        Statement st(std::move(p), e_);
        if (auto r = st.require_no_params(); !r) {
            fail_transaction();
            return r;
        }
        while (true) {
            LOGOS_TRY(bool row, st.step());
            if (!row) break;
        }
    }
    return {};
}

Expected<void> Statement::bind(int index, const Value& v)
{
    if (index < 1) {
        return sql_error("08P01", std::format("there is no parameter ${}", index));
    }
    auto& p = *p_;
    const size_t i = size_t(index - 1);
    if (p.params.size() <= i) p.params.resize(i + 1);
    SqlType t = i < p.param_types.size() ? p.param_types[i] : SqlType{};
    Value x = v;
    // The value's bytes copied: a string's, bytea's, an untyped literal's
    // (the caller's buffer may go before the statement runs).
    if (!x.null && has_bytes(x.type)) {
        x.s = p.param_pool.keep(std::string(x.s));
    }
    LOGOS_TRY(p.params[i], param_value(x, t, p.param_pool));
    return {};
}

void Statement::clear_bindings()
{
    p_->params.clear();
    p_->param_pool.clear();
}

Expected<bool> Statement::step()
{
    StackAnchor anchor;   // the recursions' depth is measured from here (Q-R9)
    auto& p = *p_;
    if (!p.executed) {
        p.executed = true;
        LOGOS_TRY_VOID(execute(p));
    }
    if (p.next < p.rows.size()) {
        p.current.resize(p.rows.arity());
        p.rows.decode(p.next++, p.current);
        // Its rows read as the session's (another session's statement may have run between).
        set_extra_float_digits(p.float_digits);
        return true;
    }
    return false;
}

void Statement::reset()
{
    p_->executed = false;
    p_->rows.clear();
    p_->current.clear();
    p_->next = 0;
}

size_t Statement::column_count() const
{
    describe_dml(*p_);
    return p_->types.size();
}
const std::string& Statement::column_name(size_t i) const { return p_->names[i]; }
SqlType Statement::column_type(size_t i) const { return p_->types[i]; }
ColumnOrigin Statement::column_origin(size_t i) const
{
    // A SELECT's plan (a DML statement's RETURNING: none).
    const auto& p = p_->plan;
    return p && p_->stmt && p_->stmt->kind == SK::select && i < p->origins.size() ? p->origins[i] : ColumnOrigin{};
}
const Value& Statement::column(size_t i) const { return p_->current[i]; }
const std::vector<Notice>& Statement::notices() const { return p_->notices; }
int64_t Statement::changes() const { return p_->changes; }
void Statement::fix_result_shape()
{
    p_->fixed_shape = true;
    if (p_->stmt->kind == SK::select && p_->shape.empty()) {
        p_->shape = p_->types;
        p_->shape_names = p_->names;
    }
}

Expected<void> Statement::require_no_params() const
{
    const size_t n = param_count();
    if (n == 0) return {};
    return sql_error("42P02", std::format("there is no parameter ${}", n));
}

size_t Statement::param_count() const
{
    describe_dml(*p_);
    return p_->param_types.size();
}
SqlType Statement::param_type(size_t i) const
{
    describe_dml(*p_);
    if (i >= p_->param_types.size() || p_->param_types[i].id == TypeId::unknown) return SqlType{TypeId::text};
    return p_->param_types[i];
}
const std::string& Statement::tag() const { return p_->tag; }
bool Statement::writes_sequences() const
{
    return p_->writes_sequences;
}

const std::string& Statement::text() const { return p_->text; }

void Statement::copy_streams(CopyStreams s) { p_->copy_io = std::move(s); }

CopyDir Statement::copy_direction() const
{
    const Stmt& s = *p_->stmt;
    if (s.kind != SK::copy || !s.copy->stdio) return CopyDir::none;
    return s.copy->from ? CopyDir::in : CopyDir::out;
}

bool Statement::copy_binary() const { return p_->copy_opts.format == CopyFormat::binary; }

size_t Statement::copy_column_count() const
{
    // A client's CopyInResponse or CopyOutResponse goes before the run: the
    // columns of the catalog now (Q-R21). A rebind's error is the run's.
    p_->engine->st->refresh();
    if (p_->version != p_->engine->st->version()) (void)rebind(*p_);
    return p_->copy_opts.format == CopyFormat::json ? 1 : p_->copy_names.size();
}

void Database::allow_server_files(bool on) { e_->server_files = on; }

void Database::set_server_hooks(ServerHooks hooks)
{
    e_->domains = std::make_shared<const ServerHooks>(std::move(hooks));
}

void Database::set_name(std::string name)
{
    e_->st->set_name(std::move(name));
}

std::string Database::name() const
{
    return database_name(*e_->st);
}

uint32_t Database::database_oid() const
{
    return e_->st->database_oid();
}

Expected<void> Database::set_database_oid(uint32_t oid)
{
    StackAnchor anchor;
    return e_->st->set_database_oid(oid);
}

}
