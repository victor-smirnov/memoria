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

// PL/pgSQL's interpreter (docs/sql-functions-design.md, 4; F2), pl_exec.c's
// semantics: variables in slots (the arguments first), each SQL part a nested
// statement of the session (`Session::nested_prepare`, `nested_run`) with the
// variables visible where it is as its parameters, prepared at its first run
// and again when a variable's type changed (a record's shape) or the catalog
// did.

#include "plpgsql.hpp"
#include "engine.hpp"

#include <memoria/sql/array.hpp>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/record.hpp>
#include <memoria/sql/text_pool.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <unordered_map>

namespace memoria::sql {

namespace {

using namespace plpgsql;

struct CondName {
    const char* name;
    const char* state;
};
constexpr CondName Conditions[] = {
#include "pg_errcodes.inc"
};

std::optional<std::string> condition_state(std::string_view name)
{
    for (const auto& c: Conditions) {
        if (name == c.name) return std::string(c.state);
    }
    return std::nullopt;
}

}   // namespace

bool plpgsql_condition_known(std::string_view name)
{
    return name == "others" || name.starts_with("SQLSTATE ") || condition_state(name).has_value();
}

namespace {

// An anonymous record's shape from its value: fields f1, f2, ... of its values' types.
int shape_of_value(const Value& v)
{
    std::vector<RecordField> fs;
    const auto vals = record_fields(v.s);
    for (size_t c = 0; c < vals.size(); c++) {
        fs.push_back(RecordField{std::format("f{}", c + 1), SqlType{vals[c].null && vals[c].type == TypeId{} ? TypeId::text : vals[c].type}});
    }
    return record_shape(fs);
}

struct Var {
    std::string name;
    std::string qual;              // its block's label; an argument's: the function's name
    SqlType type;
    bool record{};                 // record, %ROWTYPE, a table's type
    bool fixed{};                  // its shape fixed (%ROWTYPE, a table's type)
    bool constant{};
    bool not_null{};
    Value v;
    std::unique_ptr<TextPool> pool;   // made for a value with bytes
    const Decl* cursor{};             // F6: a bound cursor's declaration
    BExprP dcheck;                    // G3b: a domain's constraints over a row of the value (null: none)
    std::shared_ptr<TextPool> dcheck_pool;   // its constants' texts

    // The value kept: its bytes in the variable's pool (none needed for an integer's).
    void keep(const Value& v)
    {
        if (v.null || v.s.empty()) {
            this->v = v;
            return;
        }
        auto fresh = std::make_unique<TextPool>();
        this->v = own(v, *fresh);
        pool = std::move(fresh);
    }
};


// A nested statement of one SQL part, its parameters' types when prepared.
struct Compiled {
    std::shared_ptr<NestedStmt> stmt;
    std::vector<SqlType> types;
    // The variables visible where the part is (lexical: the same at each run),
    // built again when a type changed.
    ParamScope scope;
    bool scoped{};
    uint64_t version{};
};

// The function's compiled parts, the session's (Session::pl_caches), one call
// at a time (a recursive call makes its own).
struct Cache {
    std::unordered_map<const void*, Compiled> parts;
    bool busy{};
    // The body compiled: the key is its address, which a body made after
    // this one's end can have again (CREATE OR REPLACE: the old parts were
    // run for the new code); expired or another: the parts dropped.
    std::weak_ptr<const plpgsql::Function> body;
};

enum class Flow : uint8_t { normal, exit, continue_, return_ };

struct Exec {
    Session& session;
    Ctx& ctx;
    Storage& st;
    const sql::Function* fn{};             // none: a DO block
    const plpgsql::Function& code;
    mutable std::string sig_;              // "f(integer)": CONTEXT's, made at its first use
    const std::string& sig() const;
    Cache& cache;

    const Stmt* cur{};                     // the statement running (its callees' pg_context)
    std::vector<Var> vars;                 // the visible ones, inner blocks' last
    std::vector<std::string> labels;       // the blocks' and loops' labels, inner last
    Flow flow{Flow::normal};
    std::string flow_label;                // EXIT's or CONTINUE's
    // The result: a value, or rows (SETOF).
    Value result;
    bool returned{};
    std::vector<std::vector<Value>> rows;
    uint64_t row_count{};                  // GET DIAGNOSTICS ROW_COUNT
    int dml_loops{};                       // F6: FOR loops over an INSERT's, UPDATE's, DELETE's rows running
    int found_slot{-1};
    bool sealed{};
    uint64_t gen{};                        // the variables' layout's changes (a declaration, a block's end)
    std::vector<SqlType> ts_buf;
    std::vector<Value> ps_buf;
    SqlType last_type;                     // value_of's last value's type (a record's shape)
    char conflict{'e'};                    // #variable_conflict or plpgsql.variable_conflict
    bool strict_params{};                  // #print_strict_params or plpgsql.print_strict_params
    int extra_warnings{}, extra_errors{};  // plpgsql.extra_*: 2 too_many_rows, 4 strict_multi_assignment
    const TriggerCall* trig{};             // F5: a trigger's call

    static int checks(std::string_view v)
    {
        int r = 0;
        std::string w;
        auto flush = [&] {
            if (w == "all") r |= 7;
            else if (w == "shadowed_variables") r |= 1;
            else if (w == "too_many_rows") r |= 2;
            else if (w == "strict_multi_assignment") r |= 4;
            w.clear();
        };
        for (char c: v) {
            if (c == ',') flush();
            else if (!std::isspace(uint8_t(c))) w += char(std::tolower(uint8_t(c)));
        }
        flush();
        return r;
    }

    // An extra check's failure: an error under extra_errors, else a warning.
    Expected<void> extra(int check, std::string_view state, std::string msg, std::string detail_fmt, std::string hint)
    {
        const bool err = extra_errors & check;
        if (!err && !(extra_warnings & check)) return {};
        std::string detail = detail_fmt;
        if (auto at = detail.find("{}"); at != std::string::npos) detail.replace(at, 2, err ? "extra_errors" : "extra_warnings");
        if (err) return sql_error_detail_hint(state, std::move(msg), detail, hint);
        if (ctx.notices) {
            Notice n{"WARNING", std::string(state), std::move(msg), detail};
            n.hint = std::move(hint);
            ctx.notices->push_back(std::move(n));
        }
        return {};
    }

    Expected<void> multi_check(size_t source, size_t target)
    {
        if (source == target) return {};
        return extra(4, "42804", "number of source and target fields in assignment does not match",
                     "strict_multi_assignment check of {} is active.", "Make sure the query returns the exact list of columns.");
    }

    bool check_asserts{true};

    void read_options()
    {
        const auto o = session.pl_settings();
        extra_warnings = o.extra_warnings == "none" ? 0 : checks(o.extra_warnings);
        extra_errors = o.extra_errors == "none" ? 0 : checks(o.extra_errors);
        const std::string_view vc = code.variable_conflict.empty() ? o.variable_conflict : std::string_view(code.variable_conflict);
        conflict = vc == "use_variable" ? 'v' : vc == "use_column" ? 'c' : 'e';
        strict_params = code.print_strict_params ? *code.print_strict_params : o.print_strict_params;
        check_asserts = o.check_asserts;
    }

    // print_strict_params' DETAIL: the variables the statement names, their values.
    std::string params_detail(std::string_view sql, std::span<const Value> using_ = {}) const
    {
        auto lit = [](const Value& v) {
            if (v.null) return std::string("NULL");
            auto t = is_string(v.type) ? std::optional<std::string>(std::string(v.s)) : format(v);
            std::string r = "'";
            for (char c: t ? *t : std::string()) {
                if (c == '\'') r += c;
                r += c;
            }
            return r + "'";
        };
        std::string out;
        if (!using_.empty()) {
            for (size_t i = 0; i < using_.size(); i++) out += std::format("{}${} = {}", i ? ", " : "", i + 1, lit(using_[i]));
            return "parameters: " + out;
        }
        std::vector<bool> used(vars.size());
        for (size_t i = 0; i < sql.size();) {
            const char c = sql[i];
            if (c == '\'') {
                i = sql.find('\'', i + 1);
                if (i == std::string_view::npos) break;
                i++;
                continue;
            }
            if (std::isalpha(uint8_t(c)) || c == '_') {
                size_t j = i;
                while (j < sql.size() && (std::isalnum(uint8_t(sql[j])) || sql[j] == '_')) j++;
                std::string w(sql.substr(i, j - i));
                for (auto& ch: w) ch = char(std::tolower(uint8_t(ch)));
                if (int k = find("", w); k >= 0) used[size_t(k)] = true;
                i = j;
                continue;
            }
            i++;
        }
        for (size_t k = 0; k < vars.size(); k++) {
            if (!used[k]) continue;
            out += std::format("{}{} = {}", out.empty() ? "" : ", ", vars[k].name, lit(vars[k].v));
        }
        return out.empty() ? std::string() : "parameters: " + out;
    }                         // the error's CONTEXT complete (a compilation's)

    // ---- errors

    // GET DIAGNOSTICS pg_context: this call's line and its callers' (each at
    // the statement it runs), the innermost first.
    std::string pg_context(const Stmt& s) const
    {
        std::string out = std::format("PL/pgSQL function {} line {} at GET DIAGNOSTICS", sig(), s.line);
        if (auto* fr = session.pl_frames()) {
            for (size_t i = fr->size(); i-- > 0;) {
                const auto* x = static_cast<const Exec*>((*fr)[i]);
                if (x == this || !x->cur) continue;
                out += std::format("\nPL/pgSQL function {} line {} at {}", x->sig(), x->cur->line, kind_name(*x->cur));
            }
        }
        return out;
    }

    Error at(Error&& e, const Stmt& s) const
    {
        return with_context(std::move(e), std::format("PL/pgSQL function {} line {} at {}", sig(), s.line, kind_name(s)));
    }

    // ---- variables

    int find(std::string_view qual, std::string_view name) const
    {
        for (size_t i = vars.size(); i-- > 0;) {
            if (vars[i].name == name && (qual.empty() || vars[i].qual == qual)) return int(i);
        }
        return -1;
    }

    Expected<int> target(const Name& n, uint32_t pos)
    {
        (void)pos;
        int k = -1;
        if (n.size() == 1) {
            if (n[0].starts_with('$')) {
                const size_t idx = size_t(std::atoi(n[0].c_str() + 1));
                if (idx >= 1 && idx <= vars.size()) k = int(idx - 1);
            }
            else {
                k = find("", n[0]);
            }
        }
        else if (n.size() == 2) {
            k = find(n[0], n[1]);
        }
        if (k < 0) {
            std::string shown;
            for (const auto& p: n) shown += (shown.empty() ? "" : ".") + p;
            return sql_error("42601", std::format("\"{}\" is not a known variable", shown));
        }
        return k;
    }

    // The value into the variable: its type's (an assignment's cast), kept in its pool.
    Expected<void> assign(Var& x, const Value& v, const SqlType* shape = nullptr)
    {
        if (x.constant) return sql_error("22005", std::format("variable \"{}\" is declared CONSTANT", x.name));
        if (x.dcheck) {
            // G3b: a domain's: its constraints over the value of its base type.
            TextPool tmp;
            Value c = v;
            if (!v.null && (v.type != x.type.id || x.type.id == TypeId::array)) {
                LOGOS_TRY(c, cast(v, x.type, tmp, true));
            }
            const Value one[1] = {c};
            LOGOS_TRY(auto ok, eval(*x.dcheck, RowRef(one), ctx));
            (void)ok;
        }
        // A value of its type with no bytes (an integer, a boolean, ...): kept as it is.
        if (!v.null && v.s.empty() && v.type == x.type.id && !x.record && x.type.id != TypeId::array && !is_string(v.type)) {
            x.v = v;
            return {};
        }
        auto fresh = std::make_unique<TextPool>();
        Value nv;
        if (v.null) {
            if (x.not_null) {
                return sql_error("22004", std::format("null value cannot be assigned to variable \"{}\" declared NOT NULL", x.name));
            }
            nv = Value::null_of(x.type.id);
        }
        else if (x.record && !x.fixed) {
            if (v.type != TypeId::record) {
                return sql_error("42804", std::format("cannot assign non-composite value to a record variable"));
            }
            nv = own(v, *fresh);
            // Its shape: the value's type's (an expression's), else its fields' (f1, f2, ...).
            if (shape && shape->id == TypeId::record && shape->mod >= 0) {
                x.type.mod = shape->mod;
            }
            else {
                x.type.mod = shape_of_value(nv);
            }
        }
        else if (v.type == x.type.id && x.type.id != TypeId::array) {
            nv = own(v, *fresh);
        }
        else {
            LOGOS_TRY(auto c, cast(v, x.type, *fresh, true));
            nv = own(c, *fresh);
        }
        x.v = nv;
        x.pool = std::move(fresh);
        return {};
    }

    // A record variable's value and shape from a row of a result.
    Expected<void> assign_row(Var& x, const NestedRows& rows, size_t i, std::span<const std::string> names, std::span<const SqlType> types)
    {
        if (x.fixed) {
            // A row type's: the columns by position, cast to its fields.
            const auto fields = record_shape_fields(x.type.mod);
            std::vector<Value> vals;
            TextPool tmp;
            for (size_t c = 0; c < fields.size(); c++) {
                Value v = c < rows.arity() ? rows.cell(i, c) : Value::null_of(fields[c].type.id);
                if (!v.null && (v.type != fields[c].type.id || v.type == TypeId::array)) {
                    LOGOS_TRY(v, cast(v, fields[c].type, tmp, true));
                }
                vals.push_back(v);
            }
            return assign(x, Value::of_text(TypeId::record, tmp.keep(make_record(vals))));
        }
        std::vector<RecordField> fs;
        std::vector<Value> vals;
        for (size_t c = 0; c < rows.arity(); c++) {
            fs.push_back(RecordField{c < names.size() ? names[c] : std::format("f{}", c + 1), c < types.size() ? types[c] : SqlType{}});
            vals.push_back(rows.cell(i, c));
        }
        SqlType shape{TypeId::record};
        shape.mod = record_shape(fs);
        x.type = shape;
        TextPool tmp;
        return assign(x, Value::of_text(TypeId::record, tmp.keep(make_record(vals))), &shape);
    }

    // ---- nested statements

    std::vector<SqlType> types() const
    {
        std::vector<SqlType> r;
        r.reserve(vars.size());
        for (const auto& x: vars) r.push_back(x.type);
        return r;
    }

    ParamScope scope() const
    {
        ParamScope s;
        s.qual = fn ? fn->name : std::string();
        // $n: the arguments' slots.
        const size_t nargs = fn ? std::count_if(fn->args.begin(), fn->args.end(), [](const auto&) { return true; }) : 0;
        for (size_t i = 0; i < nargs && i < vars.size(); i++) s.names.emplace_back(std::string(), vars[i].type);
        for (size_t i = vars.size(); i-- > 0;) {
            s.vars.push_back(ParamScope::Var{vars[i].qual, vars[i].name, int(i), vars[i].type});
        }
        s.conflict = conflict;
        return s;
    }

    // The part's statement run with the variables; its result. `sql`: the text
    // run (an expression's "SELECT " + its text).
    Expected<NestedResult> run(const void* key, const std::string& sql, size_t max_rows, bool dynamic = false,
                               std::span<const Value> using_ = {})
    {
        auto& c = cache.parts[key];
        ts_buf.clear();
        ps_buf.clear();
        if (dynamic) {
            for (const auto& v: using_) ts_buf.push_back(SqlType{v.type});
            ps_buf.assign(using_.begin(), using_.end());
        }
        else {
            for (const auto& x: vars) {
                ts_buf.push_back(x.type);
                ps_buf.push_back(x.v);
            }
        }
        if (!dynamic && (!c.scoped || c.types != ts_buf)) {
            c.scope = scope();
            c.scoped = true;
        }
        if (!c.stmt || c.types != ts_buf || dynamic) {
            LOGOS_TRY(c.stmt, session.nested_prepare(sql));
            c.types = ts_buf;
        }
        const ParamScope* sc = dynamic ? nullptr : &c.scope;
        return session.nested_run(*c.stmt, sc, ts_buf, ps_buf, ctx, max_rows);
    }

    // An expression's one value (NULL for no row); `what` names it in errors.
    Expected<Value> value(const Text& t) { return value_of(&t, t.sql); }

    // A statement's run (SPI's): its errors placed in its text, or with its
    // "SQL statement" CONTEXT line.
    Expected<NestedResult> run_stmt(const void* key, const std::string& sql, size_t max_rows, bool dynamic = false,
                                    std::span<const Value> using_ = {})
    {
        // pl_exec.c's: EXECUTE's transaction commands (a statement's own: its txn_command).
        if (dynamic) {
            if (const auto w = query_word(sql); w == "BEGIN" || w == "START" || w == "COMMIT" || w == "ROLLBACK" || w == "END" || w == "ABORT"
                                                || w == "SAVEPOINT" || w == "RELEASE") {
                return sql_error("0A000", "EXECUTE of transaction commands is not implemented");
            }
        }
        // EXECUTE's statement is atomic (PostgreSQL's SPI_execute_extended).
        const bool na = dynamic ? session.set_nonatomic(false) : false;
        auto r = run(key, sql, max_rows, dynamic, using_);
        if (dynamic) session.set_nonatomic(na);
        if (r) return r;
        Error e = std::move(r.error());
        if (sql_position(e) > 0) return Unexpected(with_query(std::move(e), sql));
        return Unexpected(with_context(std::move(e), std::format("SQL statement \"{}\"", sql)));
    }

    // An expression's rows ("SELECT " + it), its errors as value_of's.
    Expected<NestedResult> run_expr(const Text& t, size_t max_rows)
    {
        auto r = run(&t, "SELECT " + t.sql, max_rows);
        if (r) return r;
        return Unexpected(expr_error(std::move(r.error()), &t, t.sql, nullptr));
    }

    // `key`: the part's in the code (the cache's key), stable across calls.
    // Whether the text names a variable ($n or a visible one's name): PostgreSQL
    // folds an expression of none when it plans it (its errors then the plan's).
    bool names_vars(std::string_view sql) const
    {
        for (size_t i = 0; i < sql.size();) {
            const char c = sql[i];
            if (c == '$' && i + 1 < sql.size() && std::isdigit(uint8_t(sql[i + 1]))) return true;
            if (c == '\'') {
                i = sql.find('\'', i + 1);
                if (i == std::string_view::npos) return false;
                i++;
                continue;
            }
            if (std::isalpha(uint8_t(c)) || c == '_') {
                size_t j = i;
                while (j < sql.size() && (std::isalnum(uint8_t(sql[j])) || sql[j] == '_')) j++;
                std::string w(sql.substr(i, j - i));
                for (auto& ch: w) ch = char(std::tolower(uint8_t(ch)));
                if (find("", w) >= 0) return true;
                i = j;
                continue;
            }
            i++;
        }
        return false;
    }

    // An expression's error with PostgreSQL's CONTEXT line (_SPI_error_callback):
    // its plan's errors, and every one of an expression PL/pgSQL does not run
    // itself (a query in it); `assign` an assignment's text.
    Error expr_error(Error&& e, const void* key, const std::string& sql, const std::string* assign)
    {
        std::string low = sql;
        for (auto& ch: low) ch = char(std::tolower(uint8_t(ch)));
        const bool simple = low.find("select") == std::string::npos && low.find("from") == std::string::npos;
        auto it = cache.parts.find(key);
        const bool planned = it == cache.parts.end() || !it->second.stmt || it->second.stmt->bind_failed;
        if (sql_position(e) <= 0 && !planned && simple && names_vars(sql)) return std::move(e);
        // Placed in its text: PostgreSQL's internal query (its text as written).
        if (sql_position(e) > 0) {
            // An assignment's text is "x := expr": its expression at its end.
            if (assign && assign->ends_with(sql)) return with_query(std::move(e), *assign, 7 - int(assign->size() - sql.size()));
            return with_query(std::move(e), sql, 7);
        }
        if (assign) return with_context(std::move(e), std::format("PL/pgSQL assignment \"{}\"", *assign));
        return with_context(std::move(e), std::format("PL/pgSQL expression \"{}\"", sql));
    }

    Expected<Value> value_of(const void* key, const std::string& sql, const std::string* assign = nullptr)
    {
        auto rr = run(key, "SELECT " + sql, 2);
        if (!rr) return Unexpected(expr_error(std::move(rr.error()), key, sql, assign));
        auto& r = *rr;
        if (r.rows->arity() != 1) {
            const size_t n = r.rows->arity();
            if (assign) {
                return Unexpected(with_context(sql_error("42601", std::format("assignment source returned {} column{}", n, n == 1 ? "" : "s")).error(),
                                               std::format("PL/pgSQL assignment \"{}\"", *assign)));
            }
            return Unexpected(with_context(sql_error("42601", std::format("query returned {} column{}", n, n == 1 ? "" : "s")).error(),
                                           std::format("query: {}", sql)));
        }
        if (r.rows->size() > 1) {
            return Unexpected(with_context(sql_error("21000", "query returned more than one row").error(), std::format("query: {}", sql)));
        }
        last_type = r.types.empty() ? SqlType{} : r.types[0];
        if (r.rows->empty()) return Value::null_of(r.types.empty() ? TypeId::text : r.types[0].id);
        return r.rows->cell(0, 0);
    }

    Expected<std::optional<bool>> condition(const Text& t) { return condition_of(&t, t.sql); }

    Expected<std::optional<bool>> condition_of(const void* key, const std::string& sql)
    {
        LOGOS_TRY(auto v, value_of(key, sql));
        if (v.null) return std::optional<bool>{};
        if (v.type != TypeId::boolean) {
            TextPool tmp;
            LOGOS_TRY(v, cast(v, SqlType{TypeId::boolean}, tmp, true));
        }
        return std::optional<bool>{v.b};
    }

    Expected<int64_t> int_value(const Text& t, const char* what)
    {
        LOGOS_TRY(auto v, value(t));
        if (v.null) return sql_error("22004", std::format("{} bound of FOR loop cannot be null", what));
        TextPool tmp;
        LOGOS_TRY(auto c, cast(v, SqlType{TypeId::int4}, tmp, true));
        return c.i;
    }

    void set_found(bool f)
    {
        if (found_slot >= 0) vars[size_t(found_slot)].v = Value::of_bool(f);
    }

    // F6: a cursor statement's variable's portal name (22004 for a null one).
    Expected<std::string> cursor_name(const Stmt& s)
    {
        LOGOS_TRY(int k, target(Name{s.cursor}, s.cursor_pos));
        const Var& x = vars[size_t(k)];
        if (x.type.id != TypeId::text && x.type.id != TypeId::varchar && x.type.id != TypeId::name) {
            return sql_error("42804", std::format("variable \"{}\" must be of type cursor or refcursor", s.cursor));
        }
        if (x.v.null) return sql_error("22004", std::format("cursor variable \"{}\" is null", s.cursor));
        return std::string(x.v.s);
    }

    // OPEN (and a FOR over a cursor): the query's rows a cursor of the session's
    // named by the variable (an unnamed one's name given to it); the name.
    Expected<std::string> open_cursor(const Stmt& s)
    {
        LOGOS_TRY(int k, target(Name{s.cursor}, s.cursor_pos));
        if (vars[size_t(k)].type.id != TypeId::text) {
            return sql_error("42804", std::format("variable \"{}\" must be of type cursor or refcursor", s.cursor));
        }
        const Decl* bound = vars[size_t(k)].cursor;
        const bool given = !s.query.empty() || s.dynamic;
        if (bound && given) return sql_error_at("42601", "syntax error at or near \"FOR\"", s.pos);
        if (!bound && !given) {
            return sql_error_at("42601", std::format("cursor \"{}\" has no arguments", s.cursor), s.cursor_pos);
        }
        // The name: the variable's, or a new one (PostgreSQL checks it first).
        std::string name = vars[size_t(k)].v.null ? std::string() : std::string(vars[size_t(k)].v.s);
        int scroll = s.scroll;
        NestedResult r;
        std::string text;
        if (s.dynamic) {
            LOGOS_TRY(auto q, value(s.expr));
            if (q.null) return sql_error("22004", "query string argument of EXECUTE is null");
            std::vector<Value> us;
            for (const auto& u: s.using_) {
                LOGOS_TRY(auto v, value(u));
                us.push_back(own(v, ctx.pool));
            }
            text = *format(q);
            LOGOS_TRY(r, run_stmt(&s, text, 0, true, us));
        }
        else if (!bound) {
            text = s.query.sql;
            LOGOS_TRY(r, run_stmt(&s.query, text, 0));
        }
        else {
            // The arguments as variables of the query's scope (pl_exec.c's
            // exec_stmt_open: its own ones, by position or by name).
            const auto& args = bound->cursor_args;
            if (args.empty() && !s.cursor_args.empty()) {
                return sql_error_at("42601", std::format("cursor \"{}\" has no arguments", s.cursor), s.cursor_pos);
            }
            if (!args.empty() && s.cursor_args.empty()) {
                return sql_error_at("42601", std::format("cursor \"{}\" has arguments", s.cursor), s.cursor_pos);
            }
            std::vector<const Text*> at(args.size(), nullptr);
            for (size_t i = 0; i < s.cursor_args.size(); i++) {
                if (s.cursor_arg_names[i].empty()) {
                    if (i >= args.size() || at[i]) {
                        return sql_error_at("42601", std::format("too many arguments for cursor \"{}\"", s.cursor), s.cursor_pos);
                    }
                    at[i] = &s.cursor_args[i];
                    continue;
                }
                size_t j = 0;
                while (j < args.size() && args[j].first != s.cursor_arg_names[i]) j++;
                if (j == args.size()) {
                    return sql_error_at("42601", std::format("cursor \"{}\" has no argument named \"{}\"", s.cursor, s.cursor_arg_names[i]),
                                        s.cursor_pos);
                }
                if (at[j]) {
                    return sql_error_at("42601", std::format("value for parameter \"{}\" of cursor \"{}\" specified more than once",
                                                             args[j].first, s.cursor), s.cursor_pos);
                }
                at[j] = &s.cursor_args[i];
            }
            for (size_t j = 0; j < args.size(); j++) {
                if (!at[j]) return sql_error_at("42601", std::format("not enough arguments for cursor \"{}\"", s.cursor), s.cursor_pos);
            }
            // The arguments one expression in the parameters' order (pl_gram.y's
            // "a AS p1, b AS p2": its text the errors' context).
            std::string list;
            for (size_t j = 0; j < args.size(); j++) {
                if (j) list += ", ";
                list += at[j]->sql + " AS " + args[j].first;
            }
            std::vector<Value> vals;
            TextPool tmp;
            if (!args.empty()) {
                auto ar = run(&s.cursor_args, "SELECT " + list, 1);
                if (!ar) return Unexpected(expr_error(std::move(ar.error()), &s.cursor_args, list, nullptr));
                for (size_t j = 0; j < args.size(); j++) {
                    vals.push_back(ar->rows.empty() ? Value{} : own(ar->rows.cell(0, j), tmp));
                }
            }
            const size_t mark = vars.size();
            struct Pop {
                Exec& e;
                size_t mark;
                ~Pop() { e.vars.resize(mark); e.gen++; }
            } pop{*this, mark};
            for (size_t j = 0; j < args.size(); j++) {
                Var a;
                a.name = args[j].first;
                a.qual = s.cursor;
                Decl d;
                d.type = args[j].second;
                LOGOS_TRY(a.type, decl_type(d, a.record, a.fixed));
                a.v = Value::null_of(a.type.id);
                vars.push_back(std::move(a));
                gen++;
                LOGOS_TRY_VOID(assign(vars.back(), vals[j]));
            }
            if (!scroll) scroll = bound->cursor_scroll;
            text = bound->cursor_query.sql;
            LOGOS_TRY(r, run_stmt(&bound->cursor_query, text, 0));
        }
        if (!r.query || r.dml) {
            // SPI_cursor_open's: a statement that returns no rows of its own.
            return sql_error("42P11", std::format("cannot open {} query as cursor", query_word(text)));
        }
        if (name.empty()) name = session.cursor_unnamed();
        LOGOS_TRY_VOID(session.cursor_open(name, r, scroll, text));
        if (vars[size_t(k)].v.null) {
            LOGOS_TRY_VOID(assign(vars[size_t(k)], Value::of_text(TypeId::text, name)));
        }
        return name;
    }

    static std::string query_word(std::string_view sql)
    {
        size_t i = 0;
        while (i < sql.size() && std::isspace(uint8_t(sql[i]))) i++;
        size_t j = i;
        while (j < sql.size() && std::isalpha(uint8_t(sql[j]))) j++;
        std::string w(sql.substr(i, j - i));
        for (auto& c: w) c = char(std::toupper(uint8_t(c)));
        return w;
    }

    bool is_field(const Name& n) const
    {
        if (n.size() != 2 || find(n[0], n[1]) >= 0) return false;
        const int r = find("", n[0]);
        return r >= 0 && vars[size_t(r)].record;
    }

    // INTO's targets from a row (none: NULLs).
    Expected<void> into(const std::vector<Name>& targets, const NestedResult& r, bool have_row, uint32_t pos)
    {
        if (targets.size() == 1 && !is_field(targets[0])) {
            LOGOS_TRY(int k, target(targets[0], pos));
            Var& x = vars[size_t(k)];
            if (x.record) {
                if (!have_row) {
                    if (x.fixed) {
                        std::vector<Value> nulls;
                        for (const auto& f: record_shape_fields(x.type.mod)) nulls.push_back(Value::null_of(f.type.id));
                        TextPool tmp;
                        return assign(x, Value::of_text(TypeId::record, tmp.keep(make_record(nulls))));
                    }
                    if (r.types.size() == 1 && r.types[0].id == TypeId::record) return assign(x, Value::null_of(TypeId::record));
                    std::vector<RecordField> fs;
                    for (size_t c = 0; c < r.types.size(); c++) fs.push_back(RecordField{r.names[c], r.types[c]});
                    x.type = SqlType{TypeId::record};
                    x.type.mod = record_shape(fs);
                    x.v = Value::null_of(TypeId::record);
                    return {};
                }
                // One column of a record: the record itself.
                if (r.rows->arity() == 1 && r.types[0].id == TypeId::record) {
                    if (!x.fixed) x.type = r.types[0];
                    return assign(x, r.rows->cell(0, 0), &r.types[0]);
                }
                if (x.fixed) {
                    LOGOS_TRY_VOID(multi_check(r.rows->arity(), record_shape_fields(x.type.mod).size()));
                }
                return assign_row(x, r.rows, 0, r.names, r.types);
            }
        }
        LOGOS_TRY_VOID(multi_check(r.rows->arity(), targets.size()));
        for (size_t i = 0; i < targets.size(); i++) {
            if (is_field(targets[i])) {
                // F5: a record's field (INTO NEW.x).
                const Value v = have_row && i < r.rows->arity() ? r.rows->cell(0, i) : Value::null_of(TypeId::text);
                LOGOS_TRY(bool done, assign_field(targets[i], v));
                (void)done;
                continue;
            }
            LOGOS_TRY(int k, target(targets[i], pos));
            Var& x = vars[size_t(k)];
            const Value v = have_row && i < r.rows->arity() ? r.rows->cell(0, i) : Value::null_of(x.type.id);
            LOGOS_TRY_VOID(assign(x, v));
        }
        return {};
    }

    // n = a.b, a a record variable (not a block's variable b): its field b
    // set to v; false: n is no such field.
    Expected<bool> assign_field(const Name& n, const Value& v)
    {
        if (n.size() != 2 || find(n[0], n[1]) >= 0) return false;
        const int r = find("", n[0]);
        if (r < 0 || !vars[size_t(r)].record) return false;
        Var& x = vars[size_t(r)];
        const auto fields = record_shape_fields(x.type.mod);
        if (fields.empty()) {
            return sql_error_detail("55000", std::format("record \"{}\" is not assigned yet", x.name),
                                    "The tuple structure of a not-yet-assigned record is indeterminate.");
        }
        auto vals = x.v.null ? std::vector<Value>(fields.size()) : record_fields(x.v.s);
        vals.resize(fields.size());
        for (size_t c = 0; c < fields.size(); c++) {
            if (vals[c].type == TypeId{} && vals[c].null) vals[c] = Value::null_of(fields[c].type.id);
        }
        bool hit = false;
        TextPool tmp;
        for (size_t c = 0; c < fields.size(); c++) {
            if (fields[c].name != n[1]) continue;
            hit = true;
            if (v.null) vals[c] = Value::null_of(fields[c].type.id);
            else if (v.type == fields[c].type.id && v.type != TypeId::array) vals[c] = v;
            else {
                LOGOS_TRY(vals[c], cast(v, fields[c].type, tmp, true));
            }
        }
        if (!hit) {
            return sql_error("42703", std::format("record \"{}\" has no field \"{}\"", x.name, n[1]));
        }
        const bool was_fixed = x.fixed;
        x.fixed = true;   // keep its shape through assign
        auto r2 = assign(x, Value::of_text(TypeId::record, tmp.keep(make_record(vals))));
        x.fixed = was_fixed;
        LOGOS_TRY_VOID(std::move(r2));
        return true;
    }

    // ---- statements

    Expected<void> stmts(const Stmts& ss)
    {
        for (const auto& s: ss) {
            // A loop of statements: the statement's interrupt and deadline polled.
            LOGOS_TRY_VOID(ctx.poll_interrupt());
            cur = s.get();
            auto r = stmt(*s);
            if (!r && sealed) return r;
            if (!r) {
                Error e = std::move(r.error());
                // Already placed by an inner statement: its own CONTEXT line stands
                // (RAISE; again: the error's own).
                if (s->kind == Kind::block || s->kind == Kind::if_ || s->kind == Kind::case_ || s->kind == Kind::loop
                    || s->kind == Kind::while_ || s->kind == Kind::fori || s->kind == Kind::fors || s->kind == Kind::fore
                    || s->kind == Kind::foreach || s->kind == Kind::raise) {
                    if (sql_context(e).find("PL/pgSQL function " + sig() + " line") != std::string::npos) return Unexpected(std::move(e));
                }
                return Unexpected(at(std::move(e), *s));
            }
            if (flow != Flow::normal) return {};
        }
        return {};
    }

    Expected<SqlType> decl_type(const Decl& d, bool& record, bool& fixed, std::shared_ptr<const UserType>* domain = nullptr)
    {
        std::string t = d.type.sql;
        std::string low = t;
        for (auto& c: low) c = char(std::tolower(uint8_t(c)));
        record = false;
        fixed = false;
        if (low == "record") {
            record = true;
            SqlType r{TypeId::record};
            r.mod = -1;
            return r;
        }
        auto ends = [&](std::string_view suf) { return low.size() > suf.size() && low.ends_with(suf); };
        // A name's parts (unquoted ones lower case).
        auto parts_of = [](std::string_view b) {
            std::vector<std::string> ps;
            std::string cur;
            bool q = false;
            for (char c: b) {
                if (c == '"') { q = !q; continue; }
                if (c == '.' && !q) { ps.push_back(cur); cur.clear(); continue; }
                if (!q && std::isspace(uint8_t(c))) continue;
                cur += q ? c : char(std::tolower(uint8_t(c)));
            }
            ps.push_back(cur);
            return ps;
        };
        // pl_comp.c's plpgsql_parse_cwordtype / cwordrowtype: a relation of the name.
        auto relation = [&](const std::vector<std::string>& ps, size_t n) -> Expected<std::shared_ptr<const Table>> {
            std::string sch = n == 2 ? ps[0] : std::string();
            const std::string& tbl = ps[n - 1];
            if (!sch.empty() && !st.schema_oid(sch)) return sql_error("3F000", std::format("schema \"{}\" does not exist", sch));
            const auto k = st.resolve(sch, tbl);
            auto tab = k.empty() ? nullptr : st.table(k);
            if (!tab) return sql_error("42P01", std::format("relation \"{}\" does not exist", sch.empty() ? tbl : sch + "." + tbl));
            return std::shared_ptr<const Table>(tab);
        };
        if (ends("%type")) {
            const auto ps = parts_of(t.substr(0, t.size() - 5));
            if (ps.size() == 1) {
                if (int k = find("", ps[0]); k >= 0) {
                    record = vars[size_t(k)].record;
                    fixed = vars[size_t(k)].fixed;
                    return vars[size_t(k)].type;
                }
                return sql_error("42704", std::format("variable \"{}\" does not exist", ps[0]));
            }
            if (ps.size() == 2) {
                // A record variable's field, else a table's column.
                if (int k = find("", ps[0]); k >= 0 && vars[size_t(k)].record) {
                    for (const auto& f: record_shape_fields(vars[size_t(k)].type.mod)) {
                        if (f.name == ps[1]) return f.type;
                    }
                }
                if (int k = find(ps[0], ps[1]); k >= 0) return vars[size_t(k)].type;
            }
            if (ps.size() > 3) {
                return sql_error("0A000", std::format("cross-database references are not implemented: \"{}\"", t.substr(0, t.size() - 5)));
            }
            LOGOS_TRY(auto tab, relation(ps, ps.size() - 1));
            for (const auto& c: tab->cols) {
                if (c.name == ps.back()) return c.type;
            }
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", ps.back(), ps[ps.size() - 2]));
        }
        if (ends("%rowtype")) {
            const auto ps = parts_of(t.substr(0, t.size() - 8));
            if (ps.size() > 2) {
                return sql_error("0A000", std::format("cross-database references are not implemented: \"{}\"", t.substr(0, t.size() - 8)));
            }
            LOGOS_TRY(auto tab, relation(ps, ps.size()));
            (void)tab;
        }
        if (ends("%rowtype")) {
            std::string base = low.substr(0, low.size() - 8);
            while (!base.empty() && std::isspace(uint8_t(base.back()))) base.pop_back();
            t = base;
        }
        // The type's name parsed as a cast's.
        LOGOS_TRY(auto stmts, parse_sql("SELECT NULL::" + t));
        if (stmts.size() != 1 || !stmts[0]->query || stmts[0]->query->items.empty() || !stmts[0]->query->items[0].expr
            || stmts[0]->query->items[0].expr->kind != ast::EK::cast) {
            return sql_error("42704", std::format("type \"{}\" does not exist", t));
        }
        if (domain) *domain = domain_named(stmts[0]->query->items[0].expr->type, &st);
        LOGOS_TRY(auto r, function_arg_type(stmts[0]->query->items[0].expr->type, [this](std::string_view schema, std::string_view name) -> std::optional<RowTypeRef> {
            const auto key = st.resolve(schema, name);
            if (key.empty()) return std::nullopt;
            auto tab = st.table(key);
            if (!tab) return std::nullopt;
            return RowTypeRef{tab, st.schema_name(tab->schema)};
        }, &st));
        if (r.first.id == TypeId::record) {
            record = true;
            fixed = r.second != 0 || r.first.mod >= 0;
        }
        return r.first;
    }

    Expected<void> declare(const Decl& d, const std::string& label)
    {
        if (d.alias) {
            // ALIAS FOR: another name of the variable (a copy of its slot's name).
            LOGOS_TRY(int k, target(*d.alias, d.pos));
            Var x;
            x.name = d.name;
            x.qual = label;
            x.type = vars[size_t(k)].type;
            x.record = vars[size_t(k)].record;
            x.fixed = vars[size_t(k)].fixed;
            x.v = vars[size_t(k)].v;
            // An alias reads the value at its declaration (PostgreSQL's share the slot;
            // assignments through an alias are rare: F2 copies).
            TextPool tmp;
            x.keep(Value(x.v));
            vars.push_back(std::move(x));
            gen++;
            return {};
        }
        if (d.cursor) {
            // F6: a refcursor, NULL until OPEN names it (PostgreSQL 16's: an
            // unnamed portal's name then).
            Var x;
            x.name = d.name;
            x.qual = label;
            x.type = SqlType{TypeId::text};
            x.cursor = &d;
            x.v = Value::null_of(TypeId::text);
            vars.push_back(std::move(x));
            gen++;
            return {};
        }
        Var x;
        x.name = d.name;
        x.qual = label;
        std::shared_ptr<const UserType> dom;
        if (auto ty = decl_type(d, x.record, x.fixed, &dom); !ty) {
            // pl_comp.c resolves the types when it compiles the function.
            sealed = true;
            return Unexpected(with_context(std::move(ty.error()), std::format("compilation of PL/pgSQL function \"{}\" near line {}",
                                                                                fn ? fn->name : std::string("inline_code_block"), d.line)));
        }
        else {
            x.type = *ty;
        }
        if (collatable(x.type)) {
            // G15: its COLLATE, else the function's input collation (pl_comp.c's
            // plpgsql_build_variable: the parameters' collation).
            if (!d.collation.empty()) {
                auto c = collation_named(d.collation, &st);
                if (!c) {
                    sealed = true;
                    return Unexpected(with_context(std::move(c.error()), std::format("compilation of PL/pgSQL function \"{}\" near line {}",
                                                                                      fn ? fn->name : std::string("inline_code_block"), d.line)));
                }
                x.type.coll = *c;
            }
            else if (fn) {
                for (const auto& a: fn->args) {
                    if (a.mode != 'o' && collatable(a.type) && a.type.coll) {
                        x.type.coll = a.type.coll;
                        break;
                    }
                }
            }
        }
        else if (!d.collation.empty()) {
            sealed = true;
            return Unexpected(with_context(sql_error("42804", std::format("collations are not supported by type {}", type_name(x.type))).error(),
                                           std::format("compilation of PL/pgSQL function \"{}\" near line {}",
                                                       fn ? fn->name : std::string("inline_code_block"), d.line)));
        }
        if (dom) {
            // G3b: a domain's variable: its constraints checked at each assignment.
            std::vector<SqlType> pts;
            x.dcheck_pool = std::make_shared<TextPool>();
            Binder b(st, *x.dcheck_pool, pts);
            auto col = std::make_shared<BExpr>();
            col->kind = BK::column;
            col->type = x.type;
            col->index = 0;
            col->key = "$dom";
            LOGOS_TRY(x.dcheck, b.domain_checked(col, *dom));
        }
        x.not_null = d.not_null;
        if (x.record && x.fixed) {
            std::vector<Value> nulls;
            for (const auto& f: record_shape_fields(x.type.mod)) nulls.push_back(Value::null_of(f.type.id));
            (void)nulls;
            x.v = Value::null_of(TypeId::record);
        }
        else {
            x.v = Value::null_of(x.type.id);
        }
        // The default is evaluated with the variables before this one visible.
        if (d.def) {
            LOGOS_TRY(auto v, value(*d.def));
            vars.push_back(std::move(x));
            gen++;
            auto r = assign(vars.back(), v);
            if (!r) return r;
            vars.back().constant = d.constant;
            return {};
        }
        if (d.not_null) {
            return sql_error("22004", std::format("null value cannot be assigned to variable \"{}\" declared NOT NULL", d.name));
        }
        if (x.dcheck) {
            // A domain's NOT NULL: its NULL refused at the declaration (PostgreSQL's).
            const Value one[1] = {x.v};
            LOGOS_TRY(auto ok, eval(*x.dcheck, RowRef(one), ctx));
            (void)ok;
        }
        x.constant = d.constant;
        vars.push_back(std::move(x));
        gen++;
        return {};
    }

    Expected<void> block(const Block& b, const Stmt* s)
    {
        const size_t mark = vars.size();
        labels.push_back(b.label);
        struct Pop {
            Exec& e;
            size_t mark;
            ~Pop()
            {
                e.vars.resize(mark);
                e.gen++;
                e.labels.pop_back();
            }
        } pop{*this, mark};
        for (const auto& d: b.decls) {
            auto r = declare(d, b.label);
            if (!r && sealed) return r;
            if (!r) {
                return Unexpected(with_context(std::move(r.error()), std::format("PL/pgSQL function {} line {} during statement block local variable initialization", sig(), d.line)));
            }
        }
        if (b.exception) {
            LOGOS_TRY_VOID(protected_body(b));
        }
        else {
            LOGOS_TRY_VOID(stmts(b.body));
        }
        // EXIT of this block's label ends it.
        if (flow == Flow::exit && !flow_label.empty() && flow_label == b.label) {
            flow = Flow::normal;
            flow_label.clear();
        }
        (void)s;
        return {};
    }

    // The errors being handled, innermost last (GET STACKED DIAGNOSTICS, RAISE;).
    std::vector<Error> handling;

    // A condition of a handler against an error's SQLSTATE (pl_exec.c's
    // exception_matches_conditions): equal, or a category (xx000) of it; OTHERS
    // all but query_canceled and assert_failure.
    static Expected<bool> matches(const std::string& cond, const std::string& state)
    {
        if (cond == "others") return state != "57014" && state != "P0004";
        std::string c;
        if (cond.starts_with("SQLSTATE ")) c = cond.substr(9);
        else {
            auto st = condition_state(cond);
            if (!st) return sql_error("42704", std::format("unrecognized exception condition \"{}\"", cond));
            c = *st;
        }
        if (c == state) return true;
        return c.size() == 5 && c.ends_with("000") && state.starts_with(c.substr(0, 2));
    }

    // A block with an EXCEPTION clause: its statements in a subtransaction
    // (F4); an error with a SQLSTATE rolls it back and goes to the first
    // handler that matches, none: the error goes on. A store's error (no
    // SQLSTATE) is never caught; the variables keep their values.
    Expected<void> protected_body(const Block& b)
    {
        LOGOS_TRY(const uint64_t sub, session.sub_begin());
        auto r = stmts(b.body);
        if (r) return session.sub_end(sub, false);
        Error err = std::move(r.error());
        LOGOS_TRY_VOID(session.sub_end(sub, true));
        if (!has_sqlstate(err)) return Unexpected(std::move(err));
        const std::string state = sqlstate(err);
        const Handler* h = nullptr;
        for (const auto& x: b.handlers) {
            for (const auto& c: x.conditions) {
                LOGOS_TRY(bool m, matches(c, state));
                if (m) {
                    h = &x;
                    break;
                }
            }
            if (h) break;
        }
        if (!h) return Unexpected(std::move(err));
        flow = Flow::normal;
        flow_label.clear();
        // SQLSTATE and SQLERRM: the handler's variables.
        const size_t mark = vars.size();
        auto text_var = [&](const char* name, std::string v) {
            Var x;
            x.name = name;
            x.qual = b.label;
            x.type = SqlType{TypeId::text};
            x.keep(Value::of_text(TypeId::text, v));
            vars.push_back(std::move(x));
        };
        text_var("sqlstate", state);
        text_var("sqlerrm", sql_message(err));
        gen++;
        handling.push_back(std::move(err));
        struct Pop {
            Exec& e;
            size_t mark;
            ~Pop()
            {
                e.vars.resize(mark);
                e.gen++;
                e.handling.pop_back();
            }
        } pop{*this, mark};
        return stmts(h->body);
    }

    // A loop's iteration's flow: true to go on.
    bool loop_next(const std::string& label)
    {
        if (flow == Flow::normal) return true;
        if (flow == Flow::continue_ && (flow_label.empty() || flow_label == label)) {
            flow = Flow::normal;
            flow_label.clear();
            return true;
        }
        if (flow == Flow::exit && (flow_label.empty() || flow_label == label)) {
            flow = Flow::normal;
            flow_label.clear();
        }
        return false;
    }

    Expected<void> check_label(const Stmt& s)
    {
        if (s.label.empty()) return {};
        for (const auto& l: labels) {
            if (l == s.label) return {};
        }
        // pl_gram.y: at compile time; here at its run.
        return sql_error("42601", std::format("there is no label \"{}\" attached to any block or loop enclosing this statement", s.label));
    }

    // Loop targets of a row: a record, or scalars.
    Expected<void> loop_row(const std::vector<Name>& targets, const NestedResult& r, size_t i, uint32_t pos)
    {
        if (targets.size() == 1) {
            LOGOS_TRY(int k, target(targets[0], pos));
            Var& x = vars[size_t(k)];
            if (x.record) {
                if (r.rows->arity() == 1 && r.types[0].id == TypeId::record && !x.fixed) {
                    x.type = r.types[0];
                    return assign(x, r.rows->cell(i, 0), &r.types[0]);
                }
                return assign_row(x, r.rows, i, r.names, r.types);
            }
        }
        for (size_t c = 0; c < targets.size(); c++) {
            LOGOS_TRY(int k, target(targets[c], pos));
            Var& x = vars[size_t(k)];
            const Value v = c < r.rows->arity() ? r.rows->cell(i, c) : Value::null_of(x.type.id);
            LOGOS_TRY_VOID(assign(x, v));
        }
        return {};
    }

    // RAISE's message: '%' by the parameters' texts, "%%" one '%'.
    Expected<std::string> raise_text(const Stmt& s)
    {
        std::vector<std::string> ps;
        for (const auto& p: s.params) {
            LOGOS_TRY(auto v, value(p));
            auto t = format(v);
            ps.push_back(t ? *t : std::string("<NULL>"));
        }
        std::string out;
        size_t k = 0;
        const std::string& f = *s.format;
        for (size_t i = 0; i < f.size(); i++) {
            if (f[i] == '%') {
                if (i + 1 < f.size() && f[i + 1] == '%') {
                    out += '%';
                    i++;
                    continue;
                }
                if (k >= ps.size()) return sql_error("42601", "too few parameters specified for RAISE");
                out += ps[k++];
                continue;
            }
            out += f[i];
        }
        if (k < ps.size()) return sql_error("42601", "too many parameters specified for RAISE");
        return out;
    }

    Expected<void> raise(const Stmt& s)
    {
        std::string state, message, detail, hint;
        ErrorObject object;   // H-R4: USING COLUMN, CONSTRAINT, DATATYPE, TABLE, SCHEMA
        if (!s.condition.empty()) {
            if (s.condition.starts_with("SQLSTATE ")) {
                state = s.condition.substr(9);
                message = state;
            }
            else {
                auto c = condition_state(s.condition);
                if (!c) return sql_error("42704", std::format("unrecognized exception condition \"{}\"", s.condition));
                state = *c;
                message = s.condition;
            }
        }
        if (s.format) {
            LOGOS_TRY(message, raise_text(s));
        }
        for (const auto& o: s.options) {
            LOGOS_TRY(auto v, value(o.value));
            if (v.null) {
                return sql_error("22004", std::format("RAISE statement option cannot be null"));
            }
            auto t = format(v);
            const std::string text = t ? *t : std::string();
            if (o.name == "message") {
                if (s.format) return sql_error("42601", "RAISE option already specified: MESSAGE");
                message = text;
            }
            else if (o.name == "detail") detail = text;
            else if (o.name == "hint") hint = text;
            // H-R4: the error's object fields (exec_stmt_raise's).
            else if (o.name == "column") object.column = text;
            else if (o.name == "constraint") object.constraint = text;
            else if (o.name == "datatype") object.datatype = text;
            else if (o.name == "table") object.table = text;
            else if (o.name == "schema") object.schema = text;
            else if (o.name == "errcode") {
                if (!s.condition.empty()) return sql_error("42601", "RAISE option already specified: ERRCODE");
                if (auto c = condition_state(text)) state = *c;
                else if (text.size() == 5) state = text;
                else return sql_error("42704", std::format("unrecognized exception condition \"{}\"", text));
                if (message.empty()) message = text;
            }
        }
        if (!s.format && s.condition.empty() && s.options.empty()) {
            if (!handling.empty()) {
                // The error handled raised again (an Err is not copied: made anew from its fields).
                const Error& e = handling.back();
                // Its CONTEXT kept: the statements around add none (PostgreSQL's
                // ReThrowError, the line of the error's own RAISE).
                ErrorObject was{sql_error_object(e, 's'), sql_error_object(e, 't'), sql_error_object(e, 'c'), sql_error_object(e, 'n'),
                                sql_error_object(e, 'd')};
                auto again = sql_error_fields(sqlstate(e), sql_message(e), sql_detail(e), sql_hint(e), sql_context(e));
                return Unexpected(with_object(std::move(again.error()), was));
            }
            return sql_error("0Z002", "RAISE without parameters cannot be used outside an exception handler");
        }
        if (s.level == "exception") {
            if (state.empty()) state = "P0001";
            if (message.empty()) message = state;
            auto raised = sql_error_fields(state, message, detail, hint, "");
            return Unexpected(with_object(std::move(raised.error()), object));
        }
        // A notice: its level's, shown by client_min_messages (the session's filter).
        std::string sev = s.level;
        for (auto& c: sev) c = char(std::toupper(uint8_t(c)));
        if (ctx.notices) {
            Notice n{sev, state.empty() ? (sev == "WARNING" ? "01000" : "00000") : state, message, detail};
            n.hint = hint;
            n.context = std::format("PL/pgSQL function {} line {} at RAISE", sig(), s.line);
            ctx.notices->push_back(std::move(n));
        }
        return {};
    }

    Expected<void> ret_value(const Text& t)
    {
        if (!fn) return {};
        if (fn->ret_void) return {};
        LOGOS_TRY(auto r, run_expr(t, 2));
        if (r.rows->size() > 1) return sql_error("21000", "query returned more than one row");
        if (((fn->returns_record() && !fn->cols.empty()) || anonymous_record(*fn)) && r.rows->arity() > 1) {
            std::vector<Value> fs;
            for (size_t c = 0; c < r.rows->arity(); c++) fs.push_back(r.rows->empty() ? Value{} : r.rows->cell(0, c));
            result = Value::of_text(TypeId::record, ctx.pool.keep(make_record(fs)));
            return {};
        }
        if (r.rows->arity() != 1) {
            return sql_error("42601", std::format("query \"SELECT {}\" returned {} columns", t.sql, r.rows->arity()));
        }
        const Value v = r.rows->empty() ? Value::null_of(fn->ret.id) : r.rows->cell(0, 0);
        if (v.null) {
            result = Value::null_of(fn->ret.id);
            return {};
        }
        if (fn->trigger) {
            // F5: a row (NEW, OLD, a record of the table's shape: checked by the trigger's caller).
            if (v.type != TypeId::record) return sql_error("42804", "cannot return non-composite value from function returning composite type");
            result = own(v, ctx.pool);
            return {};
        }
        if (fn->col_defs) [[unlikely]] {
            // PB1: a call's column definition list's: checked at the exit (shape_checked).
            if (v.type != TypeId::record) return sql_error("42804", "cannot return non-composite value from function returning composite type");
            result = own(v, ctx.pool);
            return {};
        }
        if (fn->returns_record() && !fn->cols.empty()) {
            result = own(v, ctx.pool);
            return {};
        }
        if (anonymous_record(*fn)) [[unlikely]] {
            // PB1: RETURNS record: a row of any shape.
            if (v.type != TypeId::record) return sql_error("42804", "cannot return non-composite value from function returning composite type");
            result = own(v, ctx.pool);
            return {};
        }
        LOGOS_TRY(auto c, v.type == fn->ret.id && v.type != TypeId::array ? Expected<Value>(v) : cast(v, fn->ret, ctx.pool, true));
        result = own(c, ctx.pool);
        return {};
    }

    // PB1: `text` names a record variable (RETURN NEXT r's, not an expression's).
    bool record_var_named(std::string_view text) const
    {
        while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n')) text.remove_prefix(1);
        while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' || text.back() == ';')) text.remove_suffix(1);
        for (auto it = vars.rbegin(); it != vars.rend(); ++it) {
            if (it->name.size() == text.size() && std::ranges::equal(it->name, text, [](char a, char b) { return a == std::tolower(uint8_t(b)); })) {
                return it->record;
            }
        }
        return false;
    }

    // PB1: a record's fields against a call's column definition list,
    // convert_tuples_by_position's: their count, each one's type exactly.
    Expected<void> shape_checked(std::span<const Value> fs, std::string_view msg) const
    {
        // (build_attrmap_by_position: the types of the columns both have first.)
        for (size_t c = 0; c < fs.size() && c < fn->cols.size(); c++) {
            const SqlType w = fn->cols[c].second;
            if (fs[c].type == w.id || (fs[c].null && fs[c].type == TypeId{})) continue;
            return sql_error_detail("42804", std::string(msg),
                                    std::format("Returned type {} does not match expected type {} in column \"{}\" (position {}).",
                                                type_name(SqlType{fs[c].type}), type_name(unmodified(w)), fn->cols[c].first, c + 1));
        }
        if (fs.size() != fn->cols.size()) {
            return sql_error_detail("42804", std::string(msg),
                                    std::format("Number of returned columns ({}) does not match expected column count ({}).", fs.size(), fn->cols.size()));
        }
        return {};
    }

    // The OUT arguments' values as the result (a record of them, or the one).
    Value outs_value()
    {
        std::vector<Value> fs;
        for (size_t i = 0; i < fn->args.size() && i < vars.size(); i++) {
            const char m = fn->args[i].mode;
            if (m == 'o' || m == 'b' || m == 't') fs.push_back(vars[i].v);
        }
        // One OUT argument: its value, unless the result is a record of the
        // arguments (a procedure's).
        if (fs.size() == 1 && !(fn->ret.id == TypeId::record && !fn->cols.empty())) return own(fs[0], ctx.pool);
        return Value::of_text(TypeId::record, ctx.pool.keep(make_record(fs)));
    }

    bool has_outs() const
    {
        return fn && std::ranges::any_of(fn->args, [](const auto& a) { return a.mode == 'o' || a.mode == 'b' || a.mode == 't'; });
    }

    // A row of RETURN NEXT / QUERY in the function's columns.
    Expected<void> add_row(std::span<const Value> vals)
    {
        std::vector<Value> row;
        if (fn->ret.id == TypeId::record && !fn->cols.empty()) {
            for (size_t c = 0; c < fn->cols.size(); c++) {
                Value v = c < vals.size() ? vals[c] : Value::null_of(fn->cols[c].second.id);
                if (!v.null && (v.type != fn->cols[c].second.id || v.type == TypeId::array)) {
                    LOGOS_TRY(v, cast(v, fn->cols[c].second, ctx.pool, true));
                }
                row.push_back(own(v, ctx.pool));
            }
        }
        else if (anonymous_record(*fn)) [[unlikely]] {
            // PB1: RETURNS SETOF record called where no column definition list
            // says its columns (PostgreSQL's: no expectedDesc, a select list's).
            return sql_error("0A000", "materialize mode required, but it is not allowed in this context");
        }
        else {
            Value v = vals.empty() ? Value::null_of(fn->ret.id) : vals[0];
            if (!v.null && (v.type != fn->ret.id || v.type == TypeId::array)) {
                LOGOS_TRY(v, cast(v, fn->ret, ctx.pool, true));
            }
            row.push_back(own(v, ctx.pool));
        }
        rows.push_back(std::move(row));
        return {};
    }

    // x[i][j]... := v, x[lo:hi]... := array (G12: assign_array's,
    // PostgreSQL's array_set_element and array_set_slice).
    Expected<void> assign_element(const Stmt& s)
    {
        LOGOS_TRY(int k, target(s.target, s.pos));
        Var& x = vars[size_t(k)];
        if (x.type.id != TypeId::array) {
            return sql_error("42804", std::format("cannot subscript type {} because it does not support subscripting", type_name(x.type)));
        }
        TextPool tmp;
        const bool slice = std::ranges::any_of(s.uppers, [](const auto& t) { return !t.sql.empty(); });
        std::vector<int64_t> lo, hi;
        auto bound = [&](const auto& t) -> Expected<int64_t> {
            if (t.sql.empty()) return ArrayNoBound;
            LOGOS_TRY(auto bv, value(t));
            if (bv.null) return sql_error("22004", "array subscript in assignment must not be null");
            LOGOS_TRY(auto bc, cast(bv, SqlType{TypeId::int4}, tmp, true));
            return bc.i;
        };
        for (size_t i = 0; i < s.subscripts.size(); i++) {
            LOGOS_TRY(auto l, bound(s.subscripts[i]));
            if (!slice && l == ArrayNoBound) return sql_error("22004", "array subscript in assignment must not be null");
            lo.push_back(l);
            if (slice) {
                LOGOS_TRY(auto h, bound(s.uppers[i]));
                hi.push_back(h);
            }
        }
        LOGOS_TRY(auto v, value_of(&s.expr, s.expr.sql, &s.assign_text));
        if (!v.null) {
            if (slice) {
                // A value not an array: by its text, PL/pgSQL's I/O coercion
                // ("malformed array literal" for a scalar's).
                if (v.type != TypeId::array) {
                    LOGOS_TRY(v, cast(v, SqlType{TypeId::text}, tmp, true));
                }
                LOGOS_TRY(v, cast(v, x.type, tmp, true));
            }
            else if (v.type != x.type.elem || v.type == TypeId::array) {
                LOGOS_TRY(v, cast(v, x.type.element(), tmp, true));
            }
        }
        LOGOS_TRY(auto r, assign_array(x.v, x.type.elem, slice, lo, hi, v));
        if (!r) return {};
        return assign(x, Value::of_text(TypeId::array, tmp.keep(std::move(*r))));
    }

    Expected<void> stmt(const Stmt& s)
    {
        switch (s.kind) {
            case Kind::block: return block(*s.block, &s);
            case Kind::assign: {
                if (!s.subscripts.empty()) return assign_element(s);
                LOGOS_TRY(auto v, value_of(&s.expr, s.expr.sql, &s.assign_text));
                // a.b: a record's field, or a block's (or the function's) variable.
                LOGOS_TRY(bool field, assign_field(s.target, v));
                if (field) return {};
                LOGOS_TRY(int k, target(s.target, s.pos));
                return assign(vars[size_t(k)], v, &last_type);
            }
            case Kind::if_: {
                for (size_t i = 0; i < s.conds.size(); i++) {
                    LOGOS_TRY(auto c, condition(s.conds[i]));
                    if (c && *c) return stmts(s.branches[i]);
                }
                return stmts(s.else_);
            }
            case Kind::case_: {
                for (size_t i = 0; i < s.conds.size(); i++) {
                    // A simple CASE: operand IN (the WHEN's list).
                    const std::string q = s.expr.empty() ? s.conds[i].sql
                                                         : "(" + s.expr.sql + ") IN (" + s.conds[i].sql + ")";
                    LOGOS_TRY(auto c, condition_of(&s.conds[i], q));
                    if (c && *c) return stmts(s.branches[i]);
                }
                if (!s.has_else) return sql_error_detail_hint("20000", "case not found", "", "CASE statement is missing ELSE part.");
                return stmts(s.else_);
            }
            case Kind::loop: {
                labels.push_back(s.label);
                struct Pop { std::vector<std::string>& l; ~Pop() { l.pop_back(); } } pop{labels};
                while (true) {
                    LOGOS_TRY_VOID(stmts(s.body));
                    if (!loop_next(s.label)) return {};
                }
            }
            case Kind::while_: {
                labels.push_back(s.label);
                struct Pop { std::vector<std::string>& l; ~Pop() { l.pop_back(); } } pop{labels};
                while (true) {
                    LOGOS_TRY(auto c, condition(s.expr));
                    if (!c || !*c) return {};
                    LOGOS_TRY_VOID(stmts(s.body));
                    if (!loop_next(s.label)) return {};
                }
            }
            case Kind::fori: {
                LOGOS_TRY(int64_t lo, int_value(s.lo, "lower"));
                LOGOS_TRY(int64_t hi, int_value(s.hi, "upper"));
                int64_t by = 1;
                if (!s.by.empty()) {
                    LOGOS_TRY(auto v, value(s.by));
                    if (v.null) return sql_error("22004", "BY value of FOR loop cannot be null");
                    TextPool tmp;
                    LOGOS_TRY(auto c, cast(v, SqlType{TypeId::int4}, tmp, true));
                    by = c.i;
                    if (by <= 0) return sql_error("22023", "BY value of FOR loop must be greater than zero");
                }
                const size_t mark = vars.size();
                Var x;
                x.name = s.vars[0][0];
                x.qual = s.label;
                x.type = SqlType{TypeId::int4};
                vars.push_back(std::move(x));
                gen++;
                labels.push_back(s.label);
                struct Pop {
                    Exec& e;
                    size_t mark;
                    ~Pop() { e.vars.resize(mark); e.gen++; e.labels.pop_back(); }
                } pop{*this, mark};
                bool any = false;
                for (int64_t i = lo; s.reverse ? i >= hi : i <= hi;) {
                    any = true;
                    vars[mark].v = Value::of_int(TypeId::int4, i);
                    LOGOS_TRY_VOID(stmts(s.body));
                    if (!loop_next(s.label)) break;
                    // pl_exec.c: the step's overflow ends the loop.
                    if (s.reverse) {
                        if (i < int64_t(INT32_MIN) + by) break;
                        i -= by;
                    }
                    else {
                        if (i > int64_t(INT32_MAX) - by) break;
                        i += by;
                    }
                }
                set_found(any);
                return {};
            }
            case Kind::fors:
            case Kind::fore: {
                NestedResult r;
                if (s.kind == Kind::fore) {
                    LOGOS_TRY(auto q, value(s.expr));
                    if (q.null) return sql_error("22004", "query string argument of EXECUTE is null");
                    std::vector<Value> us;
                    for (const auto& u: s.using_) {
                        LOGOS_TRY(auto v, value(u));
                        us.push_back(own(v, ctx.pool));
                    }
                    auto t = format(q);
                    LOGOS_TRY(r, run_stmt(&s, *t, 0, true, us));
                }
                else {
                    LOGOS_TRY(r, run_stmt(&s.query, s.query.sql, 0));
                }
                // The rows copied: the body may run the statement again (a recursion).
                std::vector<std::vector<Value>> all;
                TextPool keep;
                for (size_t i = 0; i < r.rows->size(); i++) {
                    std::vector<Value> row;
                    for (size_t c = 0; c < r.rows->arity(); c++) row.push_back(own(r.rows->cell(i, c), keep));
                    all.push_back(std::move(row));
                }
                std::vector<std::string> names(r.names.begin(), r.names.end());
                std::vector<SqlType> ts(r.types.begin(), r.types.end());
                labels.push_back(s.label);
                struct Pop { std::vector<std::string>& l; ~Pop() { l.pop_back(); } } pop{labels};
                struct Dml {
                    int& n;
                    bool on;
                    ~Dml() { if (on) n--; }
                } dml{dml_loops, r.dml};
                if (r.dml) dml_loops++;
                for (const auto& row: all) {
                    NestedResult nr{NestedRows{nullptr, row, true}, names, ts, 1, true, false};
                    LOGOS_TRY_VOID(loop_row(s.vars, nr, 0, s.pos));
                    LOGOS_TRY_VOID(stmts(s.body));
                    if (!loop_next(s.label)) break;
                }
                if (s.kind == Kind::fors) set_found(!all.empty());
                return {};
            }
            case Kind::forc: {
                // F6: the bound cursor opened, its rows one at a time, closed at the end;
                // the loop's variable a record of its own (pl_gram.y declares it).
                const size_t mark = vars.size();
                struct Unscope {
                    Exec& e;
                    size_t mark;
                    ~Unscope() { if (e.vars.size() > mark) { e.vars.resize(mark); e.gen++; } }
                } unscope{*this, mark};
                if (s.vars.size() == 1 && s.vars[0].size() == 1) {
                    Var& rv = vars.emplace_back();
                    rv.name = s.vars[0][0];
                    rv.qual = s.label;
                    rv.type = SqlType{TypeId::record};
                    rv.type.mod = -1;
                    rv.record = true;
                    rv.v = Value::null_of(TypeId::record);
                    gen++;
                }
                // pl_exec.c: a portal named here is the variable's until the loop ends.
                int cv = -1;
                if (auto t = target(Name{s.cursor}, s.cursor_pos)) cv = *t;
                const bool unnamed = cv >= 0 && vars[size_t(cv)].v.null;
                LOGOS_TRY(auto name, open_cursor(s));
                struct Close {
                    Exec& e;
                    const std::string& n;
                    int cv;
                    bool unnamed;
                    ~Close()
                    {
                        (void)e.session.cursor_close(n);
                        if (unnamed && size_t(cv) < e.vars.size()) e.vars[size_t(cv)].v = Value::null_of(TypeId::text);
                    }
                } close{*this, name, cv, unnamed};
                session.cursor_pin(name, true);
                labels.push_back(s.label);
                struct Pop { std::vector<std::string>& l; ~Pop() { l.pop_back(); } } pop{labels};
                const ast::FetchDef next{"next", 1, false, false};
                bool any = false;
                while (true) {
                    Rows got;
                    std::vector<std::string> names;
                    LOGOS_TRY(size_t n, session.cursor_fetch(name, next, &got, &names));
                    if (n == 0) break;
                    any = true;
                    std::vector<SqlType> ts = got.layout().types;
                    NestedResult nr{NestedRows{&got, {}, false}, names, ts, 1, true, false};
                    LOGOS_TRY_VOID(loop_row(s.vars, nr, 0, s.pos));
                    LOGOS_TRY_VOID(stmts(s.body));
                    if (!loop_next(s.label)) break;
                }
                set_found(any);
                return {};
            }
            case Kind::foreach: {
                LOGOS_TRY(auto a, value(s.expr));
                if (a.null) return sql_error("22004", "FOREACH expression must not be null");
                if (a.type != TypeId::array) return sql_error("42804", std::format("FOREACH expression must yield an array, not type {}", type_name(SqlType{a.type})));
                TextPool keep;
                const Value arr = own(a, keep);
                std::vector<Value> elems;
                LOGOS_TRY(auto es, array_elements(arr, s.slice, keep));
                if (s.vars.size() == 1) {
                    LOGOS_TRY(int k, target(s.vars[0], s.pos));
                    const bool is_array = vars[size_t(k)].type.id == TypeId::array;
                    if (s.slice > 0 && !is_array) return sql_error("42804", "FOREACH ... SLICE loop variable must be of an array type");
                    if (s.slice == 0 && is_array) return sql_error("42804", "FOREACH loop variable must not be of an array type");
                }
                labels.push_back(s.label);
                struct Pop { std::vector<std::string>& l; ~Pop() { l.pop_back(); } } pop{labels};
                for (const auto& el: es) {
                    if (s.vars.size() == 1) {
                        LOGOS_TRY(int k, target(s.vars[0], s.pos));
                        LOGOS_TRY_VOID(assign(vars[size_t(k)], el));
                    }
                    else {
                        if (el.type != TypeId::record) return sql_error("42804", "cannot assign non-composite value to a record variable");
                        auto fs = record_fields(el.s);
                        for (size_t c = 0; c < s.vars.size(); c++) {
                            LOGOS_TRY(int k, target(s.vars[c], s.pos));
                            LOGOS_TRY_VOID(assign(vars[size_t(k)], c < fs.size() ? fs[c] : Value{}));
                        }
                    }
                    LOGOS_TRY_VOID(stmts(s.body));
                    if (!loop_next(s.label)) break;
                }
                return {};
            }
            case Kind::exit:
            case Kind::continue_: {
                LOGOS_TRY_VOID(check_label(s));
                if (!s.expr.empty()) {
                    LOGOS_TRY(auto c, condition(s.expr));
                    if (!c || !*c) return {};
                }
                flow = s.kind == Kind::exit ? Flow::exit : Flow::continue_;
                flow_label = s.label;
                return {};
            }
            case Kind::return_: {
                if (fn && fn->setof) {
                    if (!s.expr.empty()) return sql_error("42804", "RETURN cannot have a parameter in function returning set");
                }
                else if (fn && fn->kind == 'p') {
                    if (!s.expr.empty()) return sql_error("42804", "RETURN cannot have a parameter in a procedure");
                    if (has_outs()) result = outs_value();
                }
                else if (fn && has_outs()) {
                    if (!s.expr.empty()) return sql_error("42804", "RETURN cannot have a parameter in function with OUT parameters");
                    result = outs_value();
                }
                else if (fn && fn->ret_void) {
                    if (!s.expr.empty()) return sql_error("42804", "RETURN cannot have a parameter in function returning void");
                }
                else if (fn) {
                    if (s.expr.empty()) return sql_error("42601", "missing expression at or near \";\"");
                    LOGOS_TRY_VOID(ret_value(s.expr));
                }
                else if (!s.expr.empty()) {
                    return sql_error("42804", "RETURN cannot have a parameter in function returning void");
                }
                returned = true;
                flow = Flow::return_;
                return {};
            }
            case Kind::return_next: {
                if (!fn || !fn->setof) return sql_error("42804", "cannot use RETURN NEXT in a non-SETOF function");
                if (s.expr.empty()) {
                    if (!has_outs()) return sql_error("42601", "RETURN NEXT must have a parameter");
                    std::vector<Value> vals;
                    for (size_t i = 0; i < fn->args.size() && i < vars.size(); i++) {
                        const char m = fn->args[i].mode;
                        if (m == 'o' || m == 'b' || m == 't') vals.push_back(vars[i].v);
                    }
                    return add_row(vals);
                }
                if (has_outs()) return sql_error("42804", "RETURN NEXT cannot have a parameter in function with OUT parameters");
                LOGOS_TRY(auto r, run_expr(s.expr, 2));
                if (r.rows->empty()) return add_row({});
                std::vector<Value> vals;
                if (fn->ret.id == TypeId::record && !fn->cols.empty() && r.rows->arity() == 1 && r.types[0].id == TypeId::record) {
                    const Value v = r.rows->cell(0, 0);
                    if (!v.null) vals = record_fields(v.s);
                    if (fn->col_defs && !v.null) [[unlikely]] {
                        // PB1: exec_stmt_return_next's: a record variable's, else
                        // an expression's message.
                        LOGOS_TRY_VOID(shape_checked(vals, record_var_named(s.expr.sql) ? "wrong record type supplied in RETURN NEXT"
                                                                                         : "returned record type does not match expected record type"));
                    }
                }
                else {
                    for (size_t c = 0; c < r.rows->arity(); c++) vals.push_back(r.rows->cell(0, c));
                }
                return add_row(vals);
            }
            case Kind::return_query: {
                if (!fn || !fn->setof) return sql_error("42804", "cannot use RETURN QUERY in a non-SETOF function");
                NestedResult r;
                std::string query_text;
                if (s.dynamic) {
                    LOGOS_TRY(auto q, value(s.expr));
                    if (q.null) return sql_error("22004", "query string argument of EXECUTE is null");
                    std::vector<Value> us;
                    for (const auto& u: s.using_) {
                        LOGOS_TRY(auto v, value(u));
                        us.push_back(own(v, ctx.pool));
                    }
                    query_text = *format(q);
                    LOGOS_TRY(r, run_stmt(&s, query_text, 0, true, us));
                }
                else {
                    query_text = s.query.sql;
                    LOGOS_TRY(r, run_stmt(&s.query, s.query.sql, 0));
                }
                // PostgreSQL's convert_tuples_by_position: the count and each
                // column's type as the result's (no casts; K-R6), its errors
                // with the query's text.
                const bool cols = fn->ret.id == TypeId::record && !fn->cols.empty();
                const size_t want = cols ? fn->cols.size() : anonymous_record(*fn) ? r.rows->arity() : 1;
                auto mismatch = [&](std::string detail) {
                    return Unexpected(with_context(sql_error_detail("42804", "structure of query does not match function result type", detail).error(),
                                                   std::format("SQL statement \"{}\"", query_text)));
                };
                // (build_attrmap_by_position: the types of the columns both have first.)
                for (size_t c = 0; c < want && c < r.rows->arity() && c < r.types.size(); c++) {
                    const SqlType w = cols ? fn->cols[c].second : fn->ret;
                    // An unknown literal's column: text (the parser's resolution of a SELECT's output).
                    const SqlType g = r.types[c].id == TypeId::unknown ? SqlType{TypeId::text} : r.types[c];
                    if (w.id == TypeId::unknown || (w.id == TypeId::record && g.id == TypeId::record)) continue;
                    if (w.id != g.id || w.elem != g.elem) {
                        return mismatch(std::format("Returned type {} does not match expected type {} in column \"{}\" (position {}).",
                                                    type_name(g.id == TypeId::record ? g : unmodified(g)),
                                                    type_name(w.id == TypeId::record ? w : unmodified(w)),
                                                    cols ? fn->cols[c].first : std::string(), c + 1));
                    }
                }
                if (r.rows->arity() != want) {
                    return mismatch(std::format("Number of returned columns ({}) does not match expected column count ({}).", r.rows->arity(), want));
                }
                for (size_t i = 0; i < r.rows->size(); i++) {
                    std::vector<Value> vals;
                    for (size_t c = 0; c < r.rows->arity(); c++) vals.push_back(r.rows->cell(i, c));
                    LOGOS_TRY_VOID(add_row(vals));
                }
                row_count = r.rows->size();
                set_found(row_count > 0);
                return {};
            }
            case Kind::raise: return raise(s);
            case Kind::assert_: {
                if (!check_asserts) return {};
                LOGOS_TRY(auto c, condition(s.expr));
                if (c && *c) return {};
                std::string msg = "assertion failed";
                if (s.message) {
                    LOGOS_TRY(auto v, value(*s.message));
                    if (!v.null) msg = *format(v);
                }
                return sql_error("P0004", msg);
            }
            case Kind::perform: {
                LOGOS_TRY(auto r, run_stmt(&s.query, s.query.sql, 0));
                row_count = r.rows->size();
                set_found(row_count > 0);
                return {};
            }
            case Kind::call: return run_call(s);
            case Kind::sql: {
                if (s.txn_command) return sql_error("0A000", "unsupported transaction command in PL/pgSQL");
                return run_sql(s, s.query.sql, s.has_into ? 2 : 0);
            }
            case Kind::execute: {
                LOGOS_TRY(auto q, value(s.expr));
                if (q.null) return sql_error("22004", "query string argument of EXECUTE is null");
                std::vector<Value> us;
                for (const auto& u: s.using_) {
                    LOGOS_TRY(auto v, value(u));
                    us.push_back(own(v, ctx.pool));
                }
                std::string text = *format(q);
                // Several commands (SPI_execute's): each run, the last one's
                // result the statement's (K-R6; none with parameters).
                if (us.empty() && text.find(';') != std::string::npos) {
                    if (auto many = parse_sql(text); many && many->size() > 1) {
                        for (size_t i = 0; i + 1 < many->size(); i++) {
                            LOGOS_TRY_VOID(run_stmt(&s, (*many)[i]->text, 0, true, {}));
                        }
                        text = many->back()->text;
                    }
                }
                auto r = run_stmt(&s, text, s.has_into ? 2 : 0, true, us);
                if (!r) return Unexpected(std::move(r.error()));
                row_count = r->query ? r->rows->size() : r->changes;
                if (s.has_into) {
                    if (!r->query) return sql_error("42601", "EXECUTE of a statement that returns no rows into variables");
                    const std::string detail = strict_params ? params_detail(text, us) : std::string();
                    if (s.strict && r->rows->empty()) return sql_error_detail("P0002", "query returned no rows", detail);
                    if (s.strict && r->rows->size() > 1) return sql_error_detail("P0003", "query returned more than one row", detail);
                    LOGOS_TRY_VOID(into(s.into, *r, !r->rows->empty(), s.pos));
                }
                return {};
            }
            case Kind::getdiag: {
                if (s.stacked) {
                    if (handling.empty()) {
                        return sql_error("0Z002", "GET STACKED DIAGNOSTICS cannot be used outside an exception handler");
                    }
                    const Error& e = handling.back();
                    for (const auto& [t, item]: s.diag) {
                        LOGOS_TRY(int k, target(t, s.pos));
                        std::string v;
                        if (item == "returned_sqlstate") v = sqlstate(e);
                        else if (item == "message_text") v = sql_message(e);
                        else if (item == "pg_exception_detail") v = sql_detail(e);
                        else if (item == "pg_exception_hint") v = sql_hint(e);
                        else if (item == "pg_exception_context") v = sql_context(e);
                        // F14: the error's object.
                        else if (item == "column_name") v = sql_error_object(e, 'c');
                        else if (item == "constraint_name") v = sql_error_object(e, 'n');
                        else if (item == "pg_datatype_name") v = sql_error_object(e, 'd');
                        else if (item == "table_name") v = sql_error_object(e, 't');
                        else if (item == "schema_name") v = sql_error_object(e, 's');
                        else return sql_error("42601", std::format("unrecognized GET STACKED DIAGNOSTICS item \"{}\"", item));
                        LOGOS_TRY_VOID(assign(vars[size_t(k)], Value::of_text(TypeId::text, ctx.pool.keep(std::move(v)))));
                    }
                    return {};
                }
                for (const auto& [t, item]: s.diag) {
                    LOGOS_TRY(int k, target(t, s.pos));
                    Value v;
                    if (item == "row_count") v = Value::of_int(TypeId::int8, int64_t(row_count));
                    else if (item == "pg_context") v = Value::of_text(TypeId::text, ctx.pool.keep(pg_context(s)));
                    else if (item == "pg_routine_oid") v = Value::of_int(TypeId::oid, 0);
                    else return sql_error("42601", std::format("unrecognized GET DIAGNOSTICS item \"{}\"", item));
                    LOGOS_TRY_VOID(assign(vars[size_t(k)], v));
                }
                return {};
            }
            case Kind::null_: return {};
            case Kind::open: {
                LOGOS_TRY(auto name, open_cursor(s));
                (void)name;
                return {};
            }
            case Kind::fetch:
            case Kind::move: {
                LOGOS_TRY(auto name, cursor_name(s));
                ast::FetchDef f{s.direction, 1, s.count_all, s.kind == Kind::move};
                if (!s.count.empty()) {
                    LOGOS_TRY(auto v, value(s.count));
                    if (v.null) return sql_error("22004", "FETCH count cannot be null");   // (PostgreSQL's: a null count is 0)
                    TextPool tmp;
                    LOGOS_TRY(auto c, cast(v, SqlType{TypeId::int8}, tmp, true));
                    f.count = c.i;
                }
                Rows got;
                std::vector<std::string> names;
                LOGOS_TRY(size_t n, session.cursor_fetch(name, f, &got, &names));
                row_count = n;
                set_found(n > 0);
                if (s.kind == Kind::move) return {};
                std::vector<SqlType> ts = got.layout().types;
                NestedResult nr{NestedRows{&got, {}, false}, names, ts, n, true, false};
                return into(s.into, nr, n > 0, s.pos);
            }
            case Kind::close: {
                LOGOS_TRY(auto name, cursor_name(s));
                return session.cursor_close(name);
            }
            case Kind::commit:
            case Kind::rollback: {
                // F6: "COMMIT [AND [NO] CHAIN]", "ROLLBACK ...".
                std::string low = s.query.sql;
                for (auto& c: low) c = char(std::tolower(uint8_t(c)));
                const bool chain = low.find("chain") != std::string::npos && low.find("no chain") == std::string::npos;
                if (dml_loops > 0) {
                    return sql_error("2D000", "cannot perform transaction commands inside a cursor loop that is not read-only");
                }
                // statement_timestamp() stays, now() is the next transaction's.
                if (ctx.stmt_now == INT64_MIN) ctx.stmt_now = ctx.now;
                auto r = session.pl_transaction(s.kind == Kind::rollback, chain);
                ctx.now = INT64_MIN;
                return r;
            }
        }
        return {};
    }

    // CALL: the procedure's OUT and INOUT arguments back into the variables
    // given for them (pl_exec.c's exec_stmt_call); DO: run.
    Expected<void> run_call(const Stmt& s)
    {
        // The procedure bound first: its OUT arguments' variables are checked
        // before it runs (pl_exec.c's make_callstmt_target).
        std::vector<std::pair<int, size_t>> back;   // variable, the row's column
        std::vector<std::pair<Name, size_t>> fields;   // F5: a record's field (NEW.a), the row's column
        {
            auto& c = cache.parts[&s.query];
            const auto ts = types();
            bool ready = c.stmt && c.types == ts;
            if (!ready) {
                if (auto p = session.nested_prepare(s.query.sql)) {
                    c.stmt = *p;
                    c.types = ts;
                    ready = true;
                }
            }
            const ParamScope sc = scope();
            auto callee = ready ? session.nested_callee(*c.stmt, &sc, ts) : Expected<std::pair<FunctionP, const ast::Expr*>>{};
            if (ready && callee && callee->first && callee->second) {
                const sql::Function& f = *callee->first;
                const ast::Expr& call = *callee->second;
                const auto params = f.call_args();
                // The call's argument of each parameter: positional ones first, then by name.
                std::vector<const ast::Expr*> given(params.size(), nullptr);
                for (size_t i = 0; i < call.args.size(); i++) {
                    const std::string name = i < call.arg_names.size() ? call.arg_names[i] : std::string();
                    if (name.empty()) {
                        if (i < given.size()) given[i] = call.args[i].get();
                        continue;
                    }
                    for (size_t k = 0; k < params.size(); k++) {
                        if (params[k]->name == name) given[k] = call.args[i].get();
                    }
                }
                size_t col = 0;
                for (size_t k = 0; k < params.size(); k++) {
                    const char m = params[k]->mode;
                    if (m != 'o' && m != 'b') continue;
                    const ast::Expr* a = given[k];
                    int var = -1;
                    if (a && a->kind == ast::EK::column) var = find(a->qual, a->text);
                    else if (a && a->kind == ast::EK::param && a->param >= 1 && size_t(a->param) <= vars.size()) var = a->param - 1;
                    if (var < 0 && a && a->kind == ast::EK::column && !a->qual.empty() && is_field(Name{a->qual, a->text})) {
                        fields.emplace_back(Name{a->qual, a->text}, col++);
                        continue;
                    }
                    if (var < 0) {
                        return sql_error("42601", std::format("procedure parameter \"{}\" is an output parameter but corresponding argument is not writable",
                                                              params[k]->name.empty() ? std::format("${}", k + 1) : params[k]->name));
                    }
                    back.emplace_back(var, col++);
                }
            }
        }
        LOGOS_TRY(auto r, run_stmt(&s.query, s.query.sql, 0));
        if (r.rows->empty()) return {};
        for (auto [var, c]: back) {
            if (c < r.rows->arity()) {
                LOGOS_TRY_VOID(assign(vars[size_t(var)], r.rows->cell(0, c)));
            }
        }
        for (const auto& [n, c]: fields) {
            if (c < r.rows->arity()) {
                LOGOS_TRY(bool done, assign_field(n, r.rows->cell(0, c)));
                (void)done;
            }
        }
        return {};
    }

    // An SQL statement of the function: run, INTO's targets, FOUND, ROW_COUNT.
    Expected<void> run_sql(const Stmt& s, const std::string& text, size_t max_rows)
    {
        auto rr = run_stmt(&s.query, text, max_rows);
        if (!rr) return Unexpected(std::move(rr.error()));
        auto& r = *rr;
        row_count = r.query && !r.dml ? r.rows->size() : r.changes;
        set_found(row_count > 0);
        if (!s.has_into) {
            if (r.query && !r.dml && s.kind == Kind::sql) {
                return sql_error_detail_hint("42601", "query has no destination for result data", "",
                                             "If you want to discard the results of a SELECT, use PERFORM instead.");
            }
            return {};
        }
        if (!r.query) return sql_error("42601", "INTO used with a command that cannot return data");
        if (!s.strict && !r.dml && r.rows->size() > 1) {
            LOGOS_TRY_VOID(extra(2, "P0003", "query returned more than one row", "", "Make sure the query returns a single row, or use LIMIT 1."));
        }
        if (s.strict || r.dml) {
            const std::string detail = strict_params ? params_detail(text) : std::string();
            if (s.strict && r.rows->empty()) return sql_error_detail("P0002", "query returned no rows", detail);
            if (r.rows->size() > 1) {
                return sql_error_detail_hint("P0003", "query returned more than one row", detail,
                                             "Make sure the query returns a single row, or use LIMIT 1.");
            }
        }
        return into(s.into, r, !r.rows->empty(), s.pos);
    }


    // FOREACH's items: the elements, or with SLICE n the subarrays of the last
    // n dimensions (their lower bounds kept; array_iterate's), made in `keep`.
    static Expected<std::vector<Value>> array_elements(const Value& a, int slice, TextPool& keep)
    {
        auto v = ArrayView::of(a.s);
        if (!v) return sql_error("XX000", "FOREACH over a value that is not an array");
        const ArrayShape sh = v->shape();
        if (slice < 0 || slice > sh.ndim) {
            return sql_error("2202E", std::format("slice dimension ({}) is out of the valid range 0..{}", slice, sh.ndim));
        }
        std::vector<Value> out;
        if (slice == 0) {
            for (auto x: *v) out.push_back(x);
            return out;
        }
        ArrayShape sub;
        sub.ndim = slice;
        size_t per = 1;
        for (int d = 0; d < slice; d++) {
            sub.dims[d] = sh.dims[sh.ndim - slice + d];
            sub.lbs[d] = sh.lbs[sh.ndim - slice + d];
            per *= sub.dims[d];
        }
        std::optional<ArrayBuilder> b;
        size_t in = 0;
        for (auto x: *v) {
            if (!b) b.emplace(v->elem());
            b->push(x);
            if (++in == per) {
                b->set_shape(sub);
                out.push_back(Value::of_text(TypeId::array, keep.keep(std::move(*b).finish())));
                b.reset();
                in = 0;
            }
        }
        return out;
    }
};

std::string signature(const sql::Function& f)
{
    std::string r = f.name + "(";
    bool first = true;
    for (const auto* a: f.call_args()) {
        std::string tn = a->type_name;
        std::erase(tn, '"');
        if (tn.starts_with("public.")) tn = tn.substr(7);
        r += (first ? "" : ",") + tn;
        first = false;
    }
    return r + ")";
}

const std::string& Exec::sig() const
{
    // plpgsql_compile's fn_signature (format_procedure: qualified when the
    // search path would not find it; H-R5).
    if (sig_.empty() && fn) sig_ = session.function_qualifier(*fn) + signature(*fn);
    return sig_;
}

Expected<void> run_function(Exec& x, std::span<const Value> args)
{
    // The session's frames: this call's (pg_context of its callees).
    struct Frame {
        std::vector<const void*>* fr;
        ~Frame() { if (fr) fr->pop_back(); }
    } frame{x.session.pl_frames()};
    if (frame.fr) frame.fr->push_back(&x);
    x.read_options();
    const sql::Function* f = x.fn;
    if (f) {
        // The arguments: every one a variable (OUT and TABLE ones NULL), qualified by the function's name.
        size_t ai = 0;
        const auto call = f->call_args();
        for (const auto& a: f->args) {
            Var v;
            v.name = a.name;
            v.qual = f->name;
            v.type = a.type;
            v.record = a.type.id == TypeId::record;
            v.fixed = v.record && (a.rowtype != 0 || a.type.mod >= 0);
            const bool input = std::ranges::find(call, &a) != call.end() && a.mode != 'o';
            if (input && ai < args.size()) {
                v.keep(args[ai]);
                if (v.record && !v.fixed && !v.v.null && v.v.type == TypeId::record) v.type.mod = shape_of_value(v.v);
            }
            else {
                v.v = Value::null_of(a.type.id);
            }
            if (std::ranges::find(call, &a) != call.end()) ai++;
            x.vars.push_back(std::move(v));
            x.gen++;
        }
    }
    // F5: a trigger's variables (pl_comp.c's order).
    if (x.trig) {
        const TriggerCall& c = *x.trig;
        x.vars.reserve(x.vars.size() + 13);   // (its 12 and FOUND, none moved)
        // The values' bytes are the call's (TriggerCall's, its caller's pool),
        // alive while the function runs: borrowed, not copied (an assignment
        // gives a variable its own pool).
        auto add = [&](const char* name, SqlType t, const Value& v) {
            Var& var = x.vars.emplace_back();
            var.name = name;
            var.type = t;
            var.v = v;
            x.gen++;
        };
        auto row_var = [&](const char* name, const Value& v) {
            Var& var = x.vars.emplace_back();
            var.name = name;
            var.type = c.row_type;
            var.record = true;
            var.fixed = true;
            var.v = v;
            x.gen++;
        };
        row_var("new", c.new_);
        row_var("old", c.old_);
        const SqlType name_t{TypeId::name}, text_t{TypeId::text};
        add("tg_name", name_t, Value::of_text(TypeId::name, c.name));
        add("tg_when", text_t, Value::of_text(TypeId::text, c.when));
        add("tg_level", text_t, Value::of_text(TypeId::text, c.row ? "ROW" : "STATEMENT"));
        add("tg_op", text_t, Value::of_text(TypeId::text, c.op));
        add("tg_relid", SqlType{TypeId::oid}, Value::of_int(TypeId::oid, c.relid));
        add("tg_relname", name_t, Value::of_text(TypeId::name, c.table));
        add("tg_table_name", name_t, Value::of_text(TypeId::name, c.table));
        add("tg_table_schema", name_t, Value::of_text(TypeId::name, c.schema));
        const size_t n = c.args ? c.args->size() : 0;
        add("tg_nargs", SqlType{TypeId::int4}, Value::of_int(TypeId::int4, int64_t(n)));
        // NULL without arguments (pl_exec.c's, K-R7).
        add("tg_argv", SqlType::array_of(SqlType{TypeId::text}), n == 0 ? Value::null_of(TypeId::array) : c.argv);
    }
    // FOUND: the outermost block's.
    {
        Var found;
        found.name = "found";
        found.type = SqlType{TypeId::boolean};
        found.v = Value::of_bool(false);
        x.found_slot = int(x.vars.size());
        x.vars.push_back(std::move(found));
        x.gen++;
    }
    auto r = x.block(*x.code.block, nullptr);
    if (!r && x.sealed) return r;
    if (!r) {
        Error e = std::move(r.error());
        if (sql_context(e).find("PL/pgSQL function " + x.sig()) == std::string::npos) {
            e = with_context(std::move(e), std::format("PL/pgSQL function {} line {} at statement block", x.sig(), x.code.block->line));
        }
        return Unexpected(std::move(e));
    }
    if (x.flow == Flow::exit || x.flow == Flow::continue_) {
        if (!x.flow_label.empty()) {
            return sql_error("42601", std::format("label \"{}\" does not exist", x.flow_label));
        }
        if (x.flow == Flow::continue_) {
            return sql_error_context("2D000", "CONTINUE cannot be used outside a loop", "", std::format("PL/pgSQL function {}", x.sig()));
        }
    }
    if (f && f->trigger && !x.returned) {
        return sql_error_context("2F005", "control reached end of trigger procedure without RETURN", "", std::format("PL/pgSQL function {}", x.sig()));
    }
    if (f && !x.returned && !f->setof && !f->ret_void && f->kind != 'p') {
        if (x.has_outs()) {
            x.result = x.outs_value();
        }
        else {
            return sql_error_context("2F005", "control reached end of function without RETURN", "", std::format("PL/pgSQL function {}", x.sig()));
        }
    }
    if (f && !x.returned && f->kind == 'p' && x.has_outs()) x.result = x.outs_value();
    return {};
}

// A function's compiled parts' key: its code's, a polymorphic one's per
// specialization (F7: its statements bound to the call's types).
const void* cache_key(const sql::Function& f)
{
    if (f.poly_key.empty()) return f.pl.get();
    if (f.pl_key) return f.pl_key;
    thread_local std::map<std::pair<const void*, std::string>, std::unique_ptr<char>> keys;
    auto& k = keys[{f.pl.get(), f.poly_key}];
    if (!k) k = std::make_unique<char>();
    f.pl_key = k.get();
    return f.pl_key;
}

Cache& cache_of(Session& s, const void* key, const std::shared_ptr<const plpgsql::Function>& body, std::shared_ptr<Cache>& own_cache)
{
    auto* caches = s.pl_caches();
    if (caches) {
        auto& slot = (*caches)[key];
        if (slot) {
            auto old = std::static_pointer_cast<Cache>(slot);
            if (!old->busy && old->body.lock() != body) slot.reset();   // a body made again at the address
        }
        if (!slot) {
            auto fresh = std::make_shared<Cache>();
            fresh->body = body;
            slot = fresh;
        }
        auto c = std::static_pointer_cast<Cache>(slot);
        if (!c->busy) {
            own_cache = c;
            return *c;
        }
    }
    own_cache = std::make_shared<Cache>();
    return *own_cache;
}

Expected<std::unique_ptr<Exec>> make_exec(const sql::Function& f, Ctx& ctx, std::shared_ptr<Cache>& cache)
{
    if (!ctx.session) return sql_error("0A000", std::format("function {} is called where no session runs it", f.name));
    if (!f.pl) return sql_error("XX000", std::format("PL/pgSQL function {} has no compiled body", f.name));
    Cache& c = cache_of(*ctx.session, cache_key(f), f.pl, cache);
    auto x = std::unique_ptr<Exec>(new Exec{*ctx.session, ctx, *ctx.st, &f, *f.pl, std::string(), c});
    return x;
}

}

Expected<Value> plpgsql_call(const sql::Function& f, std::span<const Value> args, Ctx& ctx)
{
    std::shared_ptr<Cache> cache;
    LOGOS_TRY(auto x, make_exec(f, ctx, cache));
    cache->busy = true;
    struct Free { Cache& c; ~Free() { c.busy = false; } } free{*cache};
    LOGOS_TRY_VOID(run_function(*x, args));
    if (x->has_outs()) return x->result;
    if (f.ret_void) return Value::of_text(TypeId::text, "");
    if (f.col_defs && x->returned && !x->result.null && x->result.type == TypeId::record) [[unlikely]] {
        // PB1: plpgsql_exec_function's coerce_function_result_tuple.
        const auto fs = record_fields(x->result.s);
        auto ok = x->shape_checked(fs, "returned record type does not match expected record type");
        if (!ok) {
            return Unexpected(with_context(std::move(ok.error()),
                                           std::format("PL/pgSQL function {} while casting return value to function's return type", x->sig())));
        }
    }
    if (x->result.null || (!x->returned && !x->has_outs())) return x->result.type == TypeId{} ? Value::null_of(f.ret.id) : x->result;
    return x->result;
}

Expected<std::vector<std::vector<Value>>> plpgsql_call_rows(const sql::Function& f, std::span<const Value> args, Ctx& ctx)
{
    std::shared_ptr<Cache> cache;
    LOGOS_TRY(auto x, make_exec(f, ctx, cache));
    cache->busy = true;
    struct Free { Cache& c; ~Free() { c.busy = false; } } free{*cache};
    LOGOS_TRY_VOID(run_function(*x, args));
    return std::move(x->rows);
}

Expected<Value> plpgsql_trigger(const sql::Function& f, const TriggerCall& call, Ctx& ctx)
{
    std::shared_ptr<Cache> cache;
    LOGOS_TRY(auto x, make_exec(f, ctx, cache));
    cache->busy = true;
    struct Free { Cache& c; ~Free() { c.busy = false; } } free{*cache};
    x->trig = &call;
    LOGOS_TRY_VOID(run_function(*x, {}));
    if (x->result.type == TypeId{} && x->result.null) return Value::null_of(TypeId::record);
    // The result's bytes are the Exec's: kept by the caller's pool.
    return own(x->result, ctx.pool);
}

Expected<void> plpgsql_do(const plpgsql::Function& code, Ctx& ctx)
{
    if (!ctx.session) return sql_error("0A000", "DO is run where no session runs it");
    std::shared_ptr<Cache> cache = std::make_shared<Cache>();
    Exec x{*ctx.session, ctx, *ctx.st, nullptr, code, "inline_code_block", *cache};
    return run_function(x, {});
}

}
