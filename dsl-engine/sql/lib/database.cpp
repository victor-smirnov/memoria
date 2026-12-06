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

#include "engine.hpp"
#include "settings.hpp"

#include <memoria/sql/datetime.hpp>
#include <memoria/sql/parser.hpp>

#include <cctype>
#include <chrono>
#include <format>
#include <algorithm>
#include <regex>
#include <unordered_set>

namespace memoria::sql {

using namespace ast;

class Engine {
public:
    std::unique_ptr<Storage> st;
    std::map<std::string, std::string> settings;   // SET's, by lower-case name (settings.hpp)
    std::shared_ptr<Cursors> cursors;              // the session's (S3): null until a DECLARE
    std::shared_ptr<NamedStatements> prepared;     // the session's: null until a PREPARE

    // A database in a file is written when it closes (its transaction, if
    // one is open, rolled back): an error then cannot be reported.
    ~Engine()
    {
        if (!st || st->path().empty() || !st->dirty()) return;
        if (st->in_transaction()) (void)st->rollback();
        if (auto r = st->save(); !r) {
            std::fprintf(stderr, "memoria sql: %s not written: %s\n", st->path().c_str(), to_string(r.error()).c_str());
        }
    }
};

struct Prepared {
    std::shared_ptr<Engine> engine;
    StmtP stmt;
    std::string text;

    // Bound
    bool describing{};          // a DML statement bound to describe it, not run
    bool described{true};       // its parameters' types and columns known (a DML statement's: on demand)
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

namespace {

// The rows of the tables a plan scans, as their row ids estimate them (a
// read by an index few: none counted).
int64_t scanned(const Plan& p)
{
    int64_t n = p.kind == PK::scan && p.table && !p.index ? p.table->next_rowid - 1 : 0;
    if (p.in) n += scanned(*p.in);
    if (p.in2) n += scanned(*p.in2);
    return n;
}

const JitMode the_jit_mode = jit_mode_from_env();

}

// ---- the declared table

// A table's column of the type: any but a record or a reg type (arrays are
// stored as their bytes; docs/sql-testing-plan.md, F10).
Expected<void> storable(const std::string& col, SqlType type)
{
    if (type.id == TypeId::record || is_reg(type.id)) {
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
        if (col.type.id == TypeId::array) {
            return sql_error("0A000", std::format("column \"{}\": a key or an index over a column of type {} is not supported yet",
                                                  col.name, type_name(col.type)));
        }
    }
    return {};
}

Expected<std::shared_ptr<Table>> table_of(const Stmt& s)
{
    auto t = std::make_shared<Table>();
    t->name = s.name;
    t->sql = s.text;
    for (const auto& c: s.columns) {
        if (t->find(c.name) >= 0) {
            return sql_error("42701", std::format("column \"{}\" specified more than once", c.name));
        }
        auto type = type_of_name(c.type.name, c.type.m1, c.type.m2);
        if (!type) {
            return sql_error("42704", std::format("type \"{}\" does not exist", c.type.name));
        }
        LOGOS_TRY_VOID(storable(c.name, *type));
        Column col;
        col.name = c.name;
        col.type = *type;
        col.not_null = c.not_null || c.primary;
        col.default_ = c.default_;
        t->cols.push_back(std::move(col));
    }
    if (s.multiple_pk) {
        return sql_error("42P16", std::format("multiple primary keys for table \"{}\" are not allowed", s.name));
    }
    for (size_t k = 0; k < s.unique_keys.size(); k++) {
        UniqueKey u;
        const bool pk = s.has_pk && k == 0;
        std::string name = s.name;
        for (const auto& c: s.unique_keys[k]) {
            const int i = t->find(c);
            if (i < 0) {
                return sql_error("42703", std::format("column \"{}\" named in key does not exist", c));
            }
            u.cols.push_back(i);
            if (pk) t->cols[size_t(i)].not_null = true;
            name += "_" + c;
        }
        LOGOS_TRY_VOID(keyable(*t, u.cols));
        u.name = pk ? s.name + "_pkey" : name + "_key";
        u.primary = pk;
        if (k < s.key_names.size() && !s.key_names[k].empty()) u.name = s.key_names[k];
        t->uniques.push_back(std::move(u));
    }
    // CHECK constraints: an unnamed one is <table>_<column>_check when it
    // reads one column, else <table>_check, numbered when taken (PostgreSQL's
    // ChooseConstraintName).
    auto taken = [&](const std::string& n) {
        for (const auto& c: t->checks) {
            if (c.name == n) return true;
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
            const std::string base = s.name + (cols.size() == 1 ? "_" + cols[0] : "") + "_check";
            name = base;
            for (int n = 1; taken(name); n++) name = base + std::to_string(n);
        }
        t->checks.push_back(Table::Check{name, c.expr});
    }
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
        auto type = type_of_name(c.type.name, c.type.m1, c.type.m2);
        if (!type) {
            return sql_error("42704", std::format("type \"{}\" does not exist", c.type.name));
        }
        LOGOS_TRY_VOID(storable(c.name, *type));
        Column col;
        col.name = c.name;
        col.type = *type;
        col.not_null = c.not_null;
        col.default_ = c.default_;
        t.cols.push_back(std::move(col));
        for (const auto& k: s.checks) {
            std::string name = k.name;
            if (name.empty()) {
                const std::string base = t.name + "_" + c.name + "_check";
                name = base;
                auto taken = [&](const std::string& n) {
                    return std::ranges::any_of(t.checks, [&](const Table::Check& x) { return x.name == n; });
                };
                for (int i = 1; taken(name); i++) name = base + std::to_string(i);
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
    return st.table(key) || st.view(key) || st.index(key) || st.external(key);
}

std::string index_name(const Table& t, const std::vector<std::string>& cols, const Storage& st)
{
    std::string base = t.name;
    for (const auto& c: cols) base += "_" + c;
    base += "_idx";
    std::string name = base;
    for (int n = 1; name_taken(st, t.schema, name); n++) {
        name = base + std::to_string(n);
    }
    return name;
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
    auto it = e.settings.find(lower_ascii(def->name));
    return it != e.settings.end() ? it->second : std::string(def->value);
}

// SET name = values; RESET name (no values).
Expected<void> set_setting(Engine& e, std::string_view name, const std::vector<std::string>& values)
{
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
        e.settings.erase(key);
        return {};
    }
    std::string text;
    for (const auto& v: values) text += (text.empty() ? "" : ", ") + v;
    LOGOS_TRY(auto v, check_setting(*def, text));
    e.settings[key] = std::move(v);
    return {};
}

// SET's text form: search_path's list split as SET's.
Expected<void> set_text(Engine& e, std::string_view name, std::string_view value)
{
    if (lower_ascii(name) == "search_path") {
        // A list as SET's: names split at commas, spaces and quotes dropped.
        std::vector<std::string> path;
        std::string cur;
        bool quoted = false;
        for (char c: value) {
            if (c == '"') quoted = !quoted;
            else if (c == ',' && !quoted) path.push_back(std::exchange(cur, {}));
            else if (c != ' ' || quoted) cur += c;
        }
        if (!cur.empty() || !path.empty()) path.push_back(cur);
        return set_setting(e, name, path);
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

class EngineSession final: public Session {
public:
    explicit EngineSession(Engine& e) noexcept: e_(e) {}
    Expected<std::string> show(std::string_view name) const override { return show_setting(e_, name); }
    Expected<void> set(std::string_view name, std::string_view value) override { return set_text(e_, name, value); }
    const Cursors* cursors() const override { return e_.cursors.get(); }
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
    const Stmt& s = *p.stmt;
    if (s.kind == SK::select) {
        Binder b(st, p.plan_pool, p.param_types);
        LOGOS_TRY(p.plan, b.bind_query(*s.query));
        p.names = p.plan->names;
        p.types = p.plan->types;
    }
    else if (s.kind == SK::declare_cursor) {
        // Its query, run when it runs; it returns no rows itself.
        Binder b(st, p.plan_pool, p.param_types);
        LOGOS_TRY(p.plan, b.bind_query(*s.query));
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
                if (!c && e->type.id == TypeId::unknown) {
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
    p.described = true;
    Ctx ctx{p.engine->st.get(), p.run_pool, p.params, {}, {}, {}};
    EngineSession session(*p.engine);
    ctx.session = &session;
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
        for (size_t u = 0; u < nk; u++) {
            if (t.uniques[u].name == oc.constraint) arbiter[u] = found = true;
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

Expected<void> run_insert(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    auto t = st.table(st.resolve(s.schema, s.name));
    if (!t) {
        return sql_error("42P01", std::format("relation \"{}\" does not exist", Storage::shown(s.schema, s.name)));
    }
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

    // Defaults of the columns not given.
    std::vector<BExprP> defaults(t->cols.size());
    for (size_t i = 0; i < t->cols.size(); i++) {
        if (std::find(target.begin(), target.end(), int(i)) != target.end()) continue;
        const auto& col = t->cols[i];
        if (col.default_) {
            LOGOS_TRY(auto e, b.bind_scalar(*col.default_));
            LOGOS_TRY(defaults[i], b.coerce_assign(e, col.type, col.name));
        }
    }
    if (p.describing) return {};
    LOGOS_TRY_VOID(settle_params(p));

    // The new rows, then the checks, then the writes.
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
        for (size_t i = 0; i < target.size(); i++) row[size_t(target[i])] = given[i];
        LOGOS_TRY_VOID(check_row(*t, row, checks, ctx));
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
            (void)ok;
        }
    }
    else {
        LOGOS_TRY(bool ok, run(*plan, ctx, make_row));
        (void)ok;
    }
    if (s.on_conflict) {
        return insert_on_conflict(p, ctx, b, *t, rows, ret, checks);
    }

    if (!t->uniques.empty()) {
        // A key with an index: the rows of the statement, then the index;
        // without one (C10): the table's keys by a scan.
        std::vector<RowSet> sets;
        for (const auto& u: t->uniques) sets.push_back(key_set(*t, u));
        bool scan_needed = false;
        for (const auto& u: t->uniques) scan_needed |= !u.ctr;
        if (scan_needed) {
            LOGOS_TRY_VOID(st.stream(*t, [&](int64_t, RowRef r) -> Expected<bool> {
                for (size_t u = 0; u < t->uniques.size(); u++) {
                    if (t->uniques[u].ctr) continue;
                    if (auto k = key_of(t->uniques[u], r)) {
                        LOGOS_TRY(bool fresh, sets[u].insert(*k));
                        (void)fresh;
                    }
                }
                return true;
            }));
        }
        for (size_t i = 0; i < rows.size(); i++) {
            rows.decode(i, row);
            for (size_t u = 0; u < t->uniques.size(); u++) {
                const auto& uk = t->uniques[u];
                if (auto k = key_of(uk, row)) {
                    LOGOS_TRY(bool fresh, sets[u].insert(*k));
                    if (!fresh) return duplicate(*t, uk, row);
                    if (uk.ctr) {
                        LOGOS_TRY(auto ids, st.lookup(uk.ctr, *k));
                        if (!ids.empty()) return duplicate(*t, uk, row);
                    }
                }
            }
        }
    }
    // Many rows: as batches (C15); a few: a row at a time (a batch's runs cost
    // a find each, docs/ctr-api-design.md 7.4).
    if (rows.size() >= 64) {
        LOGOS_TRY_VOID(st.append_rows(*t, rows.size(), [&](size_t i, Row& r) { rows.decode(i, r); }));
    }
    else {
        for (size_t i = 0; i < rows.size(); i++) {
            rows.decode(i, row);
            LOGOS_TRY(const int64_t id, st.insert(*t, row));
            (void)id;
        }
    }
    p.changes = int64_t(rows.size());
    if (ret.on) {
        for (size_t i = 0; i < rows.size(); i++) {
            rows.decode(i, row);
            LOGOS_TRY_VOID(ret.add(p, row, ctx));
        }
    }
    return {};
}

Expected<void> run_update_delete(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    auto t = st.table(st.resolve(s.schema, s.name));
    if (!t) {
        return sql_error("42P01", std::format("relation \"{}\" does not exist", Storage::shown(s.schema, s.name)));
    }
    Binder b(st, p.plan_pool, p.param_types);
    BExprP where;
    if (s.where) {
        LOGOS_TRY(where, b.bind_over_table(*s.where, *t, s.alias));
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
    else {
        LOGOS_TRY(table, st.read(*t));
    }
    const auto& [all, all_ids] = table;
    const auto types = types_of(*t);
    Rows olds(types), news(types), kept(types);
    std::vector<int64_t> ids;
    bool keep_needed = false;
    for (const auto& u: t->uniques) keep_needed |= !u.ctr;
    Row r(t->cols.size()), nr(t->cols.size());
    for (size_t i = 0; i < all.size(); i++) {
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
        for (size_t i = 0; i < ids.size(); i++) {
            olds.decode(i, r);
            LOGOS_TRY_VOID(st.remove(*t, ids[i], r));
            LOGOS_TRY_VOID(ret.add(p, r, ctx));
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
    // Rows whose RID changes (a clustered table's key) are removed first, then
    // inserted: one moving onto another's old key finds it gone (T-f).
    std::vector<uint8_t> moved(ids.size());
    for (size_t i = 0; i < ids.size(); i++) {
        olds.decode(i, r);
        news.decode(i, nr);
        if (st.moves(*t, r, nr)) {
            moved[i] = 1;
            LOGOS_TRY_VOID(st.remove(*t, ids[i], r));
        }
    }
    for (size_t i = 0; i < ids.size(); i++) {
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
        LOGOS_TRY_VOID(ret.add(p, nr, ctx));
    }
    p.changes = int64_t(ids.size());
    return {};
}

// An identifier as SQL text: quoted when it is not a plain lower-case name.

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
    LOGOS_TRY(t->schema, st.creation_schema(s.schema));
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
    LOGOS_TRY_VOID(st.create_table(t));
    auto tab = st.table(rel_key(t->schema, t->name));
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
    const std::string name = v ? v->name : t ? t->name : key;
    const std::string shown = st.resolve("", name) == key ? sql_ident(name) : sql_ident(st.schema_name(key_schema(key))) + "." + sql_ident(name);
    return std::string(v ? "view " : "table ") + shown;
}

// `dropped`: the relations dropped besides `keys` (CASCADE's), in the order
// they were made; with `all`, `keys`' tables and views too (DROP SCHEMA's).
Expected<void> drop_relations(Storage& st, const std::vector<std::string>& keys, bool cascade, const char* kind,
                              std::vector<std::string>* dropped = nullptr, bool all = false)
{
    std::vector<std::pair<std::string, uint64_t>> readers;
    for (const auto& key: keys) {
        if (st.index(key)) continue;
        std::vector<std::string> todo{key};
        while (!todo.empty()) {
            const std::string at = std::move(todo.back());
            todo.pop_back();
            LOGOS_TRY(auto deps, st.dependents(at));
            for (auto& d: deps) {
                if (std::find(keys.begin(), keys.end(), d.first) != keys.end()) continue;
                if (!cascade) {
                    const auto* v = st.view(key);
                    auto t = st.table(key);
                    return sql_error("2BP01", std::format("cannot drop {} {} because other objects depend on it", kind,
                                                          v ? v->name : t ? t->name : key));
                }
                if (std::find(readers.begin(), readers.end(), d) == readers.end()) {
                    todo.push_back(d.first);
                    readers.push_back(std::move(d));
                }
            }
        }
    }
    if (dropped) {
        std::vector<std::pair<uint64_t, std::string>> named;
        for (const auto& d: readers) named.emplace_back(d.second, described(st, d.first));
        if (all) {
            for (const auto& key: keys) {
                if (const auto* v = st.view(key)) named.emplace_back(v->oid, described(st, key));
                else if (auto t = st.table(key)) named.emplace_back(t->oid, described(st, key));
            }
        }
        std::ranges::sort(named);
        for (auto& [oid, d]: named) dropped->push_back(std::move(d));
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
        if (st.table(key)) {
            LOGOS_TRY_VOID(st.drop_table(key));
        }
        else if (st.index(key)) {
            LOGOS_TRY_VOID(st.drop_index(key));
        }
    }
    return {};
}

// PostgreSQL's command tag of a statement run (CommandComplete's; psql prints it).
std::string command_tag(const Stmt& s, int64_t changes, int64_t rows, bool was_aborted)
{
    auto kind_word = [&]() -> std::string {
        const std::string& k = s.object_kind;
        return k == "view" ? "VIEW" : k == "index" ? "INDEX" : "TABLE";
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
        case SK::begin: return "BEGIN";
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

Expected<void> run_ddl(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    switch (s.kind) {
        case SK::create_table: {
            if (s.references) return no_foreign_keys();
            LOGOS_TRY(uint64_t schema, st.creation_schema(s.schema));
            if (name_taken(st, schema, s.name)) {
                if (s.if_not_exists) {
                    notice(p, "42P07", std::format("relation \"{}\" already exists, skipping", s.name));
                    if (s.query) p.tag_override = "CREATE TABLE AS";   // PostgreSQL's tag of one skipped
                    return {};
                }
                return sql_error("42P07", std::format("relation \"{}\" already exists", s.name));
            }
            if (s.query) return create_table_as(p, ctx);
            LOGOS_TRY(auto t, table_of(s));
            t->schema = schema;
            // The CHECKs and DEFAULTs bind now, so a bad one fails the CREATE.
            TextPool pool;
            std::vector<SqlType> pts;
            Binder b(st, pool, pts);
            LOGOS_TRY(auto checks, b.bind_checks(*t));
            (void)checks;
            LOGOS_TRY_VOID(st.create_table(t));
            for (const auto& c: t->cols) {
                if (!c.default_) continue;
                LOGOS_TRY(auto e, b.bind_scalar(*c.default_));
                LOGOS_TRY(e, b.coerce_assign(e, c.type, c.name));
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
            auto nt = std::make_shared<Table>(*t);
            LOGOS_TRY_VOID(apply_alter(*nt, s));

            // The views that read the column (by its name in their SQL): a
            // dropped one's go with CASCADE; a renamed one's are refused (their
            // SQL would name it no more).
            if (s.alter_op != "add") {
                LOGOS_TRY(auto readers, st.dependents(key));
                std::vector<std::string> views;
                const std::regex word("(^|[^A-Za-z0-9_$])\"?" + s.column + "\"?($|[^A-Za-z0-9_$])", std::regex::icase);
                for (const auto& [vk, oid]: readers) {
                    const auto* v = st.view(vk);
                    if (v && std::regex_search(v->sql, word)) views.push_back(vk);
                }
                if (!views.empty()) {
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
                }
            }
            TextPool pool;
            std::vector<SqlType> pts;
            Binder b(st, pool, pts);
            LOGOS_TRY(auto checks, b.bind_checks(*nt));
            if (s.alter_op == "rename") {
                return st.redefine(key, nt);
            }
            LOGOS_TRY(auto all, st.read(*t));
            const auto& rows = all.first;
            if (s.alter_op == "add") {
                const auto& col = nt->cols.back();
                BExprP def;
                if (col.default_) {
                    LOGOS_TRY(auto e, b.bind_scalar(*col.default_));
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
                return st.rebuild(key, nt, out.size(), [&](size_t i, Row& row) { out.decode(i, row); });
            }
            // DROP: the rows without the column.
            const size_t gone = size_t(t->find(s.column));
            Row r(t->cols.size());
            return st.rebuild(key, nt, rows.size(), [&](size_t i, Row& row) {
                rows.decode(i, r);
                for (size_t c = 0, o = 0; c < r.size(); c++) {
                    if (c != gone) row[o++] = r[c];
                }
            });
        }
        case SK::truncate: {
            std::vector<std::shared_ptr<Table>> ts;
            for (size_t i = 0; i < s.names.size(); i++) {
                auto t = st.table(st.resolve(s.schemas[i], s.names[i]));
                if (!t) {
                    return sql_error("42P01", std::format("relation \"{}\" does not exist", Storage::shown(s.schemas[i], s.names[i])));
                }
                ts.push_back(t);
            }
            for (auto& t: ts) {
                LOGOS_TRY_VOID(st.truncate(*t));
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
                    return sql_error("42809", std::format("\"{}\" is not a{} {}", shown, s.kind == SK::drop_index ? "n" : "", kind));
                }
                if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
            }
            std::vector<std::string> dropped;
            LOGOS_TRY_VOID(drop_relations(st, keys, s.cascade, kind, &dropped));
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
            for (const auto& c: s.cols) {
                const int i = t->find(c);
                if (i < 0) return sql_error("42703", std::format("column \"{}\" does not exist", c));
                ix.cols.push_back(i);
            }
            LOGOS_TRY_VOID(keyable(*t, ix.cols));
            if (!s.object_kind.empty() && s.object_kind != "btree" && s.object_kind != "hash") {
                // The engine's indexes are ordered B+trees: hash's is one too.
                const auto& m = s.object_kind;
                if (m == "gin" || m == "gist" || m == "spgist" || m == "brin") {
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
                ix.sql = std::format("CREATE {}INDEX {} ON {}.{} (", ix.unique ? "UNIQUE " : "", sql_ident(ix.name),
                                     sql_ident(st.schema_name(t->schema)), sql_ident(t->name));
                for (size_t i = 0; i < s.cols.size(); i++) ix.sql += (i ? ", " : "") + s.cols[i];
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
            LOGOS_TRY(uint64_t schema, st.creation_schema(s.schema));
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

Expected<void> execute_statement(Prepared& p);

// The end of a transaction: its modes' settings dropped.
void end_transaction_modes(Engine& e)
{
    e.settings.erase("transaction_isolation");
    e.settings.erase("transaction_read_only");
    e.settings.erase("transaction_deferrable");
}

// A statement; an error in a transaction aborts it (Storage::abort).
Expected<void> execute(Prepared& p)
{
    auto& st = *p.engine->st;
    const SK kind = p.stmt->kind;
    p.tag.clear();
    if (st.aborted()) {
        if (kind == SK::commit) {
            // PostgreSQL's: COMMIT of an aborted transaction rolls back
            end_transaction_modes(*p.engine);
            LOGOS_TRY_VOID(st.rollback());
            if (p.engine->cursors) cursors_at_end(*p.engine->cursors, false);
            p.tag = "ROLLBACK";
            return {};
        }
        if (kind != SK::rollback && kind != SK::rollback_to) {
            return sql_error("25P02", "current transaction is aborted, commands ignored until end of transaction block");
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
    if (s.cursor.binary) return sql_error("0A000", "binary cursors are not supported (a protocol's binary results are its Bind's formats)");
    if (e.cursors && e.cursors->by_name.contains(s.name)) {
        return sql_error("42P03", std::format("cursor \"{}\" already exists", s.name));
    }
    if (!s.cursor.hold && !e.st->in_transaction()) {
        return sql_error("25P01", "DECLARE CURSOR can only be used in transaction blocks");
    }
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
        auto type = type_of_name(n.name, n.m1, n.m2);
        if (!type) return sql_error("42704", std::format("type \"{}\" does not exist", n.name));
        t->declared.push_back(*type);
    }
    LOGOS_TRY_VOID(bind(*t));
    if (!e.prepared) e.prepared = std::make_shared<NamedStatements>();
    e.prepared->by_name.emplace(s.name, NamedStatement{std::move(t), true});
    return {};
}

// EXECUTE: its arguments' values the statement's parameters, its run this
// statement's (rows, changes, tag, notices).
Expected<void> execute_named(Prepared& p)
{
    auto& st = *p.engine->st;
    LOGOS_TRY(auto target, find_prepared(*p.engine, p.stmt->name));
    if (p.exec_target != target || p.version != st.version()) {
        LOGOS_TRY_VOID(bind(p));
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
        for (const auto& a: p.exec_args) {
            LOGOS_TRY(Value v, eval(*a, RowRef{}, ctx));
            if (!v.null && has_bytes(v.type)) v.s = t.param_pool.keep(std::string(v.s));
            t.params.push_back(v);
        }
    }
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
bool writes(SK k)
{
    switch (k) {
        case SK::insert: case SK::update: case SK::delete_: case SK::create_table: case SK::drop_table:
        case SK::create_index: case SK::drop_index: case SK::create_view: case SK::drop_view: case SK::truncate:
        case SK::rename: case SK::alter_table: case SK::create_schema: case SK::drop_schema:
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
    const Stmt& s = *p.stmt;
    p.rows.clear();
    p.next = 0;
    p.changes = 0;
    p.run_pool.clear();
    p.notices.clear();
    p.tag_override.clear();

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
        case SK::checkpoint: return st.save();
        case SK::commit:
        case SK::rollback:
            if (!st.in_transaction()) {
                notice(p, "25P01", "there is no transaction in progress", {}, "WARNING");
                return {};
            }
            {
                end_transaction_modes(*p.engine);
                auto r = s.kind == SK::commit ? st.commit() : st.rollback();
                if (p.engine->cursors) cursors_at_end(*p.engine->cursors, r && s.kind == SK::commit);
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
        case SK::savepoint: return st.savepoint(s.name);
        case SK::rollback_to: return st.rollback_to(s.name);
        case SK::release: return st.release(s.name);
        case SK::set: return set_setting(*p.engine, s.name, s.values);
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
        case SK::show: {
            LOGOS_TRY_VOID(bind(p));   // the value now
            break;
        }
        default: break;
    }

    if (p.version != st.version()) {
        LOGOS_TRY_VOID(bind(p));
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

    LOGOS_TRY_VOID(st.begin_statement());
    Ctx ctx{&st, p.run_pool, p.params, {}, {}, {}};
    EngineSession session(*p.engine);
    ctx.session = &session;
    Expected<void> r = [&]() -> Expected<void> {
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
            default: return run_ddl(p, ctx);
        }
    }();
    const bool wrote = s.kind != SK::select && s.kind != SK::explain && s.kind != SK::show && s.kind != SK::declare_cursor &&
                       s.kind != SK::fetch && s.kind != SK::maintenance;
    auto e = st.end_statement(bool(r), wrote);
    LOGOS_TRY_VOID(std::move(r));
    return e;
}

}

// ---- the API

Expected<Database> Database::open()
{
    auto e = std::make_shared<Engine>();
    LOGOS_TRY(e->st, Storage::create());
    return Database(std::move(e));
}

Expected<Database> Database::open(std::string_view path)
{
    auto e = std::make_shared<Engine>();
    LOGOS_TRY(e->st, Storage::open(std::string(path)));
    return Database(std::move(e));
}

Expected<void> Database::checkpoint()
{
    return e_->st->save();
}

bool Database::in_transaction() const
{
    return e_->st->in_transaction();
}

char Database::transaction_status() const
{
    if (!e_->st->in_transaction()) return 'I';
    return e_->st->aborted() ? 'E' : 'T';
}

Database::Settings Database::settings() const
{
    return Settings{e_->st->search_path(), e_->settings, e_->cursors, e_->prepared};
}

void Database::set_settings(Settings s)
{
    if (s.search_path != e_->st->search_path()) e_->st->set_search_path(std::move(s.search_path));
    e_->settings = std::move(s.values);
    e_->cursors = std::move(s.cursors);
    e_->prepared = std::move(s.prepared);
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
    return Statement(it->second.p);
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
    return set_text(*e_, name, value);
}


Expected<std::string> Database::show(std::string_view name) const
{
    return show_setting(*e_, name);
}

std::vector<std::pair<std::string, std::string>> Database::reported() const
{
    std::vector<std::pair<std::string, std::string>> r;
    for (const auto& p: params()) {
        if (!p.reported) continue;
        auto v = show_setting(*e_, p.name);
        r.emplace_back(std::string(p.name), v ? *v : std::string(p.value));
    }
    auto sp = show_setting(*e_, "search_path");
    r.emplace_back("search_path", *sp);
    return r;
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
    auto r = [&]() -> Expected<Statement> {
        LOGOS_TRY(auto stmts, parse_sql(sql));
        if (stmts.size() != 1) {
            return sql_error("42601", stmts.empty() ? "an empty statement" : "cannot prepare more than one statement");
        }
        auto p = std::make_shared<Prepared>();
        p->engine = e_;
        p->stmt = stmts[0];
        p->text = std::string(sql);
        p->declared.assign(declared.begin(), declared.end());
        LOGOS_TRY_VOID(bind(*p));
        return Statement(std::move(p));
    }();
    // PostgreSQL's: an error in a transaction, a statement's parse or bind's
    // too, aborts it.
    if (!r && e_->st->in_transaction()) e_->st->abort();
    return r;
}

Expected<void> Database::exec(std::string_view sql)
{
    LOGOS_TRY(auto stmts, parse_sql(sql));
    for (auto& s: stmts) {
        auto p = std::make_shared<Prepared>();
        p->engine = e_;
        p->stmt = s;
        p->text = s->text;
        if (auto b = bind(*p); !b) {
            // As prepare(): an error in a transaction aborts it.
            if (e_->st->in_transaction()) e_->st->abort();
            return b;
        }
        Statement st(std::move(p));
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
    auto& p = *p_;
    if (!p.executed) {
        p.executed = true;
        LOGOS_TRY_VOID(execute(p));
    }
    if (p.next < p.rows.size()) {
        p.current.resize(p.rows.arity());
        p.rows.decode(p.next++, p.current);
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
const std::string& Statement::text() const { return p_->text; }

}
