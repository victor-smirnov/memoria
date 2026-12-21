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

// The binder (docs/sql-engine-design.md, 6.1): names to slots, PostgreSQL's
// types and their coercions, grouping, and the plan of relational operators.
//
// A query's scope is its FROM's relations, a row of slots. A name that the
// scope does not have is looked up in the enclosing scope: it becomes a
// correlation, an expression of the enclosing scope that the subquery reads
// from its frame (BK::outer). The frame is the subquery expression's args,
// so grouping and remapping of the enclosing query reach them as any other
// subexpression.
//
// The FROM's inner joins and the WHERE are one pool of conjuncts over units
// (a table, a subquery, an outer join): units are joined in a greedy order,
// each join on the equalities between it and what is joined so far (hash
// keys), each conjunct applied as soon as its slots are there.

#include "engine.hpp"

#include <memoria/sql/functions.hpp>
#include "gin.hpp"
#include "pg_tsearch.hpp"
#include "pg_varbit.hpp"

#include <charconv>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/record.hpp>
#include <memoria/sql/enum.hpp>
#include <memoria/sql/range.hpp>
#include <memoria/sql/collation.hpp>
#include <memoria/sql/array.hpp>
#include <memoria/tables/relation.hpp>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <set>

namespace memoria::sql {

// G15: a collation by its name: pg_catalog's (the built-ins), then a user
// one's by the scope (its schema's, or the search path's).
Expected<uint16_t> collation_named(std::string_view name, const TypeScope* scope)
{
    std::string_view schema, n = name;
    if (const auto dot = name.find('.'); dot != std::string_view::npos) {
        schema = name.substr(0, dot);
        n = name.substr(dot + 1);
    }
    if (schema.empty() || schema == "pg_catalog") {
        if (auto c = builtin_collation(n)) return *c;
    }
    if (scope && schema != "pg_catalog") {
        if (auto c = scope->user_collation(schema, n)) return *c;
    }
    return sql_error("42704", std::format("collation \"{}\" for encoding \"UTF8\" does not exist", name));
}

CollationDesc collation_of_stmt(const ast::Stmt& s)
{
    CollationDesc d;
    d.provider = 'c';
    for (const auto& [k, v]: s.reloptions) {
        if (k == "provider") d.provider = v == "icu" ? 'i' : v == "builtin" ? 'b' : 'c';
        else if (k == "locale" || k == "lc_collate") d.locale = v;
        else if (k == "deterministic") d.deterministic = v == "true";
        else if (k == "rules") d.rules = v;
        else if (k == "version") d.version = v;
    }
    return d;
}

Expected<SqlType> type_named(const ast::TypeName& t, const TypeScope* scope)
{
    if (!t.collation.empty()) {
        // G15: COLLATE of a column's or a domain's type.
        ast::TypeName bare = t;
        bare.collation.clear();
        LOGOS_TRY(auto ty, type_named(bare, scope));
        auto at = [&](Expected<SqlType> r) -> Expected<SqlType> {
            if (!r && t.coll_pos) return Unexpected(with_position(std::move(r.error()), uint32_t(t.coll_pos)));
            return r;
        };
        if (!collatable(ty)) return at(sql_error("42804", std::format("collations are not supported by type {}", type_name(ty))));
        auto c = collation_named(t.collation, scope);
        if (!c) return at(Unexpected(std::move(c.error())));
        ty.coll = *c;
        return ty;
    }
    // H-R6: a time's, a timestamp's, an interval's precision past 6 is 6
    // (PostgreSQL's anytime_typmod_check, intervaltypmodin; their WARNING is
    // not given here).
    int32_t m1 = t.m1;
    if (m1 > 6 && (t.name.starts_with("time") || t.name.starts_with("interval"))) m1 = 6;
    auto type = type_of_name(t.name, m1, t.m2);
    if (!type && scope) {
        // A user type: "schema.name" as the grammar writes a qualified one; its array.
        std::string_view n = t.name;
        const bool array = n.ends_with("[]");
        if (array) n.remove_suffix(2);
        std::string_view schema;
        if (const auto dot = n.find('.'); dot != std::string_view::npos) {
            schema = n.substr(0, dot);
            n = n.substr(dot + 1);
        }
        if (auto u = scope->user_type(schema, n)) {
            type = array ? SqlType::array_of(*u) : *u;
        }
    }
    if (!type) {
        auto m = std::format("type \"{}\" does not exist", t.name);
        return t.pos ? sql_error_at("42704", std::move(m), uint32_t(t.pos)) : sql_error("42704", std::move(m));
    }
    const TypeId base = type->id == TypeId::array ? type->elem : type->id;
    if (base == TypeId::numeric && t.m1 >= 0) {
        // numerictypmodin's checks.
        if (t.m1 < 1 || t.m1 > Numeric::MAX_PRECISION) {
            return sql_error("22023", std::format("NUMERIC precision {} must be between 1 and {}", t.m1,
                                                  Numeric::MAX_PRECISION));
        }
        if (t.m2 != ast::NoMod && (t.m2 < Numeric::MIN_SCALE || t.m2 > Numeric::MAX_SCALE)) {
            return sql_error("22023", std::format("NUMERIC scale {} must be between {} and {}", t.m2,
                                                  Numeric::MIN_SCALE, Numeric::MAX_SCALE));
        }
    }
    if (is_bitstring(base) && t.m1 != -1 && t.m1 != ast::NoMod) {
        // anybit_typmodin's (MaxAttrSize * BITS_PER_BYTE).
        const char* name = base == TypeId::bit ? "bit" : "varbit";
        if (t.m1 < 1) return sql_error("22023", std::format("length for type {} must be at least 1", name));
        if (t.m1 > 83886080) return sql_error("22023", std::format("length for type {} cannot exceed 83886080", name));
    }
    if ((base == TypeId::varchar || base == TypeId::bpchar) && t.m1 >= 0) {
        // anychar_typmodin's.
        const char* name = base == TypeId::varchar ? "varchar" : "char";
        if (t.m1 < 1) return sql_error("22023", std::format("length for type {} must be at least 1", name));
        if (t.m1 > 10485760) {
            return sql_error("22023", std::format("length for type {} cannot exceed 10485760", name));
        }
    }
    return *type;
}

std::shared_ptr<const UserType> domain_named(const ast::TypeName& t, const TypeScope* scope)
{
    if (!scope || t.name.ends_with("[]") || type_of_name(t.name, t.m1, t.m2)) return nullptr;
    std::string_view n = t.name, schema;
    if (const auto dot = n.find('.'); dot != std::string_view::npos) {
        schema = n.substr(0, dot);
        n = n.substr(dot + 1);
    }
    auto u = scope->user_type_def(schema, n);
    return u && u->kind == 'd' ? u : nullptr;
}

using namespace ast;

struct Rel {
    std::string alias;
    std::string schema;   // a relation's not aliased: its schema's name (schema.table.column)
    std::vector<std::string> cols;
    std::vector<SqlType> types;
    int offset{};
    std::vector<bool> hidden;   // a USING column of the right side
    std::vector<ColumnOrigin> origins;   // its columns' sources (empty: none)
    // Of a table: its primary key's columns (F67: the others depend on them in GROUP BY).
    std::vector<int> pk;
    // Of a table: the columns read, shared with its scan's plan (Plan::cols_used).
    std::shared_ptr<std::vector<uint8_t>> used;
    // Of a table, a view or an external relation: its system column tableoid's
    // value (0: none, a subquery's or a function's).
    uint32_t table_oid{};
    std::string ext_key;   // an external relation's key: its OID looked up when asked
    // A function's of one column of a base type: its whole-row reference is
    // the column's value (PostgreSQL's makeWholeRowVar).
    bool scalar{};
    // On an outer join's nullable side: its whole-row reference is NULL for a
    // row the join null-extended.
    bool nullable{};
    // Of a table: its NOT NULL columns (a null one marks a null-extended row).
    std::vector<int> not_null;
    // P1a: a target view's: its columns' expressions over its table's row.
    std::vector<BExprP> exprs;

    void mark(size_t c) const {
        if (used && c < used->size()) (*used)[c] = 1;
    }
};

// A column's or a star's qualifier names the relation: its alias, or
// schema.name for a relation not aliased.
bool qual_matches(const Rel& rel, std::string_view qual)
{
    if (rel.alias == qual) return true;
    return !rel.schema.empty() && qual.size() == rel.schema.size() + 1 + rel.alias.size() && qual.starts_with(rel.schema) &&
           qual[rel.schema.size()] == '.' && qual.ends_with(rel.alias);
}

struct Binder::CteDef {
    std::string name;
    std::vector<std::string> cols;
    const Query* q{};
    bool recursive{};
    Scope* parent{};
    std::vector<BExprP>* corr{};
    std::vector<CteDef*> env;   // the CTEs visible to its body
    // While its recursive term is bound: the work table.
    int work_id{};
    bool work_used{};   // the recursive term read it
    // A WITH RECURSIVE query bound as not recursive: a reference to itself is
    // an error (PostgreSQL's), not a binding of it again.
    bool binding{};
    bool in_anchor{};   // its non-recursive term is bound
    std::vector<SqlType> work_types;
    std::vector<std::string> work_names;
    bool dml{};         // G6: a data-modifying statement's rows (work_id's)
    bool returning{};   // it has RETURNING
};

void Binder::outer_ctes(const StmtCtes& c, size_t visible)
{
    // The statement's own binding (not one of its CTEs'): its reads of the
    // tables they write are of the snapshot before them.
    if (visible == c.with->size() && !c.written.empty()) snap_keys_ = &c.written;
    for (size_t i = 0; i < visible && i < c.with->size(); i++) {
        const auto& x = (*c.with)[i];
        auto d = std::make_shared<CteDef>();
        d->name = x.name;
        d->cols = x.cols;
        d->recursive = c.recursive;
        d->env = cte_env_;
        if (x.dml) {
            const auto& m = c.dml.at(i);
            d->dml = true;
            d->returning = m.returning;
            d->work_id = m.id;
            d->work_types = m.types;
            d->work_names = m.names;
            for (size_t k = 0; k < x.cols.size() && k < d->work_names.size(); k++) d->work_names[k] = x.cols[k];
        }
        else {
            d->q = x.query.get();
        }
        cte_env_.push_back(d.get());
        outer_defs_.push_back(std::move(d));
    }
}

struct Binder::Scope {
    Scope* parent{};
    std::vector<BExprP>* corr{};
    std::vector<Rel> rels;
    std::vector<std::pair<int, int>> star;   // (rel, col), the order of '*'
    int width{};
    std::vector<AggSpec>* aggs{};
    bool* has_grouping{};   // GROUPING() bound in the query's select list, HAVING, ORDER BY
    std::optional<uint32_t> grouping_pos;   // the first one's first argument
    const char* no_aggs{"WHERE"};
    bool in_agg{};
    std::vector<WinSpec>* wins{};   // the select list's, ORDER BY's, DISTINCT ON's
    // G8: the query's WINDOW clause (its window functions' OVER names).
    const std::vector<std::pair<std::string, std::shared_ptr<ast::WindowDef>>>* named_windows{};
    bool in_win{};
    bool in_win_def{};   // H-R6: in an OVER's PARTITION BY / ORDER BY
    std::vector<SrfCall>* srfs{};   // the select list's set-returning functions (P3)
};

struct Unit {
    PlanP plan;
    int lo{}, hi{};   // its slots in the FROM's row
};

namespace {

// A set of a FROM's units, any number of them (Q-R31: a uint64_t, a 65th unit
// was undefined behaviour: wrong rows, a crash). Bits past the words are 0.
class UnitSet {
public:
    static UnitSet bit(size_t u)
    {
        UnitSet r;
        r.w_.assign(u / 64 + 1, 0);
        r.w_[u / 64] = uint64_t(1) << (u % 64);
        return r;
    }
    bool test(size_t u) const noexcept { return u / 64 < w_.size() && (w_[u / 64] >> (u % 64) & 1); }
    UnitSet& operator|=(const UnitSet& o)
    {
        if (o.w_.size() > w_.size()) w_.resize(o.w_.size(), 0);
        for (size_t i = 0; i < o.w_.size(); i++) w_[i] |= o.w_[i];
        return *this;
    }
    friend UnitSet operator|(UnitSet a, const UnitSet& b) { return a |= b; }
    friend UnitSet operator&(const UnitSet& a, const UnitSet& b)
    {
        UnitSet r;
        r.w_.resize(std::min(a.w_.size(), b.w_.size()));
        for (size_t i = 0; i < r.w_.size(); i++) r.w_[i] = a.w_[i] & b.w_[i];
        return r;
    }
    // ~b: only as `a & ~b`, a's units not in b.
    struct Not {
        std::vector<uint64_t> w;
    };
    friend Not operator~(UnitSet a) { return Not{std::move(a.w_)}; }
    friend UnitSet operator&(const UnitSet& a, const Not& b)
    {
        UnitSet r = a;
        for (size_t i = 0; i < r.w_.size() && i < b.w.size(); i++) r.w_[i] &= ~b.w[i];
        return r;
    }
    bool empty() const noexcept
    {
        return std::ranges::all_of(w_, [](uint64_t x) { return x == 0; });
    }
    explicit operator bool() const noexcept { return !empty(); }
    friend bool operator==(const UnitSet& a, const UnitSet& b) noexcept
    {
        const size_t n = std::max(a.w_.size(), b.w_.size());
        for (size_t i = 0; i < n; i++) {
            if ((i < a.w_.size() ? a.w_[i] : 0) != (i < b.w_.size() ? b.w_[i] : 0)) return false;
        }
        return true;
    }
    friend bool operator==(const UnitSet& a, int zero) noexcept { return zero == 0 && a.empty(); }

private:
    std::vector<uint64_t> w_;
};

BExprP mk(BK k, SqlType t)
{
    auto e = std::make_shared<BExpr>();
    e->kind = k;
    e->type = t;
    return e;
}

BExprP constant(Value v, SqlType t)
{
    auto e = mk(BK::constant, t);
    e->val = v;
    set_key(*e);
    return e;
}

BExprP colref(int slot, SqlType t, std::string name = {})
{
    auto e = mk(BK::column, t);
    e->index = slot;
    e->name = std::move(name);
    set_key(*e);
    return e;
}

// G15: PostgreSQL's assign_collations_walker and merge_collation_state
// (parse_collate.c): an expression's collation and its strength from its
// inputs'. A collation a conflict of explicit ones (CollClash) rides up to the
// expression Binder::expr bound, which fails.
struct CollState {
    uint16_t coll{};
    uint8_t how{};   // CollHow; 0: none
    uint16_t coll2{};
    uint32_t pos{}, pos2{};
};

CollState coll_state(const BExpr& e)
{
    switch (e.coll_how) {
        case CollExplicit: return {e.type.coll, CollExplicit, 0, e.coll_pos, 0};
        case CollConflict: return {e.coll_a, CollConflict, e.coll_b, e.coll_pos, e.coll_pos2};
        case CollClash: return {e.coll_a, CollClash, e.coll_b, e.coll_pos, e.coll_pos2};
        default: break;
    }
    if (collatable(e.type) && e.type.id != TypeId::unknown) return {e.type.coll, CollImplicit, 0, e.coll_pos, 0};
    return {};
}

void coll_merge(CollState& ctx, CollState st)
{
    if (ctx.how == CollClash) return;
    if (st.how > ctx.how) {
        ctx = st;
        return;
    }
    if (st.how != ctx.how || st.coll == ctx.coll) return;
    if (st.how == CollImplicit) {
        // A collation not the default beats the default.
        if (ctx.coll == 0) {
            ctx.coll = st.coll;
            ctx.pos = st.pos;
        }
        else if (st.coll != 0) {
            ctx = {ctx.coll, CollConflict, st.coll, ctx.pos, st.pos};
        }
    }
    else if (st.how == CollExplicit) {
        ctx = {ctx.coll, CollClash, st.coll, ctx.pos, st.pos};
    }
}

// The node's collations from its inputs (a leaf's are its type's); true: changed.
bool derive_coll(BExpr& e)
{
    if (e.coll_set) return false;
    switch (e.kind) {
        case BK::constant: case BK::column: case BK::outer: case BK::param: case BK::agg: case BK::window:
        case BK::srf: case BK::exists: case BK::scalar_sub: case BK::array_sub: case BK::dl:
            return false;
        default: break;
    }
    CollState loc;
    for (const auto& a: e.args) {
        if (a) coll_merge(loc, coll_state(*a));
    }
    if (e.lhs) coll_merge(loc, coll_state(*e.lhs));
    // A row value's items (in_sub's) are compared each with its own column: not merged.
    if (e.else_) coll_merge(loc, coll_state(*e.else_));
    const auto before = std::tuple(e.coll, e.type.coll, e.coll_how, e.coll_a, e.coll_b);
    e.coll = loc.how == CollConflict ? CollIndeterminate : loc.coll;
    e.coll_a = e.coll_b = 0;
    e.coll_how = 0;
    if (loc.how == CollClash || loc.how == CollConflict) {
        e.coll_a = loc.coll;
        e.coll_b = loc.coll2;
        e.coll_pos = loc.pos;
        e.coll_pos2 = loc.pos2;
    }
    else if (loc.how == CollExplicit) {
        e.coll_pos = loc.pos;
    }
    if (collatable(e.type)) {
        if (loc.how != 0) {
            e.type.coll = loc.how == CollConflict ? CollIndeterminate : loc.coll;
            e.coll_how = loc.how == CollImplicit ? 0 : loc.how;
        }
    }
    else if (loc.how == CollClash) {
        e.coll_how = CollClash;
    }
    return before != std::tuple(e.coll, e.type.coll, e.coll_how, e.coll_a, e.coll_b);
}

// G15: a sort's or a group's key of an indeterminate collation fails where
// it is written (PostgreSQL's TargetEntry case of assign_collations_walker).
Expected<void> key_collation_ok(const BExpr& e, ast::Pos at)
{
    if (e.coll_how != CollConflict && e.type.coll == CollIndeterminate && collatable(e.type)) {
        // A column of a conflict below (UNION ALL's): PostgreSQL's comparison fails where it runs.
        return sql_error_detail_hint("42P22", "could not determine which collation to use for string comparison", "",
                                     "Use the COLLATE clause to set the collation explicitly.");
    }
    if (e.coll_how != CollConflict) return {};
    auto err = sql_error_detail_hint("42P21", std::format("collation mismatch between implicit collations \"{}\" and \"{}\"",
                                                          collation_desc(e.coll_a).name, collation_desc(e.coll_b).name),
                                     "", "You can choose the collation by applying the COLLATE clause to one or both expressions.");
    if (e.coll_pos2) at = ast::Pos(e.coll_pos2);   // the second collation's (PostgreSQL's location2)
    if (at) return Unexpected(with_position(std::move(err.error()), uint32_t(at)));
    return err;
}

BExprP call(Fn fn, SqlType t, std::vector<BExprP> args)
{
    auto e = mk(BK::call, t);
    e->fn = fn;
    e->args = std::move(args);
    derive_coll(*e);
    set_key(*e);
    return e;
}

// A range's or multirange's operation `f` (G14): Fn::range_fn, the RangeFn its first argument.
BExprP range_call_expr(int32_t f, SqlType t, std::vector<BExprP> args)
{
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(f)), SqlType{TypeId::int4}));
    return call(Fn::range_fn, t, std::move(args));
}

bool ranged(SqlType t) noexcept
{
    return t.id == TypeId::range || t.id == TypeId::multirange;
}

// json's and jsonb's operation `f` (J2): Fn::json_fn, the JsonFn its first argument.
// PB1: json[b]_populate_record[set] of a record of no shape in a select list
// (get_record_type_from_argument's).
Unexpected no_row_type(std::string_view fname)
{
    // (PostgreSQL's as it runs: no position.)
    return Unexpected(unplaced(sql_error_detail_hint("0A000", std::format("could not determine row type for result of {}", fname), "",
                                                     "Provide a non-null record argument, or call the function in the FROM clause "
                                                     "using a column definition list.")
                                   .error()));
}

BExprP json_call_expr(JsonFn f, SqlType t, std::vector<BExprP> args)
{
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(f)), SqlType{TypeId::int4}));
    return call(Fn::json_fn, t, std::move(args));
}

// PB3: a bit string function (Fn::bit_fn, the Op its first argument).
BExprP bit_call_expr(varbit::Op op, std::vector<BExprP> args)
{
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(op)), SqlType{TypeId::int4}));
    return call(Fn::bit_fn, varbit::result_type(op), std::move(args));
}

// FTS1: tsvector's and tsquery's function `sig` (Fn::ts_fn, the signature's
// index its first argument).
BExprP ts_call_expr(int sig, std::vector<BExprP> args)
{
    const SqlType t = tsearch::kind_type(tsearch::signatures()[size_t(sig)].result);
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, sig), SqlType{TypeId::int4}));
    return call(Fn::ts_fn, t, std::move(args));
}

bool is_ts(TypeId t) noexcept
{
    return t == TypeId::tsvector || t == TypeId::tsquery;
}

std::string tname(SqlType t)
{
    return t.id == TypeId::unknown ? "unknown" : type_name(unmodified(t));
}

// PostgreSQL's op_error.
constexpr std::string_view NoOperatorDetail = "No operator of that name accepts the given argument types.";
constexpr std::string_view NoOperatorHint = "You might need to add explicit type casts.";

Unexpected no_operator(std::string_view op, SqlType a, SqlType b)
{
    return sql_error_detail_hint("42883", std::format("operator does not exist: {} {} {}", tname(a), op, tname(b)), NoOperatorDetail, NoOperatorHint);
}

// PostgreSQL's function-not-found error for these arguments.
Unexpected no_function_for(std::string_view n, const std::vector<BExprP>& as)
{
    std::string sig;
    for (const auto& a: as) sig += (sig.empty() ? "" : ", ") + tname(a->type);
    return sql_error_detail_hint("42883", std::format("function {}({}) does not exist", n, sig),
                                 "No function of that name accepts the given argument types.",
                                 "You might need to add explicit type casts.");
}

// G14: the range or multirange type a constructor's name names (a built-in's,
// a user range's or its multirange's), if any.
std::optional<SqlType> range_type_named(const Storage& st, std::string_view name)
{
    if (auto t = builtin_range_named(name)) return t;
    std::string_view schema, n = name;
    if (const auto dot = name.rfind('.'); dot != std::string_view::npos) {
        schema = name.substr(0, dot);
        n = name.substr(dot + 1);
    }
    auto t = st.user_type(schema, n);
    if (t && (t->id == TypeId::range || t->id == TypeId::multirange)) return t;
    return std::nullopt;
}

// json has no equality and no order (no btree or hash operator class in
// PostgreSQL): grouping, DISTINCT, UNION, sorting refuse it, as PostgreSQL's.
bool unordered(SqlType t) noexcept
{
    // jsonpath neither (Q-R24)
    return t.id == TypeId::json || t.id == TypeId::jsonpath || (t.id == TypeId::array && (t.elem == TypeId::json || t.elem == TypeId::jsonpath));
}

Expected<void> needs_equality(SqlType t)
{
    if (unordered(t)) return sql_error("42883", std::format("could not identify an equality operator for type {}", tname(t)));
    return {};
}

Expected<void> needs_order(SqlType t)
{
    if (unordered(t)) {
        return sql_error_detail_hint("42883", std::format("could not identify an ordering operator for type {}", tname(t)), {},
                                     "Use an explicit ordering operator or modify the query.");
    }
    return {};
}

bool is_unknown(const BExprP& e)
{
    return e->type.id == TypeId::unknown;
}

// The type an arithmetic operator works in.
std::optional<TypeId> arith_type(TypeId a, TypeId b)
{
    if (!is_numeric_category(a) || !is_numeric_category(b)) {
        return std::nullopt;
    }
    if (is_integer(a) && is_integer(b)) {
        return std::max(a, b);
    }
    if (is_float(a) || is_float(b)) {
        return a == TypeId::float4 && b == TypeId::float4 ? TypeId::float4 : TypeId::float8;
    }
    return TypeId::numeric;
}

// The casts between dates, times, timestamps and intervals (PostgreSQL's).
bool datetime_castable(TypeId from, TypeId to)
{
    auto stamp = [](TypeId t) { return t == TypeId::date || t == TypeId::timestamp || t == TypeId::timestamptz; };
    if (stamp(from) && stamp(to)) return true;
    if ((from == TypeId::timestamp || from == TypeId::timestamptz) && to == TypeId::time) return true;
    return (from == TypeId::time && to == TypeId::interval) || (from == TypeId::interval && to == TypeId::time);
}

// The type a comparison works in.
std::optional<TypeId> compare_type(TypeId a, TypeId b)
{
    if (a == b) {
        return a;
    }
    if (is_numeric_category(a) && is_numeric_category(b)) {
        if (is_integer(a) && is_integer(b)) {
            return std::max(a, b);
        }
        if (is_float(a) || is_float(b)) {
            return TypeId::float8;
        }
        return TypeId::numeric;
    }
    if (is_string(a) && is_string(b)) {
        return TypeId::text;
    }
    if ((a == TypeId::oid && is_integer(b)) || (b == TypeId::oid && is_integer(a))) {
        return TypeId::int8;   // PostgreSQL's oid = int4 (an implicit cast), wide enough for both
    }
    // A reg type is an oid (binary coercible, as PostgreSQL's).
    if ((is_reg(a) || a == TypeId::oid) && (is_reg(b) || b == TypeId::oid)) return TypeId::oid;
    if ((is_reg(a) && is_integer(b)) || (is_reg(b) && is_integer(a))) return TypeId::int8;
    return datetime_common(a, b);
}

// generate_series(start, stop, step) of timestamps, PostgreSQL's: of
// timestamp when its bounds are timestamps, else of timestamptz (dates are
// cast to it, its category's preferred type); the step an interval.
std::optional<TypeId> timestamp_series(const std::vector<BExprP>& args)
{
    if (args.size() != 3) return std::nullopt;
    const TypeId s = args[2]->type.id;
    if (s != TypeId::interval && s != TypeId::unknown) return std::nullopt;
    bool any = false, all_ts = true;
    for (size_t i = 0; i < 2; i++) {
        const TypeId t = args[i]->type.id;
        if (t == TypeId::unknown) continue;
        if (t != TypeId::date && t != TypeId::timestamp && t != TypeId::timestamptz) return std::nullopt;
        any = true;
        all_ts &= t == TypeId::timestamp;
    }
    if (!any) return std::nullopt;
    return all_ts ? TypeId::timestamp : TypeId::timestamptz;
}

std::string col_name(const BExpr& e, const Expr& a)
{
    switch (a.kind) {
        case EK::column: return a.text;
        case EK::func: {
            // A qualified function's column is its name's.
            const auto dot = a.op.rfind('.');
            return dot == std::string::npos ? a.op : a.op.substr(dot + 1);
        }
        case EK::field: return a.text;
        case EK::collate: return col_name(e, *a.args[0]);
        case EK::json_ctor:
            // PostgreSQL's FigureColname: the form's name; FORMAT JSON's, its value's.
            if (a.json->form == "format_json") return col_name(e, *a.args[0]);
            return a.json->form;
        case EK::row: return "row";
        case EK::array: return "array";
        case EK::cast: {
            // PostgreSQL's FigureColname: the operand's name when it has a
            // strong one (a column's, a function's, ...); else the type's
            // (an array's: its elements'). A cast's strength is its operand's
            // (H-R3: m::text::mood is "m").
            {
                // H-R9: FigureColnameInternal's strength through a chain of
                // casts: the innermost operand's strong name (a column's, a
                // call's: int4range(1, 5)::int4multirange::text is int4range).
                const Expr* in = a.args[0].get();
                while (in && in->kind == EK::cast && !in->args.empty()) in = in->args[0].get();
                if (in != a.args[0].get() && in && in->kind == EK::column && !in->star) return in->text;
                if (in != a.args[0].get() && in && in->kind == EK::func) {
                    auto inner = col_name(e, *in);
                    if (inner != "?column?") return inner;
                }
            }
            if (e.kind == BK::call && e.fn == Fn::domain_check) {
                // A domain's: its name as written, unqualified (G3b).
                std::string_view n = a.type.name;
                if (const auto dot = n.rfind('.'); dot != std::string_view::npos) n.remove_prefix(dot + 1);
                if (a.args[0]->kind != EK::case_ && a.args[0]->kind != EK::cast) {
                    auto inner = col_name(*e.args[0], *a.args[0]);
                    if (inner != "?column?") return inner;
                }
                return std::string(n);
            }
            // A cast's operand that is a cast names weakly (FigureColname's strength 1).
            if (a.args[0]->kind != EK::case_ && a.args[0]->kind != EK::cast) {
                auto inner = col_name(e, *a.args[0]);
                if (inner != "?column?") return inner;
            }
            {
                if (e.type.is_vector()) return e.type.elem == TypeId::int2 ? "int2vector" : "oidvector";
                const TypeId t = e.type.id == TypeId::array ? e.type.elem : e.type.id;
                switch (t) {
                    case TypeId::int2: return "int2";
                    case TypeId::int4: return "int4";
                    case TypeId::int8: return "int8";
                    case TypeId::float4: return "float4";
                    case TypeId::float8: return "float8";
                    case TypeId::boolean: return "bool";
                    case TypeId::varchar: return "varchar";
                    case TypeId::bpchar: return "bpchar";
                    case TypeId::date: return "date";
                    case TypeId::time: return "time";
                    case TypeId::timestamp: return "timestamp";
                    case TypeId::timestamptz: return "timestamptz";
                    case TypeId::interval: return "interval";
                    case TypeId::bytea: return "bytea";
                    case TypeId::char_: return "char";
                    case TypeId::varbit: return "varbit";   // PB3 (bit's own name "bit")
                    case TypeId::range: case TypeId::multirange:
                    case TypeId::enum_: case TypeId::record: {
                        // G14: a built-in range's name (a user range's is quoted
                        // as format_type's, its column name is not).
                        if (t == TypeId::range && e.type.mod < BuiltinRanges) return range_desc(e.type.mod).name;
                        if (t == TypeId::multirange && e.type.mod < BuiltinRanges) return range_desc(e.type.mod).mr_name;
                        if (t == TypeId::record && !record_shape_name(e.type.mod)) return "record";
                        // A user type's: its name as written, unqualified (G3a, G3c).
                        std::string_view n = a.type.name;
                        while (n.ends_with("[]")) n.remove_suffix(2);
                        if (const auto dot = n.rfind('.'); dot != std::string_view::npos) n.remove_prefix(dot + 1);
                        return std::string(n);
                    }
                    default: return type_name(SqlType{t});
                }
            }
        }
        case EK::subscript:
            // A subscript's column is its operand's (an array's; a jsonb's, the
            // operand after the JsonFn's code).
            if (e.kind == BK::call && e.fn == Fn::json_fn) return col_name(*e.args[1], *a.args[0]);
            if (e.kind == BK::call && (e.fn == Fn::subscript || e.fn == Fn::array_slice) && !e.args.empty()) {
                // G12: a[i][j] is one call; its operand the innermost subscript's.
                const Expr* x = a.args[0].get();
                while (x->kind == EK::subscript && !x->args.empty()) x = x->args[0].get();
                return col_name(*e.args[0], *x);
            }
            return e.args.empty() ? std::string("?column?") : col_name(*e.args[0], *a.args[0]);
        case EK::case_: {
            // PostgreSQL's FigureColname: its ELSE's name when that is strong (a
            // column's, a function's, a row's, ...), else "case" (Q-R28).
            const Expr* x = a.else_.get();
            // A cast's strength is its operand's when that is strong.
            while (x && (x->kind == EK::case_ || x->kind == EK::collate || x->kind == EK::cast)) {
                x = x->kind == EK::case_ ? x->else_.get() : x->args[0].get();
            }
            if (x) {
                switch (x->kind) {
                    case EK::column: case EK::func: case EK::field: case EK::row: case EK::array: case EK::exists:
                        return col_name(e, *x);
                    case EK::subquery: {
                        // Its query's column, whatever it is ("?column?" too).
                        const BExpr* b = x == a.else_.get() ? e.else_.get() : nullptr;
                        while (b && b->kind == BK::cast && !b->args.empty()) b = b->args[0].get();
                        return b && b->sub && !b->sub->names.empty() ? b->sub->names[0] : std::string("?column?");
                    }
                    case EK::json_ctor:
                        if (x->json->form != "format_json") return col_name(e, *x);
                        break;
                    default: break;
                }
            }
            return "case";
        }
        case EK::exists: return "exists";
        case EK::subquery:
            // PostgreSQL's: a scalar subquery's column is its query's.
            if (e.sub && !e.sub->names.empty() && e.sub->names[0].find('?') == std::string::npos) return e.sub->names[0];
            return "?column?";
        default: return "?column?";
    }
}

bool contains_agg(const BExpr& e)
{
    if (e.kind == BK::agg) {
        return true;
    }
    for (const auto& a: e.args) {
        if (a && contains_agg(*a)) return true;
    }
    if (e.lhs && contains_agg(*e.lhs)) return true;
    for (const auto& a: e.items) {
        if (contains_agg(*a)) return true;
    }
    if (e.else_ && contains_agg(*e.else_)) return true;
    return false;
}

}

// ---- keys, remapping, slots

void set_key(BExpr& e)
{
    std::string k = std::format("{}:{}:{}:", int(e.kind), int(e.type.id), int(e.type.elem));
    switch (e.kind) {
        case BK::constant: {
            auto t = format(e.val);
            k += t ? "'" + *t + "'" : "null";
            break;
        }
        case BK::column: k += "$" + std::to_string(e.index); break;
        case BK::outer: k += "o" + std::to_string(e.index); break;
        case BK::param: k += "p" + std::to_string(e.index); break;
        case BK::agg: k += "a" + std::to_string(e.index); break;
        case BK::window: k += "w" + std::to_string(e.index); break;
        case BK::srf: k += "r" + std::to_string(e.index); break;
        case BK::json_expr: k += "j" + e.jspec->key; break;
        case BK::call: k += "f" + std::to_string(int(e.fn)); break;
        case BK::any_array: k += std::format("f{}m{}", int(e.fn), e.index); break;
        case BK::exists: case BK::scalar_sub: case BK::in_sub: case BK::array_sub:
            k += std::format("s{}", static_cast<const void*>(e.sub.get()));
            break;
        default: break;
    }
    k += std::format("{}{}{}(", e.negated ? "!" : "", e.flag ? "#" : "", e.type.mod);
    if (e.coll || e.type.coll) k += std::format("c{}.{}", e.coll, e.type.coll);   // G15
    for (const auto& a: e.args) {
        k += a ? a->key : std::string("_");
        k += ",";
    }
    if (e.lhs) k += "l" + e.lhs->key;
    for (const auto& a: e.items) k += "i" + a->key;
    if (e.else_) k += "e" + e.else_->key;
    k += ")";
    e.key = std::move(k);
}

BExprP remap(const BExprP& e, const std::vector<int>& map)
{
    if (!e) {
        return e;
    }
    auto c = std::make_shared<BExpr>(*e);
    if (c->kind == BK::column) {
        c->index = map[size_t(c->index)];
    }
    for (size_t i = 0; i < row_args(*c); i++) c->args[i] = remap(c->args[i], map);
    c->lhs = remap(c->lhs, map);
    for (auto& a: c->items) a = remap(a, map);
    c->else_ = remap(c->else_, map);
    set_key(*c);
    return c;
}

void slots_of(const BExpr& e, std::vector<int>& out)
{
    if (e.kind == BK::column) {
        out.push_back(e.index);
    }
    for (size_t i = 0; i < row_args(e); i++) {
        if (e.args[i]) slots_of(*e.args[i], out);
    }
    if (e.lhs) slots_of(*e.lhs, out);
    for (const auto& a: e.items) slots_of(*a, out);
    if (e.else_) slots_of(*e.else_, out);
}

// ---- coercion

// H-R8: an array subscript as transformContainerSubscripts' (int4 by an
// assignment coercion: numeric rounded, an unknown literal read, a bigint
// narrowed at the run).
Expected<BExprP> Binder::subscript_int(BExprP i)
{
    if (is_unknown(i) || is_integer(i->type.id)) return coerce(i, SqlType{TypeId::int4});
    if (i->type.id == TypeId::numeric || i->type.id == TypeId::float4 || i->type.id == TypeId::float8) {
        return coerce_assign(i, SqlType{TypeId::int4}, std::string{});
    }
    return sql_error("42804", std::format("array subscript must have type integer, not type {}", tname(i->type)));
}

// N-R2: tsqueryin's NOTICE for a literal of no lexemes, at the literal (the
// statement's parse analysis: its next run gives it).
void Binder::empty_tsquery_notice(const Value& v, std::string_view text, uint32_t pos)
{
    if (!st_.bind_notices || view_depth_ || v.null) return;
    if (auto out = tsearch::query_out(v.s); !out || !out->empty()) return;
    st_.bind_notices->push_back(Notice{"NOTICE", "00000", std::format("text-search query doesn't contain lexemes: \"{}\"", text), {}, {}, {}, pos ? int(pos) + 1 : 0});   // 1-based, as an error's after its run
}

Expected<BExprP> Binder::coerce(BExprP e, SqlType to)
{
    if (to.id == TypeId::unknown || (e->type.id == to.id && e->type.elem == to.elem && (to.mod < 0 || e->type.mod == to.mod) &&
                                     e->type.is_vector() == to.is_vector())) {
        return e;
    }
    if (e->kind == BK::constant && e->type.id == TypeId::unknown) {
        if (e->val.null) {
            return constant(Value::null_of(to.id), to);
        }
        if (is_reg(to.id)) {
            // A name: looked up where the statement runs (H-R5: its schema's
            // USAGE asked now, at the literal).
            if (to.id == TypeId::regclass) need_literal_schema(*e);
            // H-R7: a name of nothing refused now, at the literal (PostgreSQL's
            // regclassin at parse analysis), wherever the literal is (a call's
            // argument's had no position).
            // FTS2: regconfig's and regdictionary's too.
            if ((to.id == TypeId::regclass || to.id == TypeId::regconfig || to.id == TypeId::regdictionary) && !view_depth_) {
                if (auto it = literal_pos_.find(e.get()); it != literal_pos_.end()) {
                    std::vector<Value> none;
                    Ctx c{&st_, pool_, none, {}, {}, {}};
                    auto v = reg_in(Value::of_text(TypeId::text, e->val.s), to.id, c);
                    if (!v) return Unexpected(with_position(std::move(v.error()), it->second.second));
                }
            }
            if (to.id == TypeId::regconfig || to.id == TypeId::regdictionary) {
                // FTS4: a constant, as PostgreSQL's literal (its input function run at
                // parse analysis): to_tsvector('english', body) an index's expression
                // (immutable). The objects are built in.
                std::vector<Value> none;
                Ctx c{&st_, pool_, none, {}, {}, {}};
                if (auto v = reg_in(Value::of_text(TypeId::text, e->val.s), to.id, c)) return constant(*v, to);
            }
            return call(Fn::reg_in, to, {constant(Value::of_text(TypeId::text, e->val.s), SqlType{TypeId::text})});
        }
        auto v = parse_value(e->val.s, to, pool_);
        if (!v) [[unlikely]] {
            // PostgreSQL's position: the literal's (S1).
            if (auto it = literal_pos_.find(e.get()); it != literal_pos_.end() && !view_depth_) {
                return Unexpected(with_position(std::move(v.error()), it->second.second));
            }
            return Unexpected(std::move(v.error()));
        }
        if (to.id == TypeId::tsquery) [[unlikely]] {
            const auto it = literal_pos_.find(e.get());
            empty_tsquery_notice(*v, e->val.s, it != literal_pos_.end() ? uint32_t(it->second.second) : 0);
        }
        return constant(*v, to);
    }
    if (is_reg(to.id) && (e->type.id == TypeId::oid || is_integer(e->type.id) || is_reg(e->type.id))) {
        // oid, an integer or another reg type to a reg type: implicit in
        // pg_cast (UNION's regclass and oid); resolved where it runs, as a CAST.
        return call(Fn::reg_in, to, {e});
    }
    if (e->kind == BK::param && e->type.id == TypeId::unknown) {
        params_[size_t(e->index)] = to;
        auto c = std::make_shared<BExpr>(*e);
        c->type = to;
        set_key(*c);
        return c;
    }
    if (e->kind == BK::constant) {
        LOGOS_TRY(auto v, cast(e->val, to, pool_));
        auto k = constant(v, to);
        if (e->coll_set && collatable(to) && collatable(e->type)) {
            // G15: a COLLATE's constant cast: its collation kept, explicit.
            auto c = std::make_shared<BExpr>(*k);
            c->type.coll = e->type.coll;
            c->coll_how = e->coll_how;
            c->coll_set = true;
            c->coll_pos = e->coll_pos;
            set_key(*c);
            return c;
        }
        return k;
    }
    auto c = mk(BK::cast, to);
    c->args.push_back(std::move(e));
    // G15: a string's cast to a string keeps its collation and strength
    // (PostgreSQL's RelabelType, text(name), text(bpchar)).
    if (collatable(to) && collatable(c->args[0]->type)) derive_coll(*c);
    set_key(*c);
    return c;
}

Expected<BExprP> Binder::coerce_assign(BExprP e, SqlType to, const std::string& col, bool is_default)
{
    // PostgreSQL's assignment casts of dates and times (pg_cast, 'a' and 'i'):
    // a date to a timestamp, a timestamp of either kind to the other, to a
    // date or to a time.
    auto assignable = [](TypeId from, TypeId to) {
        const bool stamp_from = from == TypeId::timestamp || from == TypeId::timestamptz;
        const bool stamp_to = to == TypeId::timestamp || to == TypeId::timestamptz;
        const bool temporal = (from == TypeId::date && stamp_to) ||
                              (stamp_from && (stamp_to || to == TypeId::date || to == TypeId::time));
        return from == TypeId::unknown || from == to || (is_numeric_category(from) && is_numeric_category(to))
               || is_string(to) || (is_string(from) && is_string(to)) || temporal
               || (is_integer(from) && to == TypeId::oid) || (from == TypeId::oid && is_integer(to))
               || (is_bitstring(from) && is_bitstring(to));   // PB3
    };
    const TypeId from = e->type.id;
    // An array's: its elements' (array_coerce's; text[] to int[] none, as a
    // bytea[] parameter to tsvector[]).
    const bool ok = from == TypeId::array && to.id == TypeId::array ? assignable(e->type.elem, to.elem)
                                                                    : assignable(from, to.id);
    if (!ok) {
        // PostgreSQL's words and hint (Q-R30: a default's said "expression").
        return sql_error_detail_hint("42804", std::format("column \"{}\" is of type {} but {}expression is of type {}", col,
                                                          tname(unmodified(to)), is_default ? "default " : "", tname(e->type)),
                                     "", "You will need to rewrite or cast the expression.");
    }
    if (is_default && e->kind == BK::constant && e->type.id != TypeId::unknown && e->type.id != to.id) {
        auto c = mk(BK::cast, to);
        c->args.push_back(std::move(e));
        set_key(*c);
        return c;
    }
    if (e->kind == BK::constant && e->type.id != TypeId::unknown) {
        LOGOS_TRY(auto v, cast(e->val, to, pool_, true));
        return constant(v, to);
    }
    if (e->kind == BK::constant || (e->kind == BK::param && e->type.id == TypeId::unknown)) {
        // An untyped literal or parameter: the type's input, then the
        // assignment's length check. A parameter of a declared type (a
        // protocol's Parse) is converted by assignment as any expression.
        LOGOS_TRY(auto c, coerce(e, unmodified(to)));   // an array's elements' type kept
        if (c->kind == BK::constant && to.mod >= 0) {
            LOGOS_TRY(auto v, cast(c->val, to, pool_, true));
            return constant(v, to);
        }
        if (c->kind == BK::param && to.mod >= 0) {
            auto x = mk(BK::cast, to);
            x->flag = true;
            x->args.push_back(c);
            set_key(*x);
            return x;
        }
        return c;
    }
    if (e->type == to) {
        return e;
    }
    auto c = mk(BK::cast, to);
    c->flag = true;   // assignment
    c->args.push_back(std::move(e));
    set_key(*c);
    return c;
}

Expected<BExprP> Binder::boolean(BExprP e, std::string_view ctx, ast::Pos pos)
{
    if (e->type.id == TypeId::boolean) {
        return e;
    }
    if (is_unknown(e)) {
        return coerce(e, SqlType{TypeId::boolean});
    }
    auto msg = std::format("argument of {} must be type boolean, not type {}", ctx, tname(e->type));
    if (pos != ~ast::Pos{0}) return sql_error_at("42804", std::move(msg), pos);
    return sql_error("42804", std::move(msg));
}

// The common type of a list (CASE, COALESCE, IN, VALUES, UNION): PostgreSQL's
// select_common_type: unknowns become the others' type, or text.
Expected<std::vector<BExprP>> Binder::unify(std::vector<BExprP> es, std::string_view ctx, std::span<const uint32_t> pos)
{
    auto at = [&](size_t i, Unexpected u) -> Unexpected {
        if (i < pos.size() && pos[i]) return Unexpected(with_position(std::move(u.error()), pos[i]));
        return u;
    };
    SqlType t{TypeId::unknown};
    for (size_t ei = 0; ei < es.size(); ei++) {
        const auto& e = es[ei];
        if (is_unknown(e)) {
            continue;
        }
        if (t.id == TypeId::unknown) {
            t = e->type;
            continue;
        }
        auto c = result_common_type(t, e->type);
        if (!c && (t.id == TypeId::json || t.id == TypeId::jsonb) && (e->type.id == TypeId::json || e->type.id == TypeId::jsonb)) {
            // One category (PostgreSQL's U): the first type kept, the other's
            // coercion fails (Q-R23).
            return at(ei, sql_error("42846", std::format("{} could not convert type {} to {}", ctx == "CASE" ? std::string_view("CASE/WHEN") : ctx,
                                                         tname(e->type), tname(t))));
        }
        if (!c) {
            return at(ei, sql_error("42804", std::format("{} types {} and {} cannot be matched", ctx, tname(t), tname(e->type))));
        }
        if (c->id != t.id || t.mod != e->type.mod || c->elem != t.elem) {
            t = SqlType{c->id, c->id == t.id && t.mod == e->type.mod ? t.mod : -1, c->elem};
        }
    }
    if (t.id == TypeId::unknown) {
        t = SqlType{TypeId::text};
    }
    else if (t.mod >= 0 && unmodified(t).mod < 0 && std::ranges::any_of(es, [](const BExprP& e) { return is_unknown(e); })) {
        // PostgreSQL's select_common_typmod: a typmod only when every input
        // has it, an untyped literal has none (Q-R14: `coalesce(null::
        // varchar(1), 'abc')` was 'a').
        t.mod = -1;
    }
    for (auto& e: es) {
        LOGOS_TRY(e, coerce(e, t));
    }
    return es;
}

// R1 (docs/sql-fts-extensions-design.md): a pg_trgm function's name (bare or
// in the extension's schema) while the extension is on: its Fn and kind (0 no
// arguments, 1 one, 2 two giving float4, 3 two giving boolean); else Fn::none.
std::optional<std::pair<Fn, int>> Binder::trgm_function(std::string_view name) const
{
    static constexpr std::pair<std::string_view, std::pair<Fn, int>> Functions[] = {
        {"similarity", {Fn::trgm_similarity, 2}},
        {"word_similarity", {Fn::trgm_word_similarity, 2}},
        {"strict_word_similarity", {Fn::trgm_strict_word_similarity, 2}},
        {"similarity_dist", {Fn::trgm_similarity_dist, 2}},
        {"similarity_op", {Fn::trgm_similarity_op, 3}},
        {"word_similarity_op", {Fn::trgm_word_similarity_op, 3}},
        {"word_similarity_commutator_op", {Fn::trgm_word_similarity_commutator_op, 3}},
        {"word_similarity_dist_op", {Fn::trgm_word_similarity_dist_op, 2}},
        {"word_similarity_dist_commutator_op", {Fn::trgm_word_similarity_dist_commutator_op, 2}},
        {"strict_word_similarity_op", {Fn::trgm_strict_word_similarity_op, 3}},
        {"strict_word_similarity_commutator_op", {Fn::trgm_strict_word_similarity_commutator_op, 3}},
        {"strict_word_similarity_dist_op", {Fn::trgm_strict_word_similarity_dist_op, 2}},
        {"strict_word_similarity_dist_commutator_op", {Fn::trgm_strict_word_similarity_dist_commutator_op, 2}},
        {"show_limit", {Fn::trgm_show_limit, 0}},
        {"set_limit", {Fn::trgm_set_limit, 1}},
        {"show_trgm", {Fn::trgm_show, 1}},
    };
    std::string_view bare = name;
    std::string_view schema;
    if (const auto dot = name.find('.'); dot != std::string_view::npos) {
        schema = name.substr(0, dot);
        bare = name.substr(dot + 1);
    }
    for (const auto& [n, f]: Functions) {
        if (n != bare) continue;
        auto x = st_.extension("pg_trgm");
        if (!x) return std::nullopt;
        if (!schema.empty() ? st_.schema_name(x->schema) != schema : !trgm_on_path(x->schema)) return std::nullopt;
        if (used_exts) {
            const std::string_view args = f.second == 0 ? "" : f.first == Fn::trgm_set_limit ? "real" : f.second == 1 ? "text" : "text,text";
            used_exts->push_back(std::format("function {}({})", n, args));
        }
        return f;
    }
    return std::nullopt;
}

bool Binder::trgm_on_path(uint64_t schema) const
{
    return std::ranges::contains(st_.function_schema_oids(), schema);
}

// R1: pg_trgm's operators on text while the extension is on: their functions.
std::optional<Fn> Binder::trgm_operator(std::string_view op) const
{
    static constexpr std::pair<std::string_view, Fn> Operators[] = {
        {"%", Fn::trgm_similarity_op},
        {"<%", Fn::trgm_word_similarity_op},
        {"%>", Fn::trgm_word_similarity_commutator_op},
        {"<<%", Fn::trgm_strict_word_similarity_op},
        {"%>>", Fn::trgm_strict_word_similarity_commutator_op},
        {"<->", Fn::trgm_similarity_dist},
        {"<<->", Fn::trgm_word_similarity_dist_op},
        {"<->>", Fn::trgm_word_similarity_dist_commutator_op},
        {"<<<->", Fn::trgm_strict_word_similarity_dist_op},
        {"<->>>", Fn::trgm_strict_word_similarity_dist_commutator_op},
    };
    // OPERATOR(schema.op): the extension's schema; else by the search path.
    std::string_view bare = op, schema;
    if (const auto dot = op.rfind('.'); dot != std::string_view::npos) {
        schema = op.substr(0, dot);
        bare = op.substr(dot + 1);
    }
    for (const auto& [o, f]: Operators) {
        if (o != bare) continue;
        auto x = st_.extension("pg_trgm");
        if (!x) return std::nullopt;
        if (!schema.empty() ? st_.schema_name(x->schema) != schema : !trgm_on_path(x->schema)) return std::nullopt;
        if (used_exts) used_exts->push_back(std::format("operator {}(text,text)", o));
        return f;
    }
    return std::nullopt;
}

// ---- operators

Expected<BExprP> Binder::binop(std::string_view op, BExprP a, BExprP b)
{
    // N-R1: the operands' types as written, unknown included (PostgreSQL's
    // "operator does not exist: text % unknown").
    const SqlType a0 = a->type, b0 = b->type;
    {
        const auto textual = [](const BExprP& x) { return is_unknown(x) || is_string(x->type.id); };
        if (textual(a) && textual(b)) {
            if (const auto fo = trgm_operator(op)) {
                const Fn f = *fo;
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
                LOGOS_TRY(b, coerce(b, SqlType{TypeId::text}));
                const bool dist = f == Fn::trgm_similarity_dist || f == Fn::trgm_word_similarity_dist_op
                    || f == Fn::trgm_word_similarity_dist_commutator_op || f == Fn::trgm_strict_word_similarity_dist_op
                    || f == Fn::trgm_strict_word_similarity_dist_commutator_op;
                return call(f, dist ? SqlType{TypeId::float4} : SqlType{TypeId::boolean}, {a, b});
            }
        }
    }
    if (is_ts(a->type.id) || is_ts(b->type.id)
        || ((op == "@@" || op == "@@@") && (is_string(a->type.id) || is_unknown(a)) && (is_string(b->type.id) || is_unknown(b)))) {
        LOGOS_TRY(auto r, ts_binop(op, a, b));
        if (r) return r;
    }
    if (is_bitstring(a->type.id) || is_bitstring(b->type.id)) [[unlikely]] {
        LOGOS_TRY(auto r, bit_binop(op, a, b));
        if (r) return r;
    }
    if (op == "and" || op == "or") {
        LOGOS_TRY(a, boolean(a, op == "and" ? "AND" : "OR"));
        LOGOS_TRY(b, boolean(b, op == "and" ? "AND" : "OR"));
        return call(op == "and" ? Fn::and_ : Fn::or_, SqlType{TypeId::boolean}, {a, b});
    }
    if (a->type.id == TypeId::json || a->type.id == TypeId::jsonb || b->type.id == TypeId::json || b->type.id == TypeId::jsonb
        || ((op == "@?" || op == "@@") && is_unknown(a))) {
        LOGOS_TRY(auto r, json_binop(op, a, b));
        if (r) return r;
    }
    if (ranged(a->type) || ranged(b->type) || op == "-|-" || op == "&<" || op == "&>") return range_binop(op, a, b);
    if (a->type.id == TypeId::array || b->type.id == TypeId::array || op == "@>" || op == "<@" || op == "&&") {
        return array_binop(op, a, b);
    }
    if (op == "||" && (a->type.id == TypeId::bytea || b->type.id == TypeId::bytea)
        && (a->type.id == TypeId::bytea || is_unknown(a)) && (b->type.id == TypeId::bytea || is_unknown(b))) {
        LOGOS_TRY(a, coerce(a, SqlType{TypeId::bytea}));
        LOGOS_TRY(b, coerce(b, SqlType{TypeId::bytea}));
        return call(Fn::bytea_concat, SqlType{TypeId::bytea}, {a, b});
    }
    if (op == "~" || op == "~*" || op == "!~" || op == "!~*") {
        // POSIX regular expressions' matches (docs 6.6): text ~ text.
        if (!(is_string(a->type.id) || is_unknown(a)) || !(is_string(b->type.id) || is_unknown(b))) {
            return no_operator(op, a->type, b->type);
        }
        const auto width = a->type.id == TypeId::bpchar ? a->type.mod : -1;
        LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
        LOGOS_TRY(b, coerce(b, SqlType{TypeId::text}));
        // bpcharregexeq's: a char(n) with its padding (Q-R22).
        if (width >= 0) a = call(Fn::rpad, SqlType{TypeId::text}, {a, constant(Value::of_int(TypeId::int4, width), SqlType{TypeId::int4})});
        auto m = call(op.find('*') != std::string_view::npos ? Fn::regex_i : Fn::regex, SqlType{TypeId::boolean}, {a, b});
        if (op[0] == '!') return call(Fn::not_, SqlType{TypeId::boolean}, {m});
        return m;
    }
    if (op == "||") {
        const bool sa = is_string(a->type.id) || is_unknown(a);
        const bool sb = is_string(b->type.id) || is_unknown(b);
        if (!sa && !sb) {
            return no_operator(op, a->type, b->type);
        }
        // anynonarray || text: the other side's text.
        auto text = [&](BExprP e) -> Expected<BExprP> {
            if (e->type.id == TypeId::text) return e;
            if (is_unknown(e)) return coerce(e, SqlType{TypeId::text});
            // H-R10: a string type's collation kept (textcat over varchar's
            // RelabelType: varchar COLLATE "x" || text COLLATE "C" conflicts).
            if (is_string(e->type.id)) {
                SqlType t{TypeId::text};
                t.coll = e->type.coll;
                return coerce(e, t);
            }
            auto c = mk(BK::cast, SqlType{TypeId::text});
            c->args.push_back(e);
            set_key(*c);
            return c;
        };
        LOGOS_TRY(a, text(a));
        LOGOS_TRY(b, text(b));
        return call(Fn::concat, SqlType{TypeId::text}, {a, b});
    }

    // timestamp + unknown: the unknown an interval (no timestamp + timestamp);
    // date + unknown and time + unknown: not unique, as PostgreSQL's.
    if (op == "+" && is_unknown(a) != is_unknown(b)) {
        const TypeId known = is_unknown(a) ? b->type.id : a->type.id;
        if (known == TypeId::timestamp || known == TypeId::timestamptz) {
            if (is_unknown(a)) {
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::interval}));
            }
            else {
                LOGOS_TRY(b, coerce(b, SqlType{TypeId::interval}));
            }
        }
        else if (known == TypeId::date || known == TypeId::time) {
            return sql_error("42725", std::format("operator is not unique: {} + {}", tname(a->type), tname(b->type)));
        }
    }

    if ((unordered(a->type) || unordered(b->type)) &&
        (op == "=" || op == "<>" || op == "<" || op == "<=" || op == ">" || op == ">=")) {
        return no_operator(op, a->type, b->type);
    }

    // An unknown takes the other side's type.
    if (is_unknown(a) && is_unknown(b)) {
        if (op == "=" || op == "<>" || op == "<" || op == "<=" || op == ">" || op == ">=") {
            LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
            LOGOS_TRY(b, coerce(b, SqlType{TypeId::text}));
        }
        else {
            return sql_error_detail_hint("42725", std::format("operator is not unique: unknown {} unknown", op),
                                         "Could not choose a best candidate operator.", "You might need to add explicit type casts.");
        }
    }
    else if (is_unknown(a)) {
        LOGOS_TRY(a, coerce(a, b->type.id == TypeId::bpchar ? SqlType{TypeId::bpchar} : unmodified(b->type)));
    }
    else if (is_unknown(b)) {
        LOGOS_TRY(b, coerce(b, a->type.id == TypeId::bpchar ? SqlType{TypeId::bpchar} : unmodified(a->type)));
    }

    static const std::pair<std::string_view, Fn> cmps[] = {
        {"=", Fn::eq}, {"<>", Fn::ne}, {"<", Fn::lt}, {"<=", Fn::le}, {">", Fn::gt}, {">=", Fn::ge}};
    for (auto [name, fn]: cmps) {
        if (op == name) {
            if (a->type.id == TypeId::record && b->type.id == TypeId::record && a->type.mod >= 0 && b->type.mod >= 0) {
                // record_eq's and record_cmp's checks, made where both shapes
                // are known (Q-R28: a whole row and a ROW() of other shapes compared).
                const auto fa = record_shape_fields(a->type.mod);
                const auto fb = record_shape_fields(b->type.mod);
                if (fa.size() != fb.size()) {
                    return sql_error("42804", "cannot compare record types with different numbers of columns");
                }
                for (size_t i = 0; i < fa.size(); i++) {
                    if (fa[i].type.id != fb[i].type.id && fa[i].type.id != TypeId::unknown && fb[i].type.id != TypeId::unknown) {
                        return sql_error("42804", std::format("cannot compare dissimilar column types {} and {} at record column {}",
                                                              tname(SqlType{fa[i].type.id}), tname(SqlType{fb[i].type.id}), i + 1));
                    }
                }
            }
            if (a->type.id == TypeId::enum_ || b->type.id == TypeId::enum_) {
                // G3a: an enum's comparison is with its own type's values only (enum_eq, ...).
                if (a->type.id != b->type.id || enum_desc(a->type.mod).oid != enum_desc(b->type.mod).oid) {
                    return no_operator(op, a->type, b->type);
                }
                return call(fn, SqlType{TypeId::boolean}, {a, b});
            }
            auto t = compare_type(a->type.id, b->type.id);
            if (!t) {
                return no_operator(op, a->type, b->type);
            }
            if (*t == TypeId::bpchar && a->type.id == b->type.id) {
                // char(n) = char(m): their own comparison, pads ignored.
                return call(fn, SqlType{TypeId::boolean}, {a, b});
            }
            LOGOS_TRY(a, coerce(a, SqlType{*t}));
            LOGOS_TRY(b, coerce(b, SqlType{*t}));
            return call(fn, SqlType{TypeId::boolean}, {a, b});
        }
    }

    // Dates, times, timestamps and intervals (R5): PostgreSQL's operators.
    if (op == "+" || op == "-" || op == "*" || op == "/") {
        const TypeId ta = a->type.id, tb = b->type.id;
        const bool ia = ta == TypeId::interval, ib = tb == TypeId::interval;
        if (ia || ib || is_datetime(ta) || is_datetime(tb)) {
            auto two = [&](Fn fn, TypeId rt, BExprP x, BExprP y) -> Expected<BExprP> {
                return call(fn, SqlType{rt}, {std::move(x), std::move(y)});
            };
            auto ts_of = [&](BExprP x) -> Expected<BExprP> {
                if (x->type.id == TypeId::date) return coerce(x, SqlType{TypeId::timestamp});
                return x;
            };
            auto stamp = [](TypeId t) { return t == TypeId::date || t == TypeId::timestamp || t == TypeId::timestamptz; };
            auto small_int = [](TypeId t) { return t == TypeId::int2 || t == TypeId::int4; };
            if (op == "+") {
                if (ta == TypeId::date && small_int(tb)) {
                    LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
                    return two(Fn::date_pli, TypeId::date, a, b);
                }
                if (tb == TypeId::date && small_int(ta)) {
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::int4}));
                    return two(Fn::date_pli, TypeId::date, b, a);
                }
                if (stamp(ta) && ib) {
                    LOGOS_TRY(auto x, ts_of(a));
                    const TypeId rt = x->type.id;
                    return two(Fn::ts_pl_iv, rt, x, b);
                }
                if (stamp(tb) && ia) {
                    LOGOS_TRY(auto x, ts_of(b));
                    const TypeId rt = x->type.id;
                    return two(Fn::ts_pl_iv, rt, x, a);
                }
                if (ta == TypeId::date && tb == TypeId::time) return two(Fn::date_pl_time, TypeId::timestamp, a, b);
                if (tb == TypeId::date && ta == TypeId::time) return two(Fn::date_pl_time, TypeId::timestamp, b, a);
                if (ta == TypeId::time && ib) return two(Fn::time_pl_iv, TypeId::time, a, b);
                if (tb == TypeId::time && ia) return two(Fn::time_pl_iv, TypeId::time, b, a);
                if (ia && ib) return two(Fn::iv_pl, TypeId::interval, a, b);
            }
            else if (op == "-") {
                if (ta == TypeId::date && tb == TypeId::date) return two(Fn::date_mi, TypeId::int4, a, b);
                if (ta == TypeId::date && small_int(tb)) {
                    LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
                    return two(Fn::date_mii, TypeId::date, a, b);
                }
                if (stamp(ta) && ib) {
                    LOGOS_TRY(auto x, ts_of(a));
                    const TypeId rt = x->type.id;
                    return two(Fn::ts_mi_iv, rt, x, b);
                }
                if (auto c = datetime_common(ta, tb)) {
                    LOGOS_TRY(a, coerce(a, SqlType{*c == TypeId::date ? TypeId::timestamp : *c}));
                    LOGOS_TRY(b, coerce(b, SqlType{*c == TypeId::date ? TypeId::timestamp : *c}));
                    return two(Fn::ts_mi, TypeId::interval, a, b);
                }
                if (ta == TypeId::time && tb == TypeId::time) return two(Fn::time_mi, TypeId::interval, a, b);
                if (ta == TypeId::time && ib) return two(Fn::time_mi_iv, TypeId::time, a, b);
                if (ia && ib) return two(Fn::iv_mi, TypeId::interval, a, b);
            }
            else if (op == "*") {
                if (ia && is_numeric_category(tb)) {
                    LOGOS_TRY(b, coerce(b, SqlType{TypeId::float8}));
                    return two(Fn::iv_mul, TypeId::interval, a, b);
                }
                if (ib && is_numeric_category(ta)) {
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::float8}));
                    return two(Fn::iv_mul, TypeId::interval, b, a);
                }
            }
            else if (ia && is_numeric_category(tb)) {
                LOGOS_TRY(b, coerce(b, SqlType{TypeId::float8}));
                return two(Fn::iv_div, TypeId::interval, a, b);
            }
            return no_operator(op, a->type, b->type);
        }
    }

    if (op == "&" || op == "|" || op == "#" || op == "<<" || op == ">>") {
        // Integers' bitwise operators: the operands' common integer type; a
        // shift's count an int4, the result the left side's type.
        const bool shift = op == "<<" || op == ">>";
        if (is_unknown(a)) {
            LOGOS_TRY(a, coerce(a, SqlType{shift || !is_integer(b->type.id) ? TypeId::int4 : b->type.id}));
        }
        if (is_unknown(b)) {
            LOGOS_TRY(b, coerce(b, SqlType{shift || !is_integer(a->type.id) ? TypeId::int4 : a->type.id}));
        }
        if (!is_integer(a->type.id) || !is_integer(b->type.id)) {
            return no_operator(op, a->type, b->type);
        }
        if (shift) {
            // int4's count only: int8 does not cast to it implicitly (Q-R34).
            if (b->type.id == TypeId::int8) return no_operator(op, a->type, b->type);
            LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
            const SqlType ta = a->type;
            return call(op == "<<" ? Fn::bit_shl : Fn::bit_shr, ta, {a, b});
        }
        const SqlType t{a->type.id == TypeId::int8 || b->type.id == TypeId::int8 ? TypeId::int8
                        : a->type.id == TypeId::int4 || b->type.id == TypeId::int4 ? TypeId::int4 : TypeId::int2};
        LOGOS_TRY(a, coerce(a, t));
        LOGOS_TRY(b, coerce(b, t));
        return call(op == "&" ? Fn::bit_and : op == "|" ? Fn::bit_or : Fn::bit_xor, t, {a, b});
    }

    static const std::pair<std::string_view, Fn> ariths[] = {
        {"+", Fn::add}, {"-", Fn::sub}, {"*", Fn::mul}, {"/", Fn::div}, {"%", Fn::mod}, {"^", Fn::pow}};
    for (auto [name, fn]: ariths) {
        if (op == name) {
            auto t = arith_type(a->type.id, b->type.id);
            if (!t) {
                return no_operator(op, a0, b0);
            }
            if (fn == Fn::pow) {
                t = *t == TypeId::numeric ? TypeId::numeric : TypeId::float8;
            }
            if (fn == Fn::mod && is_float(*t)) {
                return no_operator(op, SqlType{*t}, SqlType{*t});
            }
            LOGOS_TRY(a, coerce(a, SqlType{*t}));
            LOGOS_TRY(b, coerce(b, SqlType{*t}));
            return call(fn, SqlType{*t}, {a, b});
        }
    }
    return sql_error_detail_hint("42883", std::format("operator does not exist: {} {} {}", tname(a0), op, tname(b0)), NoOperatorDetail, NoOperatorHint);
}

// ---- names

Expected<BExprP> Binder::resolve(const std::string& qual, const std::string& name, Scope& s, Pos pos)
{
    // PL/pgSQL's variable_conflict (plpgsql_post_column_ref): use_variable
    // takes the variable first; error refuses a name both (42702).
    if (const ParamScope* ps = st_.param_scope; ps && ps->conflict != 'c' && !ps->vars.empty()) {
        if (auto f = ps->find(qual, name)) {
            if (ps->conflict == 'e') {
                st_.param_scope = nullptr;
                auto col = resolve(qual, name, s, pos);
                st_.param_scope = ps;
                if (col && (*col)->kind != BK::param) {
                    const std::string shown = qual.empty() ? name : qual + "." + name;
                    return sql_error_detail("42702", std::format("column reference \"{}\" is ambiguous", shown),
                                            "It could refer to either a PL/pgSQL variable or a table column.");
                }
            }
            const size_t i = size_t(f->first);
            if (params_.size() <= i) params_.resize(i + 1);
            if (params_[i].id == TypeId::unknown) params_[i] = f->second;
            auto p = mk(BK::param, params_[i]);
            p->index = int(i);
            set_key(*p);
            return p;
        }
    }
    int found_rel = -1, found_col = -1, matches = 0;
    bool qual_seen = false;
    for (size_t r = 0; r < s.rels.size(); r++) {
        const auto& rel = s.rels[r];
        if (!qual.empty()) {
            if (!qual_matches(rel, qual)) continue;
            qual_seen = true;
        }
        for (size_t c = 0; c < rel.cols.size(); c++) {
            if (rel.cols[c] == name && (qual.empty() ? !rel.hidden[c] : true)) {
                if (matches == 0) {
                    found_rel = int(r);
                    found_col = int(c);
                }
                matches++;
            }
        }
    }
    if (matches > 1) {
        return sql_error("42702", std::format("column reference \"{}\" is ambiguous", qual.empty() ? name : qual + "." + name));
    }
    if (matches == 1) {
        const auto& rel = s.rels[size_t(found_rel)];
        rel.mark(size_t(found_col));
        if (view_text && !view_depth_ && pos && view_text->table_oid && rel.table_oid == view_text->table_oid && name == view_text->col) {
            view_text->col_refs.insert(uint32_t(pos));
        }
        if (!rel.exprs.empty()) return rel.exprs[size_t(found_col)];
        return colref(rel.offset + found_col, rel.types[size_t(found_col)], rel.alias + "." + name);
    }
    if (name == "tableoid") {
        // PostgreSQL's system column: the OID of the relation a row is in.
        int hit = -1, n = 0;
        for (size_t r = 0; r < s.rels.size(); r++) {
            const auto& rel = s.rels[r];
            if ((rel.table_oid || !rel.ext_key.empty()) && (qual.empty() || qual_matches(rel, qual))) {
                if (n++ == 0) hit = int(r);
            }
        }
        if (n == 1 || (n > 1 && !qual.empty())) {
            const auto& rel = s.rels[size_t(hit)];
            uint32_t oid = rel.table_oid;
            if (!oid) {
                for (const auto& r: relation_refs(st_)) {
                    if (rel_key(r.schema, r.name) == rel.ext_key) oid = uint32_t(r.oid);
                }
            }
            // P1b: a partitioned table's row is in its leaf partition.
            // (P1c1: a partition written to, its row's columns the view's
            // expressions over the table's.)
            if (auto rid = oid ? st_.rid_of_pg_oid(oid) : std::nullopt; rid) {
                LOGOS_TRY(auto tree, partition_tree(st_, *rid));
                const bool in = tree && (rel.exprs.empty() ? tree->nodes.contains(*rid) : tree->nodes.contains(*rid) || tree->parent.contains(*rid));
                if (in) {
                    auto root = st_.table(tree->root->key);
                    if (root && root->cols.size() == rel.cols.size() && (rel.exprs.empty() || rel.exprs.size() == rel.cols.size())) {
                        std::vector<BExprP> args{constant(Value::of_int(TypeId::oid, oid), SqlType{TypeId::oid}),
                                                 constant(Value::of_int(TypeId::int4, 3), SqlType{TypeId::int4})};
                        for (size_t c = 0; c < rel.cols.size(); c++) {
                            rel.mark(c);
                            args.push_back(rel.exprs.empty() ? colref(rel.offset + int(c), rel.types[c], rel.alias + "." + rel.cols[c]) : rel.exprs[c]);
                        }
                        return call(Fn::partition_info, SqlType{TypeId::oid}, std::move(args));
                    }
                }
            }
            return constant(Value::of_int(TypeId::oid, oid), SqlType{TypeId::oid});
        }
    }
    if (!qual.empty() && qual_seen) {
        return sql_error("42703", std::format("column {}.{} does not exist", qual, name));
    }
    if (qual.empty()) {
        // PostgreSQL's whole-row reference: a FROM item's name not a column's is
        // its row, a record of its columns by their names.
        for (const auto& rel: s.rels) {
            if (!qual_matches(rel, name)) continue;
            if (rel.scalar) {
                rel.mark(0);
                return colref(rel.offset, rel.types[0], rel.alias + "." + rel.cols[0]);
            }
            std::vector<RecordField> fields;
            std::vector<BExprP> xs;
            // Every column of its own, a USING copy hidden from bare names too.
            for (size_t c = 0; c < rel.cols.size(); c++) {
                rel.mark(c);
                fields.push_back(RecordField{rel.cols[c], rel.types[c]});
                xs.push_back(rel.exprs.empty() ? colref(rel.offset + int(c), rel.types[c], rel.alias + "." + rel.cols[c]) : rel.exprs[c]);
            }
            const SqlType rt{TypeId::record, record_shape(fields)};
            auto rec = call(Fn::record_ctor, rt, std::move(xs));
            if (!rel.nullable) return rec;
            // A null-extended row's is NULL (PostgreSQL's): its NOT NULL column
            // null, or with none every column null (F76: a table's own row of
            // nulls reads NULL there too).
            auto test = mk(BK::is_null, SqlType{TypeId::boolean});
            if (!rel.not_null.empty()) {
                const int c = rel.not_null[0];
                test->args.push_back(colref(rel.offset + c, rel.types[size_t(c)], rel.alias + "." + rel.cols[size_t(c)]));
            }
            else {
                test->args.push_back(rec);
            }
            set_key(*test);
            auto c = mk(BK::case_, rt);
            c->args.push_back(test);
            c->args.push_back(constant(Value::null_of(TypeId::record), rt));
            c->else_ = rec;
            set_key(*c);
            return c;
        }
    }
    if (s.parent) {
        auto r = resolve(qual, name, *s.parent, pos);
        if (!r) {
            return r;
        }
        if ((*r)->kind == BK::param) return r;   // a function's parameter: no row's
        auto& corr = *s.corr;
        size_t idx = 0;
        for (; idx < corr.size(); idx++) {
            if (corr[idx]->key == (*r)->key) break;
        }
        if (idx == corr.size()) {
            corr.push_back(*r);
        }
        auto o = mk(BK::outer, (*r)->type);
        o->index = int(idx);
        o->name = (*r)->name;
        set_key(*o);
        return o;
    }
    // A function body's parameter by its name (after the columns).
    if (const ParamScope* ps = st_.param_scope) {
        if (auto f = ps->find(qual, name)) {
            const size_t i = size_t(f->first);
            if (params_.size() <= i) params_.resize(i + 1);
            if (params_[i].id == TypeId::unknown) params_[i] = f->second;
            auto p = mk(BK::param, params_[i]);
            p->index = int(i);
            set_key(*p);
            return p;
        }
        // A composite parameter's field: r.a (PostgreSQL's sql_fn_post_column_ref).
        if (!qual.empty()) {
            if (auto f = ps->find("", qual); f && f->second.id == TypeId::record) {
                const size_t i = size_t(f->first);
                if (params_.size() <= i) params_.resize(i + 1);
                if (params_[i].id == TypeId::unknown) params_[i] = f->second;
                auto p = mk(BK::param, params_[i]);
                p->index = int(i);
                set_key(*p);
                const auto fields = record_shape_fields(p->type.mod);
                for (size_t j = 0; j < fields.size(); j++) {
                    if (fields[j].name == name) {
                        auto r = call(Fn::record_field, fields[j].type,
                                      {p, constant(Value::of_int(TypeId::int4, int64_t(j)), SqlType{TypeId::int4})});
                        r->name = std::string(name);
                        return r;
                    }
                }
                // PL/pgSQL's record variable (plpgsql_post_column_ref): its errors.
                if (!ps->vars.empty()) {
                    // Not placed: PostgreSQL's come from the variable's evaluation.
                    if (fields.empty()) {
                        return Unexpected(unplaced(sql_error_detail("55000", std::format("record \"{}\" is not assigned yet", qual),
                                                                    "The tuple structure of a not-yet-assigned record is indeterminate.").error()));
                    }
                    return Unexpected(unplaced(sql_error("42703", std::format("record \"{}\" has no field \"{}\"", qual, name)).error()));
                }
            }
        }
    }
    if (!qual.empty()) return missing_rte(qual, s);
    return sql_error("42703", std::format("column \"{}\" does not exist", name));
}

void Binder::note_target(const std::string& name, const std::string& alias, std::string key)
{
    SeenRel x;
    x.ref = alias.empty() ? name : alias;
    x.aliased = !alias.empty();
    x.key = std::move(key);
    x.target = true;
    x.depth = depth_;
    seen_.push_back(std::move(x));
}

// PostgreSQL's errorMissingRTE (and check_lateral_ref_ok's for a DML
// target): a qualifier that names no visible FROM item, but one of the levels
// has an item of that name or of the relation the name finds.
Unexpected Binder::missing_rte(const std::string& qual, const Scope& s) const
{
    const std::string rel_key = qual.find('.') == std::string::npos ? st_.resolve("", qual) : std::string{};
    const SeenRel* hit = nullptr;
    for (int d = depth_; d >= 0 && !hit; d--) {
        for (const auto& x: seen_) {
            if (x.depth == d && (x.ref == qual || (!rel_key.empty() && x.key == rel_key))) {
                hit = &x;
                break;
            }
        }
    }
    const std::string m = std::format("invalid reference to FROM-clause entry for table \"{}\"", qual);
    if (!hit) return sql_error("42P01", std::format("missing FROM-clause entry for table \"{}\"", qual));
    if (hit->aliased && hit->ref != qual) {
        for (const Scope* p = &s; p; p = p->parent) {
            for (const auto& r: p->rels) {
                if (r.alias == hit->ref) {
                    return sql_error_detail_hint("42P01", m, "", std::format("Perhaps you meant to reference the table alias \"{}\".", hit->ref));
                }
            }
        }
    }
    const std::string there = std::format("There is an entry for table \"{}\", but it cannot be referenced from this part of the query.", hit->ref);
    if (hit->target && lateral_) return sql_error_detail_hint("42P10", m, "", there);
    const bool lateral_hint = !hit->target && !from_sub_.empty() && hit->depth == from_sub_.back() && depth_ == hit->depth + 1;
    return sql_error_detail_hint("42P01", m, there, lateral_hint ? "To reference that table, you must mark this subquery with LATERAL." : "");
}

Expected<ast::ExprP> Binder::row_stars(const Expr& row, Scope& s)
{
    auto r = std::make_shared<Expr>(row);
    if (std::ranges::none_of(row.args, [](const ast::ExprP& a) { return a->kind == EK::column && a->star; })) return r;
    r->args.clear();
    for (const auto& a: row.args) {
        if (!(a->kind == EK::column && a->star)) {
            r->args.push_back(a);
            continue;
        }
        LOGOS_TRY(auto x, expr(*a, s));
        if (x->type.id != TypeId::record || x->type.mod < 0) {
            r->args.push_back(a);
            continue;
        }
        for (const auto& f: record_shape_fields(x->type.mod)) {
            auto whole = std::make_shared<Expr>(*a);
            auto fe = std::make_shared<Expr>();
            fe->kind = EK::field;
            fe->pos = a->pos;
            fe->text = f.name;
            fe->args.push_back(whole);
            r->args.push_back(fe);
        }
    }
    return r;
}

Expected<BExprP> Binder::column(const Expr& e, Scope& s)
{
    // x.*: x's whole row (a FROM item's, a record variable's).
    if (e.star) {
        auto r = resolve("", e.text, s, e.pos);
        if (r && (*r)->type.id != TypeId::record && !(*r)->name.empty() && (*r)->kind == BK::column) {
            return missing_rte(e.text, s);
        }
        if (!r && sqlstate(r.error()) == "42703") return missing_rte(e.text, s);
        return r;
    }
    return resolve(e.qual, e.text, s, e.pos);
}

// ---- expressions

Expected<ast::ExprP> row_compare(const std::string& op, const Expr& a, const Expr& b);

Expected<BExprP> Binder::expr(const Expr& e, Scope& s)
{
    if (stack_too_deep()) [[unlikely]] return stack_depth_error();
    auto r = expr_body(e, s);
    if (r && *r) {
        // G15: its collation from its inputs'; explicit ones that differ fail.
        if (derive_coll(**r)) set_key(**r);
        if (!(*r)->coll_pos && (*r)->coll_how != CollConflict) (*r)->coll_pos = e.pos;   // where it comes from
        if ((*r)->coll_how == CollClash) [[unlikely]] {
            return Unexpected(with_position(sql_error("42P21", std::format("collation mismatch between explicit collations \"{}\" and \"{}\"",
                                                                            collation_desc((*r)->coll_a).name,
                                                                            collation_desc((*r)->coll_b).name)).error(),
                                            (*r)->coll_pos2 ? (*r)->coll_pos2 : e.pos));
        }
    }
    if (r && e.kind == EK::literal && e.lit == Lit::string && e.pos) {
        literal_pos_[r->get()] = {*r, e.pos};   // an untyped literal's input error points at it
    }
    if (!r && e.pos && !view_depth_) [[unlikely]] {
        return Unexpected(with_position(std::move(r.error()), e.pos));
    }
    return r;
}

Expected<BExprP> Binder::expr_body(const Expr& e, Scope& s)
{
    switch (e.kind) {
        case EK::default_: return sql_error("42601", "DEFAULT is not allowed in this context");
        case EK::json_ctor: return json_ctor(e, s);
        case EK::is_json: return is_json(e, s);
        case EK::literal: {
            switch (e.lit) {
                case Lit::null: return constant(Value::null_of(TypeId::unknown), SqlType{});
                case Lit::boolean: return constant(Value::of_bool(e.text == "true"), SqlType{TypeId::boolean});
                case Lit::string: {
                    Value v = Value::of_text(TypeId::unknown, pool_.keep(e.text));
                    return constant(v, SqlType{});
                }
                case Lit::integer: {
                    // process_integer_literal's: int4, int8, else numeric
                    // (0x, 0o, 0b and underscores as numeric_in reads them).
                    std::string digits;
                    int base = 10;
                    std::string_view t = e.text;
                    if (!t.empty() && t[0] == '-') {
                        digits.push_back('-');
                        t.remove_prefix(1);
                    }
                    if (t.size() > 2 && t[0] == '0' && std::strchr("xXoObB", t[1])) {
                        base = (t[1] == 'x' || t[1] == 'X') ? 16 : (t[1] == 'o' || t[1] == 'O') ? 8 : 2;
                        t.remove_prefix(2);
                    }
                    for (char c: t) {
                        if (c != '_') digits.push_back(c);
                    }
                    errno = 0;
                    char* end{};
                    const long long x = std::strtoll(digits.c_str(), &end, base);
                    if (errno == 0 && *end == 0) {
                        if (x >= std::numeric_limits<int32_t>::min() && x <= std::numeric_limits<int32_t>::max()) {
                            return constant(Value::of_int(TypeId::int4, x), SqlType{TypeId::int4});
                        }
                        return constant(Value::of_int(TypeId::int8, x), SqlType{TypeId::int8});
                    }
                    [[fallthrough]];
                }
                case Lit::decimal: {
                    // PostgreSQL's: a numeric of its digits, however many
                    // (docs/sql-numeric-design.md).
                    LOGOS_TRY(auto n, Numeric::parse(e.text, pool_));
                    return constant(Value::of_numeric(n), SqlType{TypeId::numeric});
                }
                case Lit::bitstr: {
                    // PB3: a bit string constant: bit of its length (typmod -1).
                    auto v = parse_value(e.text, SqlType{TypeId::bit}, pool_);
                    if (!v) return Unexpected(with_position(std::move(v.error()), uint32_t(e.pos)));
                    return constant(*v, SqlType{TypeId::bit});
                }
            }
            break;
        }
        case EK::column: return column(e, s);
        case EK::param: {
            const size_t i = size_t(e.param - 1);
            // A function body's: its parameters only (docs/sql-functions-design.md).
            if (st_.param_scope && i >= st_.param_scope->names.size()) {
                return sql_error_at("42P02", std::format("there is no parameter ${}", e.param), uint32_t(e.pos));
            }
            if (params_.size() <= i) {
                params_.resize(i + 1);
            }
            auto p = mk(BK::param, params_[i]);
            p->index = int(i);
            set_key(*p);
            return p;
        }
        case EK::unary: {
            LOGOS_TRY(auto a, expr(*e.args[0], s));
            if (e.op == "not") {
                LOGOS_TRY(a, boolean(a, "NOT"));
                return call(Fn::not_, SqlType{TypeId::boolean}, {a});
            }
            if (e.op == "~") {
                if (is_bitstring(a->type.id)) return bit_call_expr(varbit::Op::not_, {a});   // PB3: bitnot
                if (is_unknown(a)) {
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::int4}));
                }
                if (!is_integer(a->type.id)) {
                    return sql_error_detail_hint("42883", std::format("operator does not exist: {} {}", e.op, tname(a->type)), NoOperatorDetail, NoOperatorHint);
                }
                const SqlType ta = a->type;
                return call(Fn::bit_not, ta, {a});
            }
            if (e.op == "!!") {
                // FTS1: tsquery_not
                if (is_unknown(a)) {
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::tsquery}));
                }
                const int sig = tsearch::operator_signature("!!", a->type.id, TypeId::unknown);
                if (sig < 0) {
                    return sql_error_detail_hint("42883", std::format("operator does not exist: {} {}", e.op, tname(a->type)), NoOperatorDetail, NoOperatorHint);
                }
                return ts_call_expr(sig, {a});
            }
            if (e.op != "-" && e.op != "+") {
                return sql_error_detail_hint("42883", std::format("operator does not exist: {} {}", e.op, tname(a->type)), NoOperatorDetail, NoOperatorHint);
            }
            if (is_unknown(a)) {
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::numeric}));
            }
            if (a->type.id == TypeId::interval) {
                if (e.op == "+") return a;
                return call(Fn::iv_neg, a->type, {a});
            }
            if (!is_numeric_category(a->type.id)) {
                return sql_error_detail_hint("42883", std::format("operator does not exist: {} {}", e.op, tname(a->type)), NoOperatorDetail, NoOperatorHint);
            }
            if (e.op == "+") {
                return a;
            }
            return call(Fn::neg, unmodified(a->type), {a});   // an operator's result has no typmod
        }
        case EK::binary: {
            if (e.args[0]->kind == EK::row && e.args[1]->kind == EK::row) {
                LOGOS_TRY(auto l, row_stars(*e.args[0], s));
                LOGOS_TRY(auto r, row_stars(*e.args[1], s));
                LOGOS_TRY(auto x, row_compare(e.op, *l, *r));
                return expr(*x, s);
            }
            if (e.args[0]->kind == EK::row || e.args[1]->kind == EK::row) {
                // A row constructor against a subquery: the row's items with its
                // columns (PostgreSQL's ROWCOMPARE_SUBLINK); against another
                // value (a record column, NULL, ...): records compared, as
                // record_eq and its kin (Q-R28: both were refused).
                // (A subquery on the left is a scalar one, as in gram.y.)
                if (e.args[0]->kind == EK::row && e.args[1]->kind == EK::subquery) return row_subquery(e, true, s);
            }
            LOGOS_TRY(auto a, expr(*e.args[0], s));
            LOGOS_TRY(auto b, expr(*e.args[1], s));
            return binop(e.op, a, b);
        }
        case EK::row: {
            // A record (P2): its fields f1, f2, ... as PostgreSQL names them.
            std::vector<BExprP> xs;
            std::vector<RecordField> fs;
            for (const auto& a: e.args) {
                LOGOS_TRY(auto x, expr(*a, s));
                if (is_unknown(x)) {
                    LOGOS_TRY(x, coerce(x, SqlType{TypeId::text}));
                }
                if (a->kind == EK::column && a->star && x->type.id == TypeId::record && x->type.mod >= 0) {
                    // ROW(x.*): x's fields (PostgreSQL's expansion of the star).
                    const auto fields = record_shape_fields(x->type.mod);
                    for (size_t i = 0; i < fields.size(); i++) {
                        fs.push_back({std::format("f{}", fs.size() + 1), fields[i].type});
                        if (x->kind == BK::call && x->fn == Fn::record_ctor && x->args.size() == fields.size()) {
                            xs.push_back(x->args[i]);
                        }
                        else {
                            xs.push_back(call(Fn::record_field, fields[i].type,
                                              {x, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4})}));
                        }
                    }
                    continue;
                }
                fs.push_back({std::format("f{}", fs.size() + 1), x->type});
                xs.push_back(std::move(x));
            }
            return call(Fn::record_ctor, SqlType{TypeId::record, record_shape(fs)}, std::move(xs));
        }
        case EK::field: {
            LOGOS_TRY(auto a, expr(*e.args[0], s));
            if (a->type.id != TypeId::record) {
                return sql_error("42809", std::format("column notation .{} applied to type {}, which is not a composite type",
                                                      e.text, tname(a->type)));
            }
            const auto fields = record_shape_fields(a->type.mod);
            for (size_t i = 0; i < fields.size(); i++) {
                if (fields[i].name == e.text) {
                    auto r = call(Fn::record_field, fields[i].type,
                                  {a, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4})});
                    r->name = e.text;
                    return r;
                }
            }
            if (const auto* n = record_shape_name(a->type.mod)) {
                return sql_error("42703", std::format("column \"{}\" not found in data type {}", e.text, n->name));
            }
            return sql_error("42703", std::format("could not identify column \"{}\" in record data type", e.text));
        }
        case EK::func: return func(e, s);
        case EK::case_: {
            std::vector<BExprP> conds, results;
            BExprP operand;
            if (e.args[0]) {
                LOGOS_TRY(operand, expr(*e.args[0], s));
            }
            for (size_t i = 1; i + 1 < e.args.size(); i += 2) {
                LOGOS_TRY(auto w, expr(*e.args[i], s));
                if (operand) {
                    // H-R10: the operand as a CaseTestExpr, its collation implicit
                    // (CASE x COLLATE "C" WHEN y COLLATE "POSIX": POSIX's, no clash).
                    BExprP test = operand;
                    if (operand->coll_how == CollExplicit) {
                        auto t = std::make_shared<BExpr>(*operand);
                        t->coll_how = 0;
                        test = std::move(t);
                    }
                    LOGOS_TRY(w, binop("=", test, w));
                }
                else {
                    LOGOS_TRY(w, boolean(w, "CASE/WHEN"));
                }
                conds.push_back(w);
                LOGOS_TRY(auto t, expr(*e.args[i + 1], s));
                results.push_back(t);
            }
            if (e.else_) {
                LOGOS_TRY(auto el, expr(*e.else_, s));
                results.push_back(el);
            }
            // PostgreSQL's transformCaseExpr puts the ELSE first: its type is
            // select_common_type's first (Q-R23: the messages' order).
            std::vector<uint32_t> rpos;
            if (e.else_) rpos.push_back(uint32_t(e.else_->pos));
            for (size_t i = 1; i + 1 < e.args.size(); i += 2) rpos.push_back(uint32_t(e.args[i + 1]->pos));
            if (e.else_) std::rotate(results.begin(), results.end() - 1, results.end());
            LOGOS_TRY(results, unify(std::move(results), "CASE", rpos));
            if (e.else_) std::rotate(results.begin(), results.begin() + 1, results.end());
            auto c = mk(BK::case_, results[0]->type);
            for (size_t i = 0; i < conds.size(); i++) {
                c->args.push_back(conds[i]);
                c->args.push_back(results[i]);
            }
            if (e.else_) {
                c->else_ = results.back();
            }
            set_key(*c);
            return c;
        }
        case EK::cast: {
            if (e.type.name.ends_with("[]") && !domain_named(e.type, &st_)) {
                // H-R3: a cast to an array of a domain: to its base's array,
                // then each element checked.
                TypeName et = e.type;
                std::string dims;
                while (et.name.ends_with("[]")) {
                    et.name.resize(et.name.size() - 2);
                    dims += "[]";
                }
                if (auto d = domain_named(et, &st_)) {
                    auto base = d;
                    while (base->parent) {
                        auto p = st_.user_type_by_rid(base->parent);
                        if (!p) break;
                        base = p;
                    }
                    Expr inner = e;
                    inner.type = base->base_name;
                    inner.type.name += dims;
                    inner.type.pos = e.type.pos;
                    LOGOS_TRY(auto v, expr(inner, s));
                    if (e.args[0]->kind == EK::literal && e.args[0]->lit == Lit::string) {
                        LOGOS_TRY_VOID(literal_domain_check(v, d->oid, true, e.args[0]->pos));
                    }
                    return domain_checked(std::move(v), *d, 1);
                }
            }
            if (auto d = domain_named(e.type, &st_)) {
                // G3b: a cast to a domain: to its base type, then its
                // constraints and its base domains' checked (the messages name it).
                auto base = d;
                while (base->parent) {
                    auto p = st_.user_type_by_rid(base->parent);
                    if (!p) break;
                    base = p;
                }
                Expr inner = e;
                inner.type = base->base_name;
                inner.type.pos = e.type.pos;
                LOGOS_TRY(auto v, expr(inner, s));
                return domain_checked(std::move(v), *d);
            }
            if (e.args[0]->kind == EK::array && !e.args[0]->query && e.type.name.ends_with("[]")) {
                // ARRAY[...]::t[]: its string literals of t (transformArrayExpr
                // with the cast's element type: ARRAY[1, 'NaN']::float8[]).
                TypeName et = e.type;
                et.name.resize(et.name.size() - 2);
                bool any = false;
                std::function<ast::ExprP(const ast::ExprP&)> typed = [&](const ast::ExprP& x) -> ast::ExprP {
                    if (x->kind == EK::array && !x->query) {
                        auto c = std::make_shared<Expr>(*x);
                        for (auto& a: c->args) a = typed(a);
                        return c;
                    }
                    if (x->kind != EK::literal || x->lit != ast::Lit::string) return x;
                    any = true;
                    auto c = std::make_shared<Expr>();
                    c->kind = EK::cast;
                    c->pos = x->pos;
                    c->type = et;
                    c->args = {x};
                    return c;
                };
                auto arr = typed(e.args[0]);
                if (any) {
                    Expr outer = e;
                    outer.args = {arr};
                    return expr(outer, s);
                }
            }
            if (e.args[0]->kind == EK::row
                && std::ranges::none_of(e.args[0]->args, [](const ast::ExprP& x) { return x->kind == EK::column && x->star; })) {
                // G3c: ROW(...)::t, a composite type: its fields cast to the
                // type's (a literal's input error at the literal).
                auto to = cast_type_named(e.type);
                if (to && to->id == TypeId::record && record_shape_name(to->mod)) {
                    const auto fields = record_shape_fields(to->mod);
                    const auto& args = e.args[0]->args;
                    if (args.size() != fields.size()) {
                        auto err = sql_error_detail("42846", std::format("cannot cast type record to {}", type_name(*to)),
                                                    std::format("Input has too {} columns.", args.size() < fields.size() ? "few" : "many"));
                        if (e.op_pos && !view_depth_) return Unexpected(with_position(std::move(err.error()), uint32_t(e.op_pos)));
                        return err;
                    }
                    std::vector<BExprP> xs;
                    for (size_t i = 0; i < args.size(); i++) {
                        LOGOS_TRY(auto x, expr(*args[i], s));
                        const SqlType ft = fields[i].type;
                        if (x->kind == BK::constant && is_unknown(x) && !x->val.null) {
                            auto v = parse_value(x->val.s, ft, pool_);
                            if (!v && args[i]->pos) [[unlikely]] return Unexpected(with_position(std::move(v.error()), uint32_t(args[i]->pos)));
                            if (!v) [[unlikely]] return Unexpected(std::move(v.error()));
                            x = constant(*v, ft);
                        }
                        else if (!(x->type == ft)) {
                            LOGOS_TRY(x, coerce(x, ft));
                        }
                        xs.push_back(std::move(x));
                    }
                    return call(Fn::record_ctor, *to, std::move(xs));
                }
            }
            // The type first (transformTypeCast: an unknown type's error before its operand's).
            auto named_or = cast_type_named(e.type);
            if (!named_or && e.type.pos && !view_depth_) {
                // PostgreSQL's position: the type's name.
                return Unexpected(with_position(std::move(named_or.error()), e.type.pos));
            }
            LOGOS_TRY(auto named, std::move(named_or));
            LOGOS_TRY(auto a, expr(*e.args[0], s));
            std::optional<SqlType> t = named;
            if (is_reg(t->id) && a->type.id != t->id) {
                // A name or a number to a reg type: looked up where it runs.
                if (!(is_unknown(a) || is_string(a->type.id) || is_integer(a->type.id) || a->type.id == TypeId::oid
                      || is_reg(a->type.id))) {
                    return sql_error("42846", std::format("cannot cast type {} to {}", tname(a->type), type_name(*t)));
                }
                if (is_unknown(a)) {
                    if (t->id == TypeId::regclass && a->kind == BK::constant) need_literal_schema(*a);   // H-R5
                    // H-R7: a name of nothing refused now, at the literal (coerce's).
                    if ((t->id == TypeId::regclass || t->id == TypeId::regconfig || t->id == TypeId::regdictionary) && a->kind == BK::constant
                        && !a->val.null && !view_depth_) {
                        if (auto it = literal_pos_.find(a.get()); it != literal_pos_.end()) {
                            std::vector<Value> none;
                            Ctx c{&st_, pool_, none, {}, {}, {}};
                            auto v = reg_in(Value::of_text(TypeId::text, a->val.s), t->id, c);
                            if (!v) return Unexpected(with_position(std::move(v.error()), it->second.second));
                        }
                    }
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
                }
                return call(Fn::reg_in, *t, {a});
            }
            // An array to int2vector or oidvector: no cast (pg_cast has only the
            // other way, docs/sql-pg-dump-design.md).
            if (t->is_vector() && a->type.id == TypeId::array && !a->type.is_vector()) {
                auto err = sql_error("42846", std::format("cannot cast type {} to {}", tname(a->type), type_name(*t)));
                if (e.op_pos && !view_depth_) return Unexpected(with_position(std::move(err.error()), uint32_t(e.op_pos)));
                return err;
            }
            // H-R9: one range (multirange) type to another: no cast (pg_cast has none).
            if ((a->type.id == TypeId::range || a->type.id == TypeId::multirange) && a->type.id == t->id && a->type.mod != t->mod) {
                auto err = sql_error("42846", std::format("cannot cast type {} to {}", tname(a->type), type_name(*t)));
                if (e.op_pos && !view_depth_) return Unexpected(with_position(std::move(err.error()), uint32_t(e.op_pos)));
                return err;
            }
            if (a->type.id != TypeId::unknown && a->type.id != t->id) {
                // The types' names without modifiers (format_type_be's).
                const bool ok = (is_numeric_category(a->type.id) && is_numeric_category(t->id)) || is_string(t->id)
                                || is_string(a->type.id)
                                || (a->type.id == TypeId::boolean && is_integer(t->id))
                                || (a->type.id == TypeId::char_ && (is_integer(t->id) || is_string(t->id)))   // G9
                                || (t->id == TypeId::char_ && (is_integer(a->type.id) || is_string(a->type.id)))
                                || (is_integer(a->type.id) && t->id == TypeId::boolean)
                                || (is_integer(a->type.id) && t->id == TypeId::oid)
                                || (a->type.id == TypeId::oid && is_integer(t->id))
                                || (is_reg(a->type.id) && (t->id == TypeId::oid || is_integer(t->id)))
                                || datetime_castable(a->type.id, t->id)
                                // json and jsonb both ways; jsonb's scalars (jsonb_numeric, jsonb_bool, ...)
                                || ((a->type.id == TypeId::json || a->type.id == TypeId::jsonb) &&
                                    (t->id == TypeId::json || t->id == TypeId::jsonb))
                                || (a->type.id == TypeId::jsonb && (is_numeric_category(t->id) || t->id == TypeId::boolean))
                                // G14: a range to its multirange
                                || (a->type.id == TypeId::range && t->id == TypeId::multirange && a->type.mod == t->mod)
                                // H-R4: PostgreSQL 19's uuid and bytea both ways
                                || (a->type.id == TypeId::uuid && t->id == TypeId::bytea) || (a->type.id == TypeId::bytea && t->id == TypeId::uuid)
                                // PB3: bit strings, int4 and int8 to bit and back
                                || (is_bitstring(a->type.id) && is_bitstring(t->id))
                                || ((a->type.id == TypeId::int4 || a->type.id == TypeId::int8) && t->id == TypeId::bit)
                                || (a->type.id == TypeId::bit && (t->id == TypeId::int4 || t->id == TypeId::int8));
                if (!ok) {
                    auto err = sql_error("42846", std::format("cannot cast type {} to {}", tname(a->type), type_name(unmodified(*t))));
                    if (e.op_pos && !view_depth_) return Unexpected(with_position(std::move(err.error()), uint32_t(e.op_pos)));
                    return err;
                }
            }
            if (a->kind == BK::constant) {
                if (a->type.id == TypeId::unknown && !a->val.null) {
                    // A literal's input error at the literal: `type 'text'`'s
                    // and CAST's too (Q-R23: at the type's name). PB3: a bit
                    // string's input of any length, then the cast's (coerce_type's
                    // typmod -1: '0'::bit(3) is 000).
                    const TypeId tb = t->id == TypeId::array ? t->elem : t->id;
                    if (is_bitstring(tb) && t->mod >= 0) [[unlikely]] {
                        SqlType any = *t;
                        any.mod = -1;
                        auto v = parse_value(a->val.s, any, pool_);
                        if (!v && e.args[0]->pos) return Unexpected(with_position(std::move(v.error()), uint32_t(e.args[0]->pos)));
                        if (!v) return Unexpected(std::move(v.error()));
                        auto c = cast(*v, *t, pool_);
                        if (!c) return Unexpected(unplaced(std::move(c.error())));
                        return constant(*c, *t);
                    }
                    auto v = parse_value(a->val.s, *t, pool_);
                    if (!v && e.args[0]->pos) [[unlikely]] return Unexpected(with_position(std::move(v.error()), uint32_t(e.args[0]->pos)));
                    if (!v) [[unlikely]] return Unexpected(std::move(v.error()));
                    if (t->id == TypeId::tsquery) [[unlikely]] empty_tsquery_notice(*v, a->val.s, uint32_t(e.args[0]->pos));
                    return constant(*v, *t);
                }
                auto v = cast(a->val.null ? Value::null_of(a->type.id) : a->val, *t, pool_);
                if (!v) [[unlikely]] return Unexpected(unplaced(std::move(v.error())));
                return constant(*v, *t);
            }
            if (a->kind == BK::param && is_unknown(a)) {
                return coerce(a, *t);
            }
            if (a->type == *t) {
                return a;
            }
            auto c = mk(BK::cast, *t);
            c->args.push_back(a);
            set_key(*c);
            return c;
        }
        case EK::is: {
            LOGOS_TRY(auto a, expr(*e.args[0], s));
            if (e.op == "null") {
                auto c = mk(BK::is_null, SqlType{TypeId::boolean});
                c->negated = e.negated;
                c->args.push_back(a);
                set_key(*c);
                return c;
            }
            if (e.op == "distinct") {
                LOGOS_TRY(auto b, expr(*e.args[1], s));
                // The comparison's types.
                LOGOS_TRY(auto eq, binop("=", a, b));
                auto c = mk(BK::is_distinct, SqlType{TypeId::boolean});
                c->negated = e.negated;
                c->args = eq->args;
                set_key(*c);
                return c;
            }
            if (e.op == "unknown") {
                // IS UNKNOWN: IS NULL of a boolean (PostgreSQL's BooleanTest).
                LOGOS_TRY(a, boolean(a, "IS UNKNOWN"));
                auto c = mk(BK::is_null, SqlType{TypeId::boolean});
                c->negated = e.negated;
                c->args.push_back(a);
                set_key(*c);
                return c;
            }
            LOGOS_TRY(a, boolean(a, std::format("IS {}", e.op == "true" ? "TRUE" : "FALSE")));
            auto c = mk(BK::is_bool, SqlType{TypeId::boolean});
            c->flag = e.op == "true";
            c->negated = e.negated;
            c->args.push_back(a);
            set_key(*c);
            return c;
        }
        case EK::between: {
            LOGOS_TRY(auto x, expr(*e.args[0], s));
            LOGOS_TRY(auto lo, expr(*e.args[1], s));
            LOGOS_TRY(auto hi, expr(*e.args[2], s));
            LOGOS_TRY(auto ge, binop(">=", x, lo));
            LOGOS_TRY(auto le, binop("<=", x, hi));
            LOGOS_TRY(auto r, binop("and", ge, le));
            if (e.symmetric) {
                LOGOS_TRY(auto ge2, binop(">=", x, hi));
                LOGOS_TRY(auto le2, binop("<=", x, lo));
                LOGOS_TRY(auto r2, binop("and", ge2, le2));
                LOGOS_TRY(r, binop("or", r, r2));
            }
            if (e.negated) {
                return call(Fn::not_, SqlType{TypeId::boolean}, {r});
            }
            return r;
        }
        case EK::in_list: {
            if (e.args[0]->kind == EK::row) {
                // (a, b) IN ((1, 2), ...): the rows' equalities ORed.
                ast::ExprP any;
                for (size_t i = 1; i < e.args.size(); i++) {
                    LOGOS_TRY(auto eq, row_compare("=", *e.args[0], *e.args[i]));
                    if (!any) {
                        any = eq;
                        continue;
                    }
                    auto o = std::make_shared<Expr>();
                    o->kind = EK::binary;
                    o->op = "or";
                    o->pos = e.pos;
                    o->args = {any, eq};
                    any = o;
                }
                if (e.negated) {
                    auto n = std::make_shared<Expr>();
                    n->kind = EK::unary;
                    n->op = "not";
                    n->pos = e.pos;
                    n->args = {any};
                    any = n;
                }
                return expr(*any, s);
            }
            std::vector<BExprP> all;
            for (const auto& a: e.args) {
                LOGOS_TRY(auto b, expr(*a, s));
                all.push_back(b);
            }
            // The comparison's type of the operand and each item.
            SqlType t = all[0]->type;
            for (size_t i = 1; i < all.size(); i++) {
                if (is_unknown(all[i])) continue;
                if (t.id == TypeId::unknown) { t = all[i]->type; continue; }
                if (t.id == TypeId::enum_ || all[i]->type.id == TypeId::enum_) {
                    // G3a: an enum's own type's values only.
                    if (!result_common_type(t, all[i]->type)) return no_operator("=", all[0]->type, all[i]->type);
                    continue;
                }
                auto c = compare_type(t.id, all[i]->type.id);
                if (!c) {
                    return no_operator("=", all[0]->type, all[i]->type);
                }
                t = SqlType{*c};
            }
            if (t.id == TypeId::unknown) t = SqlType{TypeId::text};
            // Numbers of two items or more: PostgreSQL's select_common_type of
            // the operand and the items, the highest of int2 < int4 < int8 <
            // numeric < real < double (Q-R40: pairwise, real and numeric made
            // double: `real_col in (0.1, 2)` missed 0.1). One item is `=`'s.
            if (all.size() > 2) {
                static constexpr TypeId order[] = {TypeId::int2, TypeId::int4, TypeId::int8, TypeId::numeric, TypeId::float4, TypeId::float8};
                auto rank = [](TypeId x) {
                    const auto* f = std::ranges::find(order, x);
                    return f == std::end(order) ? -1 : int(f - std::begin(order));
                };
                int best = -1;
                bool numbers = true;
                for (const auto& a: all) {
                    if (is_unknown(a)) continue;
                    const int r = rank(a->type.id);
                    if (r < 0) numbers = false;
                    best = std::max(best, r);
                }
                if (numbers && best >= 0) t = SqlType{order[best]};
            }
            for (auto& a: all) {
                LOGOS_TRY(a, coerce(a, t.id == TypeId::enum_ ? t : SqlType{t.id}));
            }
            auto c = mk(BK::in_list, SqlType{TypeId::boolean});
            c->negated = e.negated;
            c->args = std::move(all);
            set_key(*c);
            return c;
        }
        case EK::like: {
            LOGOS_TRY(auto a, expr(*e.args[0], s));
            LOGOS_TRY(auto p, expr(*e.args[1], s));
            if (!is_string(a->type.id) && !is_unknown(a)) {
                return no_operator(std::string(e.negated ? "!" : "") + (e.op == "ilike" ? "~~*" : "~~"), a->type, p->type);
            }
            const auto width = a->type.id == TypeId::bpchar ? a->type.mod : -1;
            LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
            LOGOS_TRY(p, coerce(p, SqlType{TypeId::text}));
            // bpcharlike's: a char(n) with its padding, the pattern as text
            // (Q-R22: the padding was dropped, `'abc'::char(5) like 'abc'` t).
            if (width >= 0) a = call(Fn::rpad, SqlType{TypeId::text}, {a, constant(Value::of_int(TypeId::int4, width), SqlType{TypeId::int4})});
            auto c = mk(BK::like, SqlType{TypeId::boolean});
            c->negated = e.negated;
            c->flag = e.op == "ilike";
            c->args = {a, p};
            if (e.args.size() > 2) {
                LOGOS_TRY(auto esc, expr(*e.args[2], s));
                LOGOS_TRY(esc, coerce(esc, SqlType{TypeId::text}));
                c->args.push_back(esc);
            }
            set_key(*c);
            return c;
        }
        case EK::exists:
        case EK::subquery:
        case EK::in_query:
            return subquery(e, s);
        case EK::array:
            if (e.query) return subquery(e, s);
            return array_expr(e, s);
        case EK::subscript:
        case EK::any_array:
            return array_expr(e, s);
        case EK::collate: {
            // G15: an explicit collation (PostgreSQL's CollateExpr).
            LOGOS_TRY(auto coll, collation_named(e.text, &st_));
            LOGOS_TRY(auto a, expr(*e.args[0], s));
            if (is_unknown(a)) { LOGOS_TRY(a, coerce(a, SqlType{TypeId::text})); }
            if (!collatable(a->type)) {
                return sql_error("42804", std::format("collations are not supported by type {}", tname(a->type)));
            }
            auto c = std::make_shared<BExpr>(*a);
            c->type.coll = coll;
            c->coll_how = CollExplicit;
            c->coll_set = true;
            c->coll_pos = e.pos;
            set_key(*c);
            return c;
        }
    }
    return sql_error("0A000", "the expression is not supported");
}

// A comparison of row values as the comparisons of their items: = an AND, <> an
// OR, an order lexicographic (PostgreSQL's: the first unequal pair decides, a NULL
// there makes it NULL).
Expected<ast::ExprP> row_compare(const std::string& op, const Expr& a, const Expr& b)
{
    if (a.kind != EK::row || b.kind != EK::row) {
        return sql_error("42601", "a row value is compared with a row value of as many items");
    }
    if (a.args.size() != b.args.size()) {
        return sql_error("42601", "unequal number of entries in row expressions");
    }
    if (a.args.empty()) {
        return sql_error("0A000", "cannot compare rows of zero length");
    }
    auto bin = [&](std::string o, ast::ExprP x, ast::ExprP y) {
        auto e = std::make_shared<Expr>();
        e->kind = EK::binary;
        e->op = std::move(o);
        e->pos = a.pos;
        e->args = {std::move(x), std::move(y)};
        return e;
    };
    const size_t n = a.args.size();
    if (op == "=" || op == "<>") {
        ast::ExprP r = bin(op, a.args[0], b.args[0]);
        for (size_t i = 1; i < n; i++) r = bin(op == "=" ? "and" : "or", r, bin(op, a.args[i], b.args[i]));
        return r;
    }
    if (op != "<" && op != "<=" && op != ">" && op != ">=") {
        return sql_error("42883", std::format("operator {} is not defined for row values", op));
    }
    // From the last pair: r_i = a_i <s b_i OR (a_i = b_i AND r_{i+1}); the last
    // pair takes the operator itself (<= and >= include equality).
    const std::string strict = op.substr(0, 1);
    ast::ExprP r = bin(op, a.args[n - 1], b.args[n - 1]);
    for (size_t i = n - 1; i-- > 0;) {
        r = bin("or", bin(strict, a.args[i], b.args[i]), bin("and", bin("=", a.args[i], b.args[i]), r));
    }
    return r;
}

Expected<BExprP> Binder::subquery(const Expr& e, Scope& s)
{
    std::vector<BExprP> corr;
    LOGOS_TRY(auto plan, query(*e.query, &s, &corr));
    // A sublink's unknown columns are text (PostgreSQL's resolveTargetListUnknowns):
    // `x IN (SELECT 'a')` compares with text.
    LOGOS_TRY(plan, unknowns_as_text(plan));
    BExprP r;
    if (e.kind == EK::exists) {
        r = mk(BK::exists, SqlType{TypeId::boolean});
    }
    else if (e.kind == EK::in_query && e.args[0]->kind == EK::row) {
        // (a, b) IN (SELECT x, y ...): the subquery's rows in a set,
        // the operand's items coerced to the columns' comparison types.
        const auto& items = e.args[0]->args;
        if (!e.op.empty() && !(e.op == "=" && e.text != "all") && !(e.op == "<>" && e.text == "all")) {
            return sql_error("0A000", "a row value is compared with ANY or ALL only by = ANY and <> ALL");
        }
        if (items.size() != plan->types.size()) {
            return sql_error("42601", items.size() < plan->types.size() ? "subquery has too many columns"
                                                                       : "subquery has too few columns");
        }
        auto p = std::make_shared<Plan>();
        p->kind = PK::project;
        p->in = plan;
        p->names = plan->names;
        r = mk(BK::in_sub, SqlType{TypeId::boolean});
        for (size_t i = 0; i < items.size(); i++) {
            LOGOS_TRY(auto x, expr(*items[i], s));
            const SqlType t = plan->types[i];
            if (is_unknown(x)) {
                LOGOS_TRY(x, coerce(x, t));
            }
            auto ct = compare_type(x->type.id, t.id);
            if (!ct) return no_operator("=", x->type, t);
            LOGOS_TRY(x, coerce(x, SqlType{*ct}));
            r->items.push_back(x);
            p->types.push_back(SqlType{*ct});
            BExprP c = colref(int(i), t);
            if (t.id != *ct) {
                auto k = mk(BK::cast, SqlType{*ct});
                k->args.push_back(c);
                set_key(*k);
                c = k;
            }
            p->exprs.push_back(c);
        }
        r->negated = e.op.empty() ? e.negated : e.op == "<>";
        r->sub = p;
        r->args = std::move(corr);
        set_key(*r);
        return r;
    }
    else {
        if (plan->types.size() != 1) {
            // A scalar or ARRAY() subquery's, PostgreSQL's words (Q-R28); IN's and ANY's below.
            if (plan->types.size() > 1 && e.kind != EK::in_query) return sql_error("42601", "subquery must return only one column");
            return sql_error("42601", plan->types.size() > 1 ? "subquery has too many columns" : "subquery must return a column");
        }
        if (e.kind == EK::subquery) {
            r = mk(BK::scalar_sub, plan->types[0]);
        }
        else if (e.kind == EK::array) {
            // G12: ARRAY(SELECT array): one dimension more, of the same type.
            if (plan->types[0].id == TypeId::array) r = mk(BK::array_sub, plan->types[0]);
            else r = mk(BK::array_sub, SqlType::array_of(plan->types[0].id == TypeId::unknown ? SqlType{TypeId::text} : plan->types[0]));
        }
        else {
            LOGOS_TRY(auto lhs, expr(*e.args[0], s));
            SqlType t = plan->types[0];
            if (is_unknown(lhs)) {
                LOGOS_TRY(lhs, coerce(lhs, t));
            }
            auto ct = compare_type(lhs->type.id, t.id);
            if (!ct) {
                return no_operator(e.op.empty() ? "=" : e.op, lhs->type, t);
            }
            LOGOS_TRY(lhs, coerce(lhs, SqlType{*ct}));
            if (t.id != *ct) {
                auto p = std::make_shared<Plan>();
                p->kind = PK::project;
                p->in = plan;
                p->types = {SqlType{*ct}};
                p->names = plan->names;
                auto c = mk(BK::cast, SqlType{*ct});
                c->args.push_back(colref(0, t));
                set_key(*c);
                p->exprs.push_back(c);
                plan = p;
            }
            r = mk(BK::in_sub, SqlType{TypeId::boolean});
            r->lhs = lhs;
            r->negated = e.negated;
            if (!e.op.empty()) {
                // x = ANY is IN, x <> ALL NOT IN; the others compare with each value.
                const bool all = e.text == "all";
                if (e.op == "=" && !all) {
                    r->negated = false;
                }
                else if (e.op == "<>" && all) {
                    r->negated = true;
                }
                else {
                    static const std::pair<std::string_view, Fn> ops[] = {
                        {"=", Fn::eq}, {"<>", Fn::ne}, {"<", Fn::lt}, {"<=", Fn::le}, {">", Fn::gt}, {">=", Fn::ge}};
                    for (auto [o, f]: ops) {
                        if (o == e.op) r->fn = f;
                    }
                    r->flag = true;
                    r->negated = all;
                }
            }
        }
    }
    r->sub = plan;
    r->args = std::move(corr);
    set_key(*r);
    return r;
}

// `(a, b) op (SELECT x, y ...)` (PostgreSQL's ROWCOMPARE_SUBLINK): the
// subquery's row (at most one; none: NULLs) as a record, its fields compared
// with the row's items as row_compare compares two rows.
Expected<BExprP> Binder::row_subquery(const Expr& e, bool row_left, Scope& s)
{
    const Expr& row = *e.args[row_left ? 0 : 1];
    const Expr& sq = *e.args[row_left ? 1 : 0];
    const std::string& op = e.op;
    const bool comparison = op == "=" || op == "<>" || op == "<" || op == "<=" || op == ">" || op == ">=";
    std::vector<BExprP> corr;
    LOGOS_TRY(auto plan, query(*sq.query, &s, &corr));
    LOGOS_TRY(plan, unknowns_as_text(plan));
    const size_t n = row.args.size();
    if (n != plan->types.size()) {
        return sql_error_at("42601", n < plan->types.size() ? "subquery has too many columns" : "subquery has too few columns", e.pos);
    }
    std::vector<RecordField> fs;
    std::vector<BExprP> cols;
    for (size_t i = 0; i < n; i++) {
        fs.push_back({std::format("f{}", i + 1), plan->types[i]});
        cols.push_back(colref(int(i), plan->types[i]));
    }
    const SqlType rt{TypeId::record, record_shape(fs)};
    auto p = std::make_shared<Plan>();
    p->kind = PK::project;
    p->in = plan;
    p->types = {rt};
    p->names = {"row"};
    p->exprs.push_back(call(Fn::record_ctor, rt, std::move(cols)));
    auto sub = mk(BK::scalar_sub, rt);
    sub->sub = p;
    sub->args = std::move(corr);
    set_key(*sub);
    std::vector<BExprP> l, r;
    for (size_t i = 0; i < n; i++) {
        LOGOS_TRY(auto x, expr(*row.args[i], s));
        auto f = call(Fn::record_field, plan->types[i], {sub, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4})});
        (row_left ? l : r).push_back(std::move(x));
        (row_left ? r : l).push_back(std::move(f));
    }
    if (!comparison) {
        // PostgreSQL's make_row_comparison_op: the operator of the first pair,
        // which must be a boolean comparison.
        LOGOS_TRY(auto c, binop(op, l[0], r[0]));
        (void)c;
        return sql_error_at("42883", std::format("could not determine interpretation of row comparison operator {}", op), e.pos);
    }
    if (op == "=" || op == "<>") {
        LOGOS_TRY(auto c, binop(op, l[0], r[0]));
        for (size_t i = 1; i < n; i++) {
            LOGOS_TRY(auto ci, binop(op, l[i], r[i]));
            LOGOS_TRY(c, binop(op == "=" ? "and" : "or", c, ci));
        }
        return c;
    }
    const std::string strict = op.substr(0, 1);
    LOGOS_TRY(auto c, binop(op, l[n - 1], r[n - 1]));
    for (size_t i = n - 1; i-- > 0;) {
        LOGOS_TRY(auto lt, binop(strict, l[i], r[i]));
        LOGOS_TRY(auto eq, binop("=", l[i], r[i]));
        LOGOS_TRY(auto both, binop("and", eq, c));
        LOGOS_TRY(c, binop("or", lt, both));
    }
    return c;
}

std::optional<AggFn> sql_agg_of(std::string_view name)
{
    static const std::pair<std::string_view, AggFn> aggs[] = {
        {"count", AggFn::count}, {"sum", AggFn::sum}, {"avg", AggFn::avg}, {"min", AggFn::min}, {"max", AggFn::max},
        {"string_agg", AggFn::string_agg}, {"bool_and", AggFn::bool_and}, {"every", AggFn::bool_and},
        {"bool_or", AggFn::bool_or}, {"variance", AggFn::var_samp}, {"var_samp", AggFn::var_samp},
        {"var_pop", AggFn::var_pop}, {"stddev", AggFn::stddev_samp}, {"stddev_samp", AggFn::stddev_samp},
        {"stddev_pop", AggFn::stddev_pop}, {"array_agg", AggFn::array_agg},
        {"json_agg", AggFn::json_agg}, {"jsonb_agg", AggFn::json_agg},
        {"json_agg_strict", AggFn::json_agg}, {"jsonb_agg_strict", AggFn::json_agg},
        {"json_object_agg", AggFn::json_object_agg}, {"jsonb_object_agg", AggFn::json_object_agg},
        {"json_object_agg_strict", AggFn::json_object_agg}, {"jsonb_object_agg_strict", AggFn::json_object_agg},
        {"json_object_agg_unique", AggFn::json_object_agg}, {"jsonb_object_agg_unique", AggFn::json_object_agg},
        {"json_object_agg_unique_strict", AggFn::json_object_agg},
        {"jsonb_object_agg_unique_strict", AggFn::json_object_agg},
        {"range_agg", AggFn::range_agg}, {"range_intersect_agg", AggFn::range_intersect_agg},
        {"bit_and", AggFn::bit_and}, {"bit_or", AggFn::bit_or}, {"bit_xor", AggFn::bit_xor}};
    for (auto [an, fn]: aggs) {
        if (an == name) return fn;
    }
    return std::nullopt;
}

Expected<void> Binder::agg_type(AggSpec& spec, const std::string& name)
{
    auto& arg = spec.arg;
    auto sig = [&] {
        std::string r = name + "(" + tname(arg->type);
        if (spec.arg2) r += ", " + tname(spec.arg2->type);
        return r + ")";
    };
    switch (spec.fn) {
        case AggFn::json_agg:
        case AggFn::json_object_agg: {
            const bool b = name.starts_with("jsonb");
            if (name.ends_with("_strict")) spec.json_flags |= JsonAggStrict;
            if (name.find("_unique") != std::string::npos) spec.json_flags |= JsonAggUnique;
            if (spec.fn == AggFn::json_object_agg) {
                LOGOS_TRY(arg, json_key_arg(arg));
                LOGOS_TRY(spec.arg2, json_value_arg(spec.arg2));
            }
            else {
                // json_agg(anyelement): an unknown resolves to no type.
                if (is_unknown(arg)) {
                    return Unexpected(unplaced(std::move(sql_error("42804", "could not determine polymorphic type because input has type unknown").error())));
                }
                LOGOS_TRY(arg, json_value_arg(arg));
            }
            spec.type = SqlType{b ? TypeId::jsonb : TypeId::json};
            return {};
        }
        case AggFn::array_agg: {
            if (arg->type.id == TypeId::array) {   // G12: one dimension more
                spec.type = arg->type;
                return {};
            }
            if (is_unknown(arg)) {
                // array_agg(anynonarray) and (anyarray): an unknown resolves to neither.
                return sql_error_detail_hint("42725", "function array_agg(unknown) is not unique", "Could not choose a best candidate function.",
                                             "You might need to add explicit type casts.");
            }
            spec.type = SqlType::array_of(SqlType{arg->type.id, arg->type.mod});
            return {};
        }
        case AggFn::range_agg:
        case AggFn::range_intersect_agg: {
            // G14: range_agg(anyrange | anymultirange) a multirange; range_intersect_agg the argument's type.
            if (!ranged(arg->type)) return missing_function(sig(), name, 1);
            spec.type = spec.fn == AggFn::range_agg ? SqlType{TypeId::multirange, arg->type.mod} : arg->type;
            return {};
        }
        case AggFn::string_agg: {
            if (!(is_unknown(arg) || is_string(arg->type.id)) || !(is_unknown(spec.arg2) || is_string(spec.arg2->type.id))) {
                return missing_function(sig(), name, spec.arg2 ? 2 : 1);
            }
            LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::text}));
            LOGOS_TRY(spec.arg2, coerce(spec.arg2, SqlType{TypeId::text}));
            spec.type = SqlType{TypeId::text};
            return {};
        }
        case AggFn::bit_and:
        case AggFn::bit_or:
        case AggFn::bit_xor: {
            // PB3: PostgreSQL's of int2, int4, int8 and bit (varbit's by the implicit cast).
            if (is_unknown(arg)) return sql_error("42725", std::format("function {}(unknown) is not unique", name));
            const TypeId t = arg->type.id;
            if (t == TypeId::varbit) {
                LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::bit}));
            }
            else if (!(t == TypeId::int2 || t == TypeId::int4 || t == TypeId::int8 || t == TypeId::bit)) {
                return missing_function(sig(), name, 1);
            }
            spec.type = SqlType{arg->type.id};
            return {};
        }
        case AggFn::bool_and:
        case AggFn::bool_or: {
            if (is_unknown(arg)) {
                LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::boolean}));
            }
            if (arg->type.id != TypeId::boolean) return missing_function(sig(), name, 1);
            spec.type = SqlType{TypeId::boolean};
            return {};
        }
        case AggFn::var_samp:
        case AggFn::var_pop:
        case AggFn::stddev_samp:
        case AggFn::stddev_pop: {
            if (is_unknown(arg)) {
                LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::float8}));
            }
            if (!is_numeric_category(arg->type.id)) return missing_function(sig(), name, 1);
            if (arg->type.id == TypeId::float4) {
                LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::float8}));
            }
            spec.type = SqlType{is_float(arg->type.id) ? TypeId::float8 : TypeId::numeric};
            return {};
        }
        default: break;
    }
    if (is_unknown(arg)) {
        if (spec.fn == AggFn::count || spec.fn == AggFn::min || spec.fn == AggFn::max) {
            LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::text}));
        }
        else {
            return sql_error("42725", std::format("function {}(unknown) is not unique", name));
        }
    }
    if ((spec.fn == AggFn::min || spec.fn == AggFn::max) && arg->type.id == TypeId::char_) {
        // H-R6: PostgreSQL has no min("char"), max("char"): text's, by the
        // implicit cast ('\377' is the text \377, before 'z').
        LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::text}));
    }
    const TypeId t = spec.arg->type.id;
    switch (spec.fn) {
        case AggFn::count: spec.type = SqlType{TypeId::int8}; break;
        case AggFn::sum:
            if (t == TypeId::interval) {   // G9
                spec.type = SqlType{TypeId::interval};
                break;
            }
            if (!is_numeric_category(t)) {
                return missing_function(std::format("sum({})", tname(spec.arg->type)), "sum", 1);
            }
            spec.type = SqlType{t == TypeId::int2 || t == TypeId::int4 ? TypeId::int8
                                : t == TypeId::int8 ? TypeId::numeric : t};
            break;
        case AggFn::avg:
            if (t == TypeId::interval) {   // G9
                spec.type = SqlType{TypeId::interval};
                break;
            }
            if (!is_numeric_category(t)) {
                return missing_function(std::format("avg({})", tname(spec.arg->type)), "avg", 1);
            }
            spec.type = SqlType{is_float(t) ? TypeId::float8 : TypeId::numeric};
            break;
        default:
            // PostgreSQL's min and max are of the types with a btree order but boolean
            // (bool_and, bool_or are its) and json's (V6).
            if ((spec.fn == AggFn::min || spec.fn == AggFn::max)
                && (t == TypeId::boolean || t == TypeId::json || t == TypeId::jsonb || t == TypeId::jsonpath || t == TypeId::uuid
                    || t == TypeId::aclitem || t == TypeId::range || t == TypeId::multirange   // H-R9: no min(anyrange)
                    || t == TypeId::tsvector || t == TypeId::tsquery || is_bitstring(t))) {   // PB3: no min(bit)
                return sql_error_detail_hint("42883", std::format("function {}({}) does not exist", name, tname(spec.arg->type)),
                                             "No function of that name accepts the given argument types.",
                                             "You might need to add explicit type casts.");
            }
            spec.type = spec.arg->type;   // an array's element type kept (Q-R33: anyarray)
            spec.type.id = t;
            break;
    }
    return {};
}

// G8: a window's definition with its named window's (PostgreSQL's
// transformWindowDefinitions): OVER w is w; OVER (w ...) and a WINDOW entry's
// (w ...) take w's PARTITION BY, its ORDER BY when they have none, and no frame
// of it. `upto`: the names visible (a WINDOW entry: the ones before it).
using NamedWindows = std::vector<std::pair<std::string, std::shared_ptr<ast::WindowDef>>>;

static Expected<ast::WindowDef> resolved_window(const ast::WindowDef& d, const NamedWindows* named, size_t upto, bool in_clause)
{
    if (d.ref.empty()) return d;
    const ast::WindowDef* base = nullptr;
    size_t at = 0;
    if (named) {
        for (size_t i = 0; i < std::min(upto, named->size()); i++) {
            if ((*named)[i].first == d.ref) {
                base = (*named)[i].second.get();
                at = i;
                break;
            }
        }
    }
    if (!base) return sql_error_at("42704", std::format("window \"{}\" does not exist", d.ref), d.pos);
    LOGOS_TRY(auto b, resolved_window(*base, named, at, true));
    if (d.bare) return b;
    if (!d.partition.empty()) {
        return sql_error_at("42P20", std::format("cannot override PARTITION BY clause of window \"{}\"", d.ref), d.pos);
    }
    if (!d.order.empty() && !b.order.empty()) {
        return sql_error_at("42P20", std::format("cannot override ORDER BY clause of window \"{}\"", d.ref), d.pos);
    }
    if (b.mode != ast::FrameMode::none) {
        auto m = std::format("cannot copy window \"{}\" because it has a frame clause", d.ref);
        if (in_clause || !d.order.empty() || d.mode != ast::FrameMode::none) return sql_error_at("42P20", std::move(m), d.pos);
        return Unexpected(with_position(std::move(sql_error_detail_hint("42P20", std::move(m), "", "Omit the parentheses in this OVER clause.").error()), d.pos));
    }
    ast::WindowDef r = d;
    r.ref.clear();
    r.partition = b.partition;
    if (r.order.empty()) r.order = b.order;
    return r;
}

namespace {
bool has_column_ref(const BExpr& e);

// H-R6: the first column reference's position (parse_clause.c's
// locate_var_of_level).
ast::Pos first_column_pos(const Expr& x)
{
    if (x.kind == EK::column) return x.pos;
    for (const auto& a: x.args) {
        if (!a) continue;
        if (const ast::Pos p = first_column_pos(*a)) return p;
    }
    return 0;
}
}

// A window function (Q6, 6.5): its arguments, partition and order bound in the
// query's scope (aggregates allowed: they are the grouping's); the call is a
// BK::window replaced by the window node's column.
Expected<BExprP> Binder::window(const Expr& e, Scope& s)
{
    const std::string& name = e.op;
    if (!e.agg_order.empty()) {
        return sql_error("0A000", "aggregate ORDER BY is not implemented for window functions");
    }
    if (!s.wins) {
        return sql_error("42P20", std::format("window functions are not allowed in {}", s.no_aggs));
    }
    if (s.in_win_def) {
        return sql_error("42P20", "window functions are not allowed in window definitions");
    }
    if (s.in_win) {
        return sql_error("42P20", "window function calls cannot be nested");
    }
    if (s.in_agg) {
        return sql_error("42803", "aggregate function calls cannot contain window function calls");
    }
    static const std::pair<std::string_view, WinFn> fns[] = {
        {"row_number", WinFn::row_number}, {"rank", WinFn::rank}, {"dense_rank", WinFn::dense_rank},
        {"percent_rank", WinFn::percent_rank}, {"cume_dist", WinFn::cume_dist}, {"ntile", WinFn::ntile},
        {"lag", WinFn::lag}, {"lead", WinFn::lead}, {"first_value", WinFn::first_value},
        {"last_value", WinFn::last_value}, {"nth_value", WinFn::nth_value}};
    WinSpec w;
    bool known = false;
    if (auto afn = sql_agg_of(name)) {
        w.fn = WinFn::aggregate;
        w.agg.fn = *afn;
        known = true;
    }
    for (auto [n, fn]: fns) {
        if (n == name) {
            w.fn = fn;
            known = true;
        }
    }
    if (!known) {
        return sql_error("42809", std::format("OVER specified, but {} is not a window function nor an aggregate function", name));
    }
    if (e.distinct) {
        return sql_error("0A000", "DISTINCT is not implemented for window functions");
    }
    if (e.filter) {
        return sql_error("0A000", "FILTER is not implemented for non-aggregate window functions");
    }

    LOGOS_TRY(const ast::WindowDef over_def, resolved_window(*e.over, s.named_windows, SIZE_MAX, false));
    const ast::WindowDef* over = &over_def;
    struct InWin {
        bool& f;
        explicit InWin(bool& x): f(x) { f = true; }
        ~InWin() { f = false; }
    };
    std::vector<BExprP> args;
    {
        InWin guard(s.in_win);
        for (const auto& a: e.args) {
            LOGOS_TRY(auto b, expr(*a, s));
            args.push_back(b);
        }
        InWin def_guard(s.in_win_def);
        for (const auto& pexpr: over->partition) {
            LOGOS_TRY(auto b, expr(*pexpr, s));
            w.partition.push_back(b);
        }
        for (const auto& o: over->order) {
            LOGOS_TRY(auto k, expr(*o.expr, s));
            if (is_unknown(k)) {
                LOGOS_TRY(k, coerce(k, SqlType{TypeId::text}));
            }
            w.order.push_back(k);
            w.desc.push_back(o.desc);
            w.nulls_first.push_back(o.nulls == 0 ? o.desc : o.nulls == 1);
        }
    }
    w.mode = over->mode;
    w.exclude = over->exclude;
    using ast::BoundKind;
    // H-R6: gram.y's checks of the frame's bounds (at the bound's position: a
    // single bound's, BETWEEN's end's), before the clause's transformation.
    if (w.mode != ast::FrameMode::none) {
        const bool between = over->between;
        if (over->start.kind == BoundKind::unbounded_following) {
            return sql_error_at("42P20", "frame start cannot be UNBOUNDED FOLLOWING", over->start.pos);
        }
        if (!between && over->start.kind == BoundKind::following) {
            return sql_error_at("42P20", "frame starting from following row cannot end with current row", over->start.pos);
        }
        if (between) {
            if (over->end.kind == BoundKind::unbounded_preceding) {
                return sql_error_at("42P20", "frame end cannot be UNBOUNDED PRECEDING", over->end.pos);
            }
            if (over->start.kind == BoundKind::current && over->end.kind == BoundKind::preceding) {
                return sql_error_at("42P20", "frame starting from current row cannot have preceding rows", over->end.pos);
            }
            if (over->start.kind == BoundKind::following
                && (over->end.kind == BoundKind::preceding || over->end.kind == BoundKind::current)) {
                return sql_error_at("42P20", "frame starting from following row cannot have preceding rows", over->end.pos);
            }
        }
    }
    if (w.mode == ast::FrameMode::groups && w.order.empty()) {
        return sql_error_at("42P20", "GROUPS mode requires an ORDER BY clause", over->pos);
    }
    const char* construct = w.mode == ast::FrameMode::rows ? "ROWS" : w.mode == ast::FrameMode::range ? "RANGE" : "GROUPS";
    auto offset = [&](const ast::FrameBound& fb, WinBound& wb) -> Expected<void> {
        wb.kind = fb.kind;
        if (fb.n) {
            if (w.mode == ast::FrameMode::range && w.order.size() != 1) {
                return sql_error_at("42P20", "RANGE with offset PRECEDING/FOLLOWING requires exactly one ORDER BY column", over->pos);
            }
            Scope none;
            auto b = expr(*fb.n, none);
            if (!b) {
                // H-R6: a column of the query: parse_clause.c's checkExprIsVarFree
                // (42P10 at the column), not an unknown column.
                if (sqlstate(b.error()) == "42703" || sqlstate(b.error()) == "42P01") {
                    InWin guard(s.in_win);
                    if (auto again = expr(*fb.n, s); again && has_column_ref(**again)) {
                        return sql_error_at("42P10", std::format("argument of {} must not contain variables", construct),
                                            first_column_pos(*fb.n));
                    }
                }
                return Unexpected(std::move(b.error()));
            }
            wb.n = *b;
        }
        return {};
    };
    if (w.mode != ast::FrameMode::none) {
        LOGOS_TRY_VOID(offset(over->start, w.start));
        LOGOS_TRY_VOID(offset(over->end, w.end));
    }
    for (size_t bi = 0; bi < 2; bi++) {
        WinBound* wb = bi ? &w.end : &w.start;
        if (!wb->n) continue;
        const ast::Expr& ax = *(bi ? over->end.n : over->start.n);
        if (w.mode == ast::FrameMode::range) {
            const TypeId ot = w.order[0]->type.id;
            const bool temporal = ot == TypeId::date || ot == TypeId::time || ot == TypeId::timestamp
                                  || ot == TypeId::timestamptz || ot == TypeId::interval;
            if (!is_integer(ot) && !is_float(ot) && ot != TypeId::numeric && !temporal) {
                return sql_error_at("0A000", std::format("RANGE with offset PRECEDING/FOLLOWING is not supported for column type {}",
                                                         tname(w.order[0]->type)), leftmost_pos(ax));
            }
            // The in_range functions' offset types (int2/4/8 for an integer,
            // float8 for a float, numeric, interval) the offset must take
            // implicitly.
            const TypeId xt = is_unknown(wb->n) ? TypeId::unknown : wb->n->type.id;
            const bool fits = xt == TypeId::unknown || (temporal ? xt == TypeId::interval
                                                       : is_integer(ot) ? is_integer(xt)
                                                       : is_float(ot)   ? is_integer(xt) || is_float(xt) || xt == TypeId::numeric
                                                                        : is_integer(xt) || xt == TypeId::numeric);
            if (!fits) {
                return Unexpected(with_position(
                    std::move(sql_error_detail_hint("0A000", std::format("RANGE with offset PRECEDING/FOLLOWING is not supported for column type {} and offset type {}",
                                                                  tname(w.order[0]->type), tname(wb->n->type)),
                                             "", "Cast the offset value to an appropriate type.").error()),
                    leftmost_pos(ax)));
            }
            LOGOS_TRY(wb->n, coerce(wb->n, SqlType{temporal ? TypeId::interval : is_integer(ot) ? TypeId::int8 : is_float(ot) ? TypeId::float8 : ot}));
        }
        else {
            LOGOS_TRY(wb->n, coerce(wb->n, SqlType{TypeId::int8}));
        }
    }

    auto nofn = [&] {
        std::string sig = name + "(";
        for (size_t i = 0; i < args.size(); i++) sig += (i ? ", " : "") + tname(args[i]->type);
        return missing_function(sig + ")", name, args.size());
    };
    auto int_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i]) || is_integer(args[i]->type.id)) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::int4}));
            return {};
        }
        return nofn();
    };
    auto any_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i])) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::text}));
        }
        return {};
    };
    switch (w.fn) {
        case WinFn::row_number:
        case WinFn::rank:
        case WinFn::dense_rank: {
            if (!args.empty() || e.star) return nofn();
            w.type = SqlType{TypeId::int8};
            break;
        }
        case WinFn::percent_rank:
        case WinFn::cume_dist: {
            if (!args.empty() || e.star) return nofn();
            w.type = SqlType{TypeId::float8};
            break;
        }
        case WinFn::ntile: {
            if (args.size() != 1) return nofn();
            LOGOS_TRY_VOID(int_arg(0));
            w.type = SqlType{TypeId::int4};
            break;
        }
        case WinFn::lag:
        case WinFn::lead: {
            if (args.empty() || args.size() > 3) return nofn();
            LOGOS_TRY_VOID(any_arg(0));
            if (args.size() > 1) {
                LOGOS_TRY_VOID(int_arg(1));
            }
            if (args.size() > 2) {
                LOGOS_TRY(auto u, unify({args[0], args[2]}, name));
                args[0] = u[0];
                args[2] = u[1];
            }
            w.type = args[0]->type;
            break;
        }
        case WinFn::first_value:
        case WinFn::last_value: {
            if (args.size() != 1) return nofn();
            LOGOS_TRY_VOID(any_arg(0));
            w.type = args[0]->type;
            break;
        }
        case WinFn::nth_value: {
            if (args.size() != 2) return nofn();
            LOGOS_TRY_VOID(any_arg(0));
            LOGOS_TRY_VOID(int_arg(1));
            w.type = args[0]->type;
            break;
        }
        case WinFn::aggregate: {
            if (e.star) {
                if (w.agg.fn != AggFn::count) return nofn();
                w.agg.fn = AggFn::count_star;
                w.agg.type = SqlType{TypeId::int8};
            }
            else {
                // H-R6: string_agg's and json_object_agg's second argument too.
                const bool two = w.agg.fn == AggFn::string_agg || w.agg.fn == AggFn::json_object_agg;
                if (args.size() != (two ? 2u : 1u)) return nofn();
                w.agg.arg = args[0];
                if (two) w.agg.arg2 = args[1];
                LOGOS_TRY_VOID(agg_type(w.agg, name));
                args[0] = w.agg.arg;
                if (two) args[1] = w.agg.arg2;
            }
            w.type = w.agg.type;
            break;
        }
    }
    w.args = std::move(args);
    auto r = mk(BK::window, w.type);
    r->index = int(s.wins->size());
    r->name = name;
    s.wins->push_back(std::move(w));
    set_key(*r);
    return r;
}

namespace {

// PostgreSQL's parameters of the functions that take arguments by name: the
// name, and the default as a literal ("" required; "s:" a string, "b:" a
// boolean, "i:" an integer, "d:" a decimal).
struct NamedParams {
    std::string_view fn;
    std::vector<std::pair<std::string_view, std::string_view>> params;
};

const std::vector<NamedParams>& named_params()
{
    static const std::vector<NamedParams> table = [] {
        std::vector<NamedParams> t;
        const std::vector<std::pair<std::string_view, std::string_view>> path = {
            {"target", ""}, {"path", ""}, {"vars", "s:{}"}, {"silent", "b:false"}};
        for (std::string_view f: {"jsonb_path_exists", "jsonb_path_match", "jsonb_path_query", "jsonb_path_query_array",
                                  "jsonb_path_query_first", "jsonb_path_exists_tz", "jsonb_path_match_tz", "jsonb_path_query_tz",
                                  "jsonb_path_query_array_tz", "jsonb_path_query_first_tz"}) {
            t.push_back({f, path});
        }
        t.push_back({"jsonb_set", {{"jsonb_in", ""}, {"path", ""}, {"replacement", ""}, {"create_if_missing", "b:true"}}});
        t.push_back({"jsonb_set_lax", {{"jsonb_in", ""}, {"path", ""}, {"replacement", ""}, {"create_if_missing", "b:true"},
                                       {"null_value_treatment", "s:use_json_null"}}});
        t.push_back({"jsonb_insert", {{"jsonb_in", ""}, {"path", ""}, {"replacement", ""}, {"insert_after", "b:false"}}});
        t.push_back({"jsonb_strip_nulls", {{"target", ""}, {"strip_in_arrays", "b:false"}}});
        t.push_back({"json_strip_nulls", {{"target", ""}, {"strip_in_arrays", "b:false"}}});
        t.push_back({"make_interval", {{"years", "i:0"}, {"months", "i:0"}, {"weeks", "i:0"}, {"days", "i:0"}, {"hours", "i:0"},
                                       {"mins", "i:0"}, {"secs", "d:0.0"}}});
        return t;
    }();
    return table;
}

}

Expected<std::optional<Expr>> Binder::named_args(const Expr& e, Scope& s)
{
    if (e.arg_names.empty() && e.variadic < 0) return std::optional<Expr>{};
    const std::string& name = e.op;
    // parse_func.c's checks of the names.
    bool named = false;
    for (size_t i = 0; i < e.arg_names.size(); i++) {
        if (e.arg_names[i].empty()) {
            if (named) return sql_error_at("42601", "positional argument cannot follow named argument", uint32_t(e.args[i]->pos));
            continue;
        }
        named = true;
        for (size_t j = 0; j < i; j++) {
            if (e.arg_names[j] == e.arg_names[i]) {
                return sql_error_at("42601", std::format("argument name \"{}\" used more than once", e.arg_names[i]),
                                    uint32_t(e.arg_name_pos[i]));
            }
        }
    }
    // The signature PostgreSQL's message shows: the types, the names.
    auto missing = [&](std::string_view detail) -> Unexpected {
        std::string sig = name + "(";
        for (size_t i = 0; i < e.args.size(); i++) {
            auto b = expr(*e.args[i], s);
            if (i) sig += ", ";
            if (i < e.arg_names.size() && !e.arg_names[i].empty()) sig += e.arg_names[i] + " => ";
            if (int(i) == e.variadic) sig += "VARIADIC ";
            sig += b ? tname((*b)->type) : std::string("unknown");
        }
        return sql_error_detail_hint("42883", std::format("function {}) does not exist", sig), detail,
                                     detail.starts_with("No function of that name accepts the given argument types")
                                         ? "You might need to add explicit type casts." : "");
    };
    Expr r = e;
    r.arg_names.clear();
    r.variadic = -1;
    if (e.variadic >= 0) {
        if (e.variadic + 1 != int(e.args.size()) || named) {
            return missing("No function of that name accepts the given argument types.");
        }
        // A function whose last parameter is variadic, its array given whole: the
        // engine's form of the same call.
        // The operands cast to the function's parameters' types, as its call would.
        auto op = [&](std::string o, std::string_view t0) {
            Expr b;
            b.kind = EK::binary;
            b.pos = e.pos;
            b.op = std::move(o);
            for (auto [a, t]: {std::pair{e.args[0], std::string(t0)}, std::pair{e.args[1], std::string("text[]")}}) {
                auto c = std::make_shared<Expr>();
                c->kind = EK::cast;
                c->pos = a->pos;
                c->args = {a};
                c->type.name = t;
                b.args.push_back(std::move(c));
            }
            return b;
        };
        if (name == "jsonb_delete" && e.args.size() == 2) return std::optional<Expr>{op("-", "jsonb")};
        if ((name == "json_extract_path" || name == "jsonb_extract_path") && e.args.size() == 2) {
            return std::optional<Expr>{op("#>", name.starts_with("jsonb") ? "jsonb" : "json")};
        }
        if ((name == "json_extract_path_text" || name == "jsonb_extract_path_text") && e.args.size() == 2) {
            return std::optional<Expr>{op("#>>", name.starts_with("jsonb") ? "jsonb" : "json")};
        }
        if ((name == "concat" && e.args.size() == 1) || (name == "concat_ws" && e.args.size() == 2)) {
            // concat's NULLs skipped, as array_to_string's.
            r.op = "array_to_string";
            if (name == "concat") {
                auto sep = std::make_shared<Expr>();
                sep->kind = EK::literal;
                sep->lit = Lit::string;
                sep->pos = e.pos;
                r.args.push_back(std::move(sep));
            }
            else {
                std::swap(r.args[0], r.args[1]);
            }
            return std::optional<Expr>{std::move(r)};
        }
        if (auto rt = range_type_named(st_, name); rt && rt->id == TypeId::multirange && e.args.size() == 1) {
            // G14: a multirange's constructor given its ranges' array.
            r.op = "\x01multirange_array";
            r.text = name;
            return std::optional<Expr>{std::move(r)};
        }
        return sql_error("0A000", std::format("VARIADIC arguments of {} are not supported", name));
    }
    const auto& table = named_params();
    const auto it = std::ranges::find(table, std::string_view(name), &NamedParams::fn);
    if (it == table.end()) return missing("No function of that name accepts the given argument names.");
    const auto& ps = it->params;
    size_t positional = 0;
    while (positional < e.arg_names.size() && e.arg_names[positional].empty()) positional++;
    if (e.args.size() > ps.size()) return missing("No function of that name accepts the given number of arguments.");
    std::vector<ExprP> slots(ps.size());
    for (size_t i = 0; i < positional; i++) slots[i] = e.args[i];
    for (size_t i = positional; i < e.args.size(); i++) {
        const auto p = std::ranges::find(ps, std::string_view(e.arg_names[i]), &std::pair<std::string_view, std::string_view>::first);
        if (p == ps.end()) return missing("No function of that name accepts the given argument names.");
        const size_t k = size_t(p - ps.begin());
        if (k < positional) return missing("In the closest available match, an argument was specified both positionally and by name.");
        slots[k] = e.args[i];
    }
    size_t last = 0;
    for (size_t k = 0; k < slots.size(); k++) {
        if (slots[k]) last = k + 1;
    }
    r.args.clear();
    for (size_t k = 0; k < last; k++) {
        if (!slots[k]) {
            const auto d = ps[k].second;
            if (d.empty()) return missing("In the closest available match, not all required arguments were supplied.");
            auto lit = std::make_shared<Expr>();
            lit->kind = EK::literal;
            lit->pos = e.pos;
            lit->lit = d[0] == 's' ? Lit::string : d[0] == 'b' ? Lit::boolean : d[0] == 'i' ? Lit::integer : Lit::decimal;
            lit->text = std::string(d.substr(2));
            slots[k] = std::move(lit);
        }
        r.args.push_back(slots[k]);
    }
    for (size_t k = last; k < ps.size(); k++) {
        if (ps[k].second.empty()) return missing("In the closest available match, not all required arguments were supplied.");
    }
    return std::optional<Expr>{std::move(r)};
}

// ---- user functions (docs/sql-functions-design.md, F1)

namespace {

std::pair<std::string, std::string> split_fn_name(const std::string& n)
{
    const auto dot = n.find('.');
    if (dot == std::string::npos) return {std::string(), n};
    return {n.substr(0, dot), n.substr(dot + 1)};
}

// PostgreSQL's type categories (TypeCategory), for the candidates' choice.
char type_category(TypeId t)
{
    switch (t) {
        case TypeId::int2: case TypeId::int4: case TypeId::int8: case TypeId::float4: case TypeId::float8:
        case TypeId::numeric: case TypeId::oid: case TypeId::regclass: case TypeId::regproc: case TypeId::regtype:
        case TypeId::regnamespace: case TypeId::regprocedure: case TypeId::regconfig: case TypeId::regdictionary:
            return 'N';
        case TypeId::text: case TypeId::varchar: case TypeId::bpchar: case TypeId::name: return 'S';
        case TypeId::boolean: return 'B';
        case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: return 'D';
        case TypeId::interval: return 'T';
        case TypeId::array: return 'A';
        case TypeId::record: return 'C';
        case TypeId::json: case TypeId::jsonb: case TypeId::jsonpath: case TypeId::uuid: case TypeId::aclitem:
        case TypeId::tsvector: case TypeId::tsquery: return 'U';
        case TypeId::char_: return 'Z';
        case TypeId::enum_: return 'E';
        default: return 'X';
    }
}

bool same_type(SqlType a, SqlType b)
{
    if (a.id != b.id) return false;
    if (a.id == TypeId::array) return a.elem == b.elem;
    if (a.id == TypeId::record) return a.mod == b.mod || b.mod < 0;
    return true;
}

}

bool Binder::user_before_catalog(const std::string& name) const
{
    const auto& path = st_.search_path();
    auto cat = std::ranges::find(path, std::string("pg_catalog"));
    if (cat == path.end()) return false;
    for (auto it = path.begin(); it != cat; ++it) {
        if (*it == "$user") continue;
        auto oid = st_.schema_oid(*it);
        if (oid && !st_.functions(*oid, name).empty()) return true;
    }
    return false;
}

bool Binder::user_named(const std::string& name) const
{
    auto [schema, n] = split_fn_name(name);
    if (schema.empty()) return !st_.functions(0, n).empty();
    auto oid = st_.schema_oid(schema);
    return oid && !st_.functions(*oid, n).empty();
}

// The words of a text followed by "(": calls (strings skipped); `fn` given
// each, true stops. A statement's first words are given too (`call` false).
template <typename Fn>
bool scan_calls(std::string_view b, Fn&& fn)
{
    for (size_t i = 0; i < b.size();) {
        const char c = b[i];
        if (c == '\'') {
            i++;
            while (i < b.size()) {
                if (b[i] == '\'') {
                    if (i + 1 < b.size() && b[i + 1] == '\'') {
                        i += 2;
                        continue;
                    }
                    break;
                }
                i++;
            }
            i++;
            continue;
        }
        if (std::isalpha(uint8_t(c)) || c == '_' || uint8_t(c) >= 0x80) {
            size_t end = i;
            while (end < b.size() && (std::isalnum(uint8_t(b[end])) || b[end] == '_' || b[end] == '.' || uint8_t(b[end]) >= 0x80)) end++;
            std::string w(b.substr(i, end - i));
            for (auto& ch: w) ch = char(std::tolower(uint8_t(ch)));
            size_t k = end;
            while (k < b.size() && std::isspace(uint8_t(b[k]))) k++;
            if (fn(w, k < b.size() && b[k] == '(')) return true;
            i = end;
            continue;
        }
        i++;
    }
    return false;
}

std::vector<std::pair<std::string, std::string>> called_names(std::string_view text)
{
    std::vector<std::pair<std::string, std::string>> r;
    scan_calls(text, [&](const std::string& w, bool call) {
        if (call) r.push_back(split_fn_name(w));
        return false;
    });
    return r;
}

bool calls_writing_function(const Storage& st, std::string_view text, int depth)
{
    return scan_calls(text, [&](const std::string& w, bool call) {
        if (!call) return false;
        const auto dot = w.find('.');
        const std::string n = dot == std::string::npos ? w : w.substr(dot + 1);
        for (const auto& g: st.functions(0, n)) {
            if (function_may_write(st, *g, depth + 1)) return true;
            // A server runs it on the database's thread as a write (G-R1).
            if (depth == 0 && function_names_branches(st, *g, 1)) return true;
        }
        return false;
    });
}

// A function that names a store of branches' functions or views
// (memoria_...), itself or by the functions it calls: the store's thread's,
// whatever its volatility (G-R1: one ran on another thread).
bool function_names_branches(const Storage& st, const Function& f, int depth)
{
    if ((f.language != "sql" && f.language != "plpgsql") || depth > 16) return false;
    return scan_calls(f.body, [&](const std::string& w, bool call) {
        const auto dot = w.rfind('.');
        const std::string n = dot == std::string::npos ? w : w.substr(dot + 1);
        if (n.starts_with("memoria_")) return true;
        if (!call) return false;
        for (const auto& g: st.functions(0, n)) {
            if (function_names_branches(st, *g, depth + 1)) return true;
        }
        return false;
    });
}

bool function_may_write(const Storage& st, const Function& f, int depth)
{
    if (f.volatility != 'v') return false;
    // A C++ function: its registration says (sql::writes); none registered, it may.
    if (f.language == "c" || f.language == "internal") return !f.native || (f.native->options & uint8_t(FunctionOption::writes));
    if ((f.language != "sql" && f.language != "plpgsql") || depth > 16) return true;
    const bool pl = f.language == "plpgsql";
    if (scan_calls(f.body, [pl](const std::string& w, bool) {
            if (w == "insert" || w == "update" || w == "delete" || w == "merge" || w == "nextval" || w == "setval") return true;
            // PL/pgSQL: dynamic SQL, DDL, CALL (any of them may write).
            return pl && (w == "execute" || w == "create" || w == "drop" || w == "alter" || w == "truncate" || w == "call"
                          || w == "comment" || w == "lock" || w == "copy");
        })) {
        return true;
    }
    return calls_writing_function(st, f.body, depth);
}

bool Binder::function_writes(const Function& f, int depth) const
{
    return function_may_write(st_, f, depth);
}

Expected<BExprP> Binder::bind_call(const Expr& e)
{
    Scope s;
    s.no_aggs = "CALL";
    if (e.kind != EK::func) return sql_error("42601", "syntax error: CALL needs a procedure's call");
    auto r = [&]() -> Expected<BExprP> {
        if (user_named(e.op)) return user_func(e, s, true);
        auto [schema, n] = split_fn_name(e.op);
        if (!schema.empty() && !st_.schema_oid(schema)) return sql_error("3F000", std::format("schema \"{}\" does not exist", schema));
        std::string sig = e.op + "(";
        for (size_t i = 0; i < e.args.size(); i++) {
            auto b = expr(*e.args[i], s);
            if (i) sig += ", ";
            if (i < e.arg_names.size() && !e.arg_names[i].empty()) sig += e.arg_names[i] + " => ";
            sig += b ? tname((*b)->type) : std::string("unknown");
        }
        sig += ")";
        // A built-in function's name: PostgreSQL's "is not a procedure".
        Scope fs;
        fs.no_aggs = "CALL";
        auto bf = builtin_func(e, fs);
        if (bf || sqlstate(bf.error()) == "42803" || sqlstate(bf.error()) == "42P20") {
            return sql_error_detail_hint("42809", std::format("{} is not a procedure", sig), "", "To call a function, use SELECT.");
        }
        return sql_error_detail_hint("42883", std::format("procedure {} does not exist", sig),
                                     schema.empty() ? "There is no procedure of that name." : "", "");
    }();
    if (!r) return Unexpected(with_position(std::move(r.error()), uint32_t(e.pos)));
    return r;
}

Expected<BExprP> Binder::user_func(const Expr& e, Scope& s, bool proc_call, Error* builtin)
{
    auto [schema, name] = split_fn_name(e.op);
    std::vector<uint64_t> schemas;
    if (!schema.empty()) {
        auto oid = st_.schema_oid(schema);
        if (!oid) return sql_error("3F000", std::format("schema \"{}\" does not exist", schema));
        schemas.push_back(*oid);
        need_schema(*oid, uint32_t(e.pos));   // H-R5: LookupExplicitNamespace's USAGE
    }
    else {
        schemas = st_.function_schema_oids();   // X1: not the temporary schema
    }
    // The visible candidates: by the path's order, one of a signature (the first schema's).
    std::vector<FunctionP> cands;
    std::set<std::string> sigs;
    for (uint64_t sc: schemas) {
        for (auto& f: st_.functions(sc, name)) {
            std::string sig;
            for (const auto* a: f->call_args()) {
                sig += std::to_string(int(a->type.id)) + ":" + std::to_string(int(a->type.elem)) + ":" + std::to_string(a->type.mod) + ":"
                     + std::string(1, a->poly ? a->poly : '-') + ",";
            }
            if (sigs.insert(sig).second) cands.push_back(f);
        }
    }

    // The arguments, bound once.
    std::vector<BExprP> bound;
    for (const auto& a: e.args) {
        LOGOS_TRY(auto b, expr(*a, s));
        bound.push_back(b);
    }
    const bool named = std::ranges::any_of(e.arg_names, [](const std::string& n) { return !n.empty(); });
    if (named) {
        bool seen = false;
        for (size_t i = 0; i < e.arg_names.size(); i++) {
            if (e.arg_names[i].empty()) {
                if (seen) return sql_error_at("42601", "positional argument cannot follow named argument", uint32_t(e.args[i]->pos));
                continue;
            }
            seen = true;
            for (size_t j = 0; j < i; j++) {
                if (e.arg_names[j] == e.arg_names[i]) {
                    return sql_error_at("42601", std::format("argument name \"{}\" used more than once", e.arg_names[i]),
                                        uint32_t(e.arg_name_pos[i]));
                }
            }
        }
    }
    auto sig = [&] {
        std::string r = e.op + "(";
        for (size_t i = 0; i < bound.size(); i++) {
            if (i) r += ", ";
            if (i < e.arg_names.size() && !e.arg_names[i].empty()) r += e.arg_names[i] + " => ";
            r += tname(bound[i]->type);
        }
        return r + ")";
    };
    const char* what = proc_call ? "procedure" : "function";

    // Each candidate's slots: the input j's argument (-1: its default); F7: a
    // VARIADIC call's expanded form (the last input's arguments from its slot on),
    // the polymorphic families' types (docs/sql-functions-design.md 8.7).
    struct Cand {
        FunctionP f;
        std::vector<int> slot;
        int exact{}, preferred{};
        bool expanded{};
        SqlType elem{TypeId::unknown}, common{TypeId::unknown};
        SqlType rng1{TypeId::unknown}, rng2{TypeId::unknown};   // G14: anyrange's, anycompatiblerange's
    };
    std::vector<Cand> fit;
    bool count_ok = false, names_ok = false, poly_unknown = false, variadic_named = false;
    // PostgreSQL 19's DETAIL of the closest match by names (K-R4).
    bool named_twice = false, required_missing = false;
    for (const auto& f: cands) {
        const auto ins = f->call_args();
        size_t defaults = 0;
        for (const auto* a: ins) defaults += !a->def_sql.empty();
        // VARIADIC: with the keyword its array is the last argument; without it
        // the trailing arguments (one at least) are its elements.
        const bool va = !ins.empty() && ins.back()->mode == 'v';
        if (e.variadic >= 0 && !va) continue;
        const bool expanded = va && e.variadic < 0 && !named && bound.size() >= ins.size();
        if (!expanded && (bound.size() > ins.size() || bound.size() + defaults < ins.size())) continue;
        count_ok = true;
        Cand c{f, std::vector<int>(ins.size(), -1)};
        c.expanded = expanded;
        bool ok = true;
        for (size_t i = 0; i < bound.size() && ok; i++) {
            if (expanded && i + 1 >= ins.size()) {
                c.slot[ins.size() - 1] = int(ins.size() - 1);
            }
            else if (i < e.arg_names.size() && !e.arg_names[i].empty()) {
                size_t j = 0;
                while (j < ins.size() && ins[j]->name != e.arg_names[i]) j++;
                if (j == ins.size() || c.slot[j] >= 0) {
                    if (j < ins.size()) named_twice = true;
                    ok = false;
                }
                else c.slot[j] = int(i);
            }
            else {
                c.slot[i] = int(i);
            }
        }
        if (!ok) continue;
        for (size_t j = 0; j < ins.size() && ok; j++) ok = c.slot[j] >= 0 || !ins[j]->def_sql.empty();
        if (!ok) {
            required_missing = true;
            continue;
        }
        // A VARIADIC array given by name is VARIADIC's only (PostgreSQL's FuncnameGetCandidates).
        if (va && e.variadic < 0 && c.slot.back() >= 0 && size_t(c.slot.back()) < e.arg_names.size() && !e.arg_names[size_t(c.slot.back())].empty()) {
            variadic_named = true;
            continue;
        }
        names_ok = true;
        // Each argument against its input's type (an expanded VARIADIC's against
        // its element's); a polymorphic one's type kept for its family.
        std::vector<std::pair<char, SqlType>> polys;
        auto match = [&](SqlType from, SqlType to, char pc) {
            if (pc && pc != '*') {
                if ((pc == 'a' || pc == 'A') && from.id != TypeId::unknown && from.id != TypeId::array) return false;
                if ((pc == 'r' || pc == 'R') && from.id != TypeId::unknown && from.id != TypeId::range) return false;
                if ((pc == 'm' || pc == 'M') && from.id != TypeId::unknown && from.id != TypeId::multirange) return false;
                polys.emplace_back(pc, from);
                return true;
            }
            if (pc == '*' || from.id == TypeId::unknown) return true;
            if (same_type(from, to)) c.exact++;
            else if (implicit_cast(from, to)) c.preferred += preferred_type(to.id);
            else return false;
            return true;
        };
        for (size_t j = 0; j < ins.size() && ok; j++) {
            if (c.slot[j] < 0) continue;
            if (expanded && j + 1 == ins.size()) {
                // The elements: anyarray's are anyelement's, anycompatiblearray's anycompatible's.
                const char pc = ins[j]->poly == 'a' ? 'e' : ins[j]->poly == 'A' ? 'c' : ins[j]->poly;
                const SqlType et = ins[j]->poly ? SqlType{TypeId::unknown} : ins[j]->type.element();
                for (size_t i = j; i < bound.size() && ok; i++) ok = match(bound[i]->type, et, pc);
                continue;
            }
            ok = match(bound[size_t(c.slot[j])]->type, ins[j]->type, ins[j]->poly);
        }
        if (!ok) continue;
        // enforce_generic_type_consistency: family 1 one type, family 2 a common one.
        bool fam1 = false, fam2 = false, nonarray1 = false, nonarray2 = false;
        // G14: a range's (a multirange's) range type, one per family; its subtype the family's element.
        auto ranged_of = [&](char pc, SqlType from, SqlType& rng) -> std::optional<SqlType> {
            if (pc != 'r' && pc != 'm' && pc != 'R' && pc != 'M') return std::nullopt;
            const SqlType r{TypeId::range, from.mod};
            if (rng.id == TypeId::unknown) rng = r;
            else if (rng.mod != r.mod) ok = false;
            return range_desc(from.mod).subtype;
        };
        for (const auto& [pc, from]: polys) {
            if (pc == 'e' || pc == 'n' || pc == 'a' || pc == 'r' || pc == 'm') {
                fam1 = true;
                nonarray1 |= pc == 'n';
                if (from.id == TypeId::unknown) continue;
                const auto sub = ranged_of(pc, from, c.rng1);
                const SqlType t = sub ? *sub : pc == 'a' ? from.element() : from;
                if (c.elem.id == TypeId::unknown) c.elem = unmodified(t);
                else if (!same_type(c.elem, t)) ok = false;
            }
            else {
                fam2 = true;
                nonarray2 |= pc == 'N';
                if (from.id == TypeId::unknown) continue;
                const auto sub = ranged_of(pc, from, c.rng2);
                const SqlType t = sub ? *sub : pc == 'A' ? from.element() : from;
                if (c.common.id == TypeId::unknown) {
                    c.common = unmodified(t);
                }
                else if (auto u = result_common_type(c.common, t)) {
                    c.common = SqlType{u->id, -1, u->elem};
                }
                else {
                    ok = false;
                }
            }
        }
        if (!ok) continue;
        if (fam1 && c.elem.id == TypeId::unknown) {
            poly_unknown = true;
            continue;
        }
        if (fam2 && c.common.id == TypeId::unknown) c.common = SqlType{TypeId::text};
        // anycompatiblerange: the common type is its subtype (the others cast to it).
        if (c.rng2.id == TypeId::range && !same_type(c.common, unmodified(range_desc(c.rng2.mod).subtype))) continue;
        if ((nonarray1 && c.elem.id == TypeId::array) || (nonarray2 && c.common.id == TypeId::array)) continue;
        fit.push_back(std::move(c));
    }

    auto none = [&]() -> Unexpected {
        if (builtin && cands.empty()) {
            // One elsewhere (K-R4): the built-in's error with PostgreSQL's DETAIL.
            if (schema.empty() && !st_.functions(0, name).empty()) {
                return sql_error_detail_hint("42883", std::format("{} {} does not exist", what, sig()),
                                             std::format("A {} of that name exists, but it is not in the search_path.", what), "");
            }
            return Unexpected(std::move(*builtin));
        }
        if (poly_unknown) return Unexpected(unplaced(sql_error("42804", "could not determine polymorphic type because input has type unknown").error()));
        if (variadic_named && !names_ok) {
            return sql_error_detail_hint("42883", std::format("{} {} does not exist", what, sig()), "",
                                         "This call would be correct if the variadic array were labeled VARIADIC and placed last.");
        }
        std::string detail, hint;
        if (cands.empty()) {
            if (!schema.empty()) detail = "";
            else if (!st_.functions(0, name).empty()) detail = std::format("A {} of that name exists, but it is not in the search_path.", what);
            else detail = std::format("There is no {} of that name.", what);
        }
        else if (!count_ok) detail = std::format("No {} of that name accepts the given number of arguments.", what);
        else if (named && !names_ok && named_twice) {
            detail = "In the closest available match, an argument was specified both positionally and by name.";
        }
        else if (named && !names_ok && required_missing) {
            detail = "In the closest available match, not all required arguments were supplied.";
        }
        else if (named && !names_ok) detail = std::format("No {} of that name accepts the given argument names.", what);
        else {
            detail = std::format("No {} of that name accepts the given argument types.", what);
            hint = "You might need to add explicit type casts.";
        }
        return sql_error_detail_hint("42883", std::format("{} {} does not exist", what, sig()), detail, hint);
    };
    if (fit.empty()) return none();
    if (poly_unknown) {
        // A polymorphic candidate an unknown argument leaves undetermined is
        // still one (K-R4): the others win only by a string category's type
        // there (func_select_candidate's), else none is best.
        const bool stringy = std::ranges::any_of(fit, [&](const Cand& c) {
            const auto ins = c.f->call_args();
            for (size_t j = 0; j < ins.size(); j++) {
                if (c.slot[j] < 0 || bound[size_t(c.slot[j])]->type.id != TypeId::unknown) continue;
                if (type_category(ins[j]->type.id) != 'S') return false;
            }
            return true;
        });
        if (!stringy) {
            return sql_error_detail_hint("42725", std::format("{} {} is not unique", what, sig()), std::format("Could not choose a best candidate {}.", what),
                                         "You might need to add explicit type casts.");
        }
    }
    if (fit.size() > 1) {
        // func_select_candidate: the most exact matches, then the most preferred types.
        int best = 0;
        for (const auto& c: fit) best = std::max(best, c.exact);
        std::erase_if(fit, [&](const Cand& c) { return c.exact < best; });
    }
    if (fit.size() > 1 && std::ranges::any_of(fit, [](const Cand& c) { return !c.expanded; })) {
        // A non-variadic candidate before a VARIADIC one's expanded form.
        std::erase_if(fit, [](const Cand& c) { return c.expanded; });
    }
    if (fit.size() > 1) {
        int best = 0;
        for (const auto& c: fit) best = std::max(best, c.preferred);
        std::erase_if(fit, [&](const Cand& c) { return c.preferred < best; });
    }
    if (fit.size() > 1) {
        // The unknown arguments: a string category's candidate first, then a preferred type's.
        for (int pass = 0; pass < 2 && fit.size() > 1; pass++) {
            std::vector<Cand> keep;
            for (auto& c: fit) {
                const auto ins = c.f->call_args();
                bool all = true, any_unknown = false;
                for (size_t j = 0; j < ins.size(); j++) {
                    if (c.slot[j] < 0 || bound[size_t(c.slot[j])]->type.id != TypeId::unknown) continue;
                    any_unknown = true;
                    all = all && (pass == 0 ? type_category(ins[j]->type.id) == 'S' : preferred_type(ins[j]->type.id));
                }
                if (any_unknown && all) keep.push_back(c);
            }
            if (!keep.empty()) fit = std::move(keep);
        }
    }
    if (fit.size() > 1) {
        // (PostgreSQL 19's: the reason a DETAIL, the cure a HINT.)
        return sql_error_detail_hint("42725", std::format("{} {} is not unique", what, sig()), std::format("Could not choose a best candidate {}.", what),
                                     "You might need to add explicit type casts.");
    }
    Cand& c = fit[0];
    if (used_fns) used_fns->push_back(c.f->oid);
    if (c.f->polymorphic()) c.f = specialize(*c.f, c.elem, c.common, c.rng1, c.rng2);   // F7: its types the call's
    const Function& f = *c.f;
    if (proc_call && f.kind != 'p') {
        return sql_error_detail_hint("42809", std::format("{} is not a procedure", sig()), "", "To call a function, use SELECT.");
    }
    if (!proc_call && f.kind == 'p') {
        return sql_error_detail_hint("42809", std::format("{} is a procedure", sig()), "", "To call a procedure, use CALL.");
    }
    const auto ins = f.call_args();
    std::vector<BExprP> args;
    for (size_t j = 0; j < ins.size(); j++) {
        BExprP a;
        if (c.expanded && j + 1 == ins.size()) {
            // VARIADIC's elements as one array (ARRAY[...] of the element type).
            const SqlType et = ins[j]->type.element();
            std::vector<BExprP> xs;
            for (size_t i = j; i < bound.size(); i++) {
                BExprP x = bound[i];
                if (!same_type(x->type, et)) {
                    LOGOS_TRY(x, coerce(x, et));
                }
                xs.push_back(std::move(x));
            }
            args.push_back(call(Fn::array_ctor, ins[j]->type, std::move(xs)));
            continue;
        }
        if (c.slot[j] >= 0) {
            a = bound[size_t(c.slot[j])];
        }
        else {
            // Its DEFAULT, as written at CREATE.
            LOGOS_TRY(auto stmts, parse_sql("SELECT " + ins[j]->def_sql));
            if (stmts.size() != 1 || !stmts[0]->query || stmts[0]->query->items.empty()) {
                return sql_error("XX000", std::format("function {}: its default {} is not an expression", f.name, ins[j]->def_sql));
            }
            Scope ds;
            ds.no_aggs = "DEFAULT expressions";
            LOGOS_TRY(a, expr(*stmts[0]->query->items[0].expr, ds));
        }
        if (!same_type(a->type, ins[j]->type)) {
            LOGOS_TRY(a, coerce(a, ins[j]->type));
        }
        if (ins[j]->domain && ins[j]->mode != 'o') {
            // G3b: an argument of a domain: its constraints checked.
            if (auto d = st_.user_type_by_rid(ins[j]->domain)) { LOGOS_TRY(a, domain_checked(std::move(a), *d)); }
        }
        if (ins[j]->mode == 'o') {
            // A procedure's OUT argument: matched, not evaluated (PostgreSQL's).
            a = constant(Value::null_of(ins[j]->type.id), ins[j]->type);
        }
        args.push_back(std::move(a));
    }
    const auto unspecialized = c.f;   // `f` refers to it
    {
        // G15: the call's input collation (its arguments'), its body's
        // parameters' (PostgreSQL's fn_collation): a body bound under it.
        CollState in_coll;
        for (const auto& a: args) {
            if (collatable(a->type)) coll_merge(in_coll, coll_state(*a));
        }
        if (in_coll.how == CollClash) {
            auto err = sql_error("42P21", std::format("collation mismatch between explicit collations \"{}\" and \"{}\"",
                                                      collation_desc(in_coll.coll).name, collation_desc(in_coll.coll2).name));
            if (in_coll.pos2) return Unexpected(with_position(std::move(err.error()), in_coll.pos2));
            return err;
        }
        const uint16_t ic = in_coll.how == CollConflict ? CollIndeterminate : in_coll.coll;
        if (ic && (f.language == "sql" || f.language == "plpgsql")
            && std::ranges::any_of(f.args, [](const auto& a) { return a.mode != 'o' && collatable(a.type); })) {
            auto g = std::make_shared<Function>(f);
            for (auto& a: g->args) {
                if (a.mode != 'o' && collatable(a.type)) a.type.coll = ic;
            }
            g->poly_key += std::format("|c{}", ic);
            g->pl_key = nullptr;
            c.f = std::move(g);
        }
    }
    const Function& f2 = *c.f;
    if (function_writes(f2)) writes_sequences = true;
    const SqlType rt = f2.ret_void ? SqlType{TypeId::text} : f2.ret;
    if (f.setof && !proc_call) {
        if (!s.srfs) {
            return sql_error("0A000", std::format("set-returning functions are not allowed in {}", s.no_aggs));
        }
        need_function(f);   // G7b2
        SrfCall sc;
        sc.kind = SrfCall::Kind::user;
        sc.ufn = c.f;
        sc.type = rt;
        sc.args = std::move(args);
        auto r = mk(BK::srf, rt);
        r->index = int(s.srfs->size());
        r->name = f.name;
        s.srfs->push_back(std::move(sc));
        set_key(*r);
        return r;
    }
    auto r = mk(BK::call, rt);
    r->fn = Fn::user;
    r->ufn = c.f;
    need_function(f);   // G7b2
    r->name = f.name;
    r->args = std::move(args);
    set_key(*r);
    // Each call its own (a volatile function's two calls are two).
    if (f.volatility == 'v') r->key += std::format("#{}", reinterpret_cast<uintptr_t>(r.get()));
    else r->key += std::format("#f{}", f.oid);
    if (f.ret_domain) {
        // G3b: a result of a domain: its constraints checked.
        if (auto d = st_.user_type_by_rid(f.ret_domain)) return domain_checked(std::move(r), *d);
    }
    return r;
}

Expected<BExprP> Binder::func(const Expr& e, Scope& s)
{
    if (e.op == "merge_action" && e.args.empty()) {
        // G6: a MERGE's RETURNING's (run_merge replaces it by its action's word).
        return sql_error_at("42601", "MERGE_ACTION() can only be used in the RETURNING list of a MERGE command", e.pos);
    }
    if (!e.over && !e.star && e.filter == nullptr && e.agg_order.empty() && user_named(e.op)) {
        const bool qualified = e.op.find('.') != std::string::npos;
        if (qualified || !e.arg_names.empty() || e.variadic >= 0) return user_func(e, s, false);
        if (user_before_catalog(e.op)) {
            // A search path naming pg_catalog after a schema of a function of
            // this name: that one first (K-R4: PostgreSQL's path order).
            auto u = user_func(e, s, false);
            if (u || sqlstate(u.error()) != "42883") return u;
            auto r = builtin_func(e, s);
            if (r || sqlstate(r.error()) != "42883") return r;
            return u;
        }
        auto r = builtin_func(e, s);
        if (r || sqlstate(r.error()) != "42883") return r;
        return user_func(e, s, false, &r.error());
    }
    return builtin_func(e, s);
}

Expected<BExprP> Binder::builtin_func(const Expr& e, Scope& s)
{
    if (!e.arg_names.empty() || e.variadic >= 0) {
        LOGOS_TRY(auto n, named_args(e, s));
        if (n->kind == EK::binary) return expr(*n, s);
        return func(*n, s);
    }
    if (e.over) {
        return window(e, s);
    }
    std::string name = e.op;   // pg_listening_channels() binds as unnest
    if (const auto dot = name.find('.'); dot != std::string::npos && !st_.schema_oid(name.substr(0, dot))) {
        // A schema-qualified name (the parser's pg_catalog's dropped): PostgreSQL's
        // check of the schema first.
        return sql_error("3F000", std::format("schema \"{}\" does not exist", name.substr(0, dot)));
    }

    // GROUPING(a, ...) (V6): over the groups; regroup makes it its bits.
    if (name == "grouping" && !e.star && !e.args.empty()) {
        if (!s.aggs) return sql_error("42803", std::format("grouping operations are not allowed in {}", s.no_aggs));
        if (e.args.size() > 31) return sql_error("54023", "GROUPING must have fewer than 32 arguments");
        auto r = mk(BK::call, SqlType{TypeId::int4});
        r->fn = Fn::grouping;
        for (const auto& a: e.args) {
            LOGOS_TRY(auto x, expr(*a, s));
            r->args.push_back(x);
            // The argument's position, for regroup's error.
            r->items.push_back(constant(Value::of_int(TypeId::int4, int64_t(a->pos)), SqlType{TypeId::int4}));
        }
        set_key(*r);
        if (s.has_grouping) {
            *s.has_grouping = true;
            if (!s.grouping_pos) s.grouping_pos = e.args[0]->pos;
        }
        return r;
    }

    if (name == "\x01array_set") {
        // G12: SET a[i][j] = v (sql_lower's): Fn::array_set (base, value,
        // then an index a dimension, or Fn::array_set_slice's (lo, hi) pairs,
        // ArrayNoBound for one not given).
        LOGOS_TRY(auto a, expr(*e.args[0], s));
        const std::string col = e.args[0]->kind == EK::column ? e.args[0]->text : std::string("?");
        LOGOS_TRY(auto v, expr(*e.args[1], s));
        return array_assignment(a, v, std::span<const ast::ExprP>(e.args.begin() + 2, e.args.end()), col, s);
    }

    if (name == "\x01set_error") return sql_error_at("42601", e.text, e.pos);
    if (name == "\x01merge_when") {
        // H-R1: a MERGE's WHEN condition (run_merge's): no aggregate, window
        // or set-returning function (PostgreSQL's EXPR_KIND_MERGE_WHEN).
        struct Restore {
            Scope& s;
            std::vector<SrfCall>* srfs;
            std::vector<AggSpec>* aggs;
            std::vector<WinSpec>* wins;
            const char* no;
            ~Restore()
            {
                s.srfs = srfs;
                s.aggs = aggs;
                s.wins = wins;
                s.no_aggs = no;
            }
        } restore{s, s.srfs, s.aggs, s.wins, s.no_aggs};
        s.srfs = nullptr;
        s.aggs = nullptr;
        s.wins = nullptr;
        s.no_aggs = "MERGE WHEN conditions";
        return expr(*e.args[0], s);
    }
    if (name == "\x01multiassign") {
        // H-R1: SET (a, b) = (SELECT ...): the sub-SELECT's row a record (one
        // subquery for its columns, PostgreSQL's MULTIEXPR), the column's field.
        const auto slash = e.text.find('/');
        const size_t k = std::stoul(e.text.substr(0, slash)), n = std::stoul(e.text.substr(slash + 1));
        const Expr& sq = *e.args[0];
        auto it = multi_subs_.find(&sq);
        if (it == multi_subs_.end()) {
            std::vector<BExprP> corr;
            LOGOS_TRY(auto plan, query(*sq.query, &s, &corr));
            LOGOS_TRY(plan, unknowns_as_text(plan));
            if (plan->types.size() != n) return sql_error_at("42601", "number of columns does not match number of values", sq.pos);
            std::vector<RecordField> fs;
            std::vector<BExprP> cols;
            for (size_t i = 0; i < n; i++) {
                fs.push_back({std::format("f{}", i + 1), plan->types[i]});
                cols.push_back(colref(int(i), plan->types[i]));
            }
            const SqlType rt{TypeId::record, record_shape(fs)};
            auto p = std::make_shared<Plan>();
            p->kind = PK::project;
            p->in = plan;
            p->types = {rt};
            p->names = {"row"};
            p->exprs.push_back(call(Fn::record_ctor, rt, std::move(cols)));
            auto sub = mk(BK::scalar_sub, rt);
            sub->sub = p;
            sub->args = std::move(corr);
            set_key(*sub);
            it = multi_subs_.emplace(&sq, sub).first;
        }
        const auto& rt = record_shape_fields(it->second->type.mod);
        return call(Fn::record_field, rt[k].type, {it->second, constant(Value::of_int(TypeId::int4, int64_t(k)), SqlType{TypeId::int4})});
    }

    if (name == "\x01field_set") {
        // G3c: UPDATE's SET c.f = v (sql_lower's): c's record, f replaced.
        LOGOS_TRY(auto r, expr(*e.args[0], s));
        const auto* tn = r->type.id == TypeId::record ? record_shape_name(r->type.mod) : nullptr;
        if (!tn) {
            return sql_error("42804", std::format("cannot assign to field \"{}\" of column \"{}\" because its type {} is not a composite type",
                                                  e.text, e.args[0]->kind == EK::column ? e.args[0]->text : std::string("?"), tname(r->type)));
        }
        const auto fields = record_shape_fields(r->type.mod);
        size_t i = 0;
        while (i < fields.size() && fields[i].name != e.text) i++;
        if (i == fields.size()) {
            return sql_error("42703", std::format("cannot assign to field \"{}\" of column \"{}\" because there is no such column in data type {}",
                                                  e.text, e.args[0]->kind == EK::column ? e.args[0]->text : std::string("?"), tn->name));
        }
        LOGOS_TRY(auto v, expr(*e.args[1], s));
        LOGOS_TRY(v, coerce_assign(v, fields[i].type, fields[i].name));
        return call(Fn::record_set, r->type, {r, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4}), v});
    }

    // Aggregates.
    if (auto afn = sql_agg_of(name)) {
        const AggFn fn = *afn;
        if (!s.aggs) {
            return sql_error("42803", std::format("aggregate functions are not allowed in {}", s.no_aggs));
        }
        if (s.in_agg) {
            return sql_error("42803", "aggregate function calls cannot be nested");
        }
        AggSpec spec;
        spec.fn = fn;
        spec.distinct = e.distinct;
        if (e.star) {
            if (fn != AggFn::count) {
                return sql_error("42883", std::format("function {}(*) does not exist", name));
            }
            spec.fn = AggFn::count_star;
            spec.type = SqlType{TypeId::int8};
        }
        else {
            if (e.args.size() != (fn == AggFn::string_agg || fn == AggFn::json_object_agg ? 2u : 1u)) {
                return sql_error("42883", std::format("function {} does not exist", name));
            }
            s.in_agg = true;
            auto a = expr(*e.args[0], s);
            auto a2 = e.args.size() > 1 ? expr(*e.args[1], s) : Expected<BExprP>(BExprP{});
            s.in_agg = false;
            LOGOS_TRY(spec.arg, std::move(a));
            LOGOS_TRY(spec.arg2, std::move(a2));
            BExprP raw = spec.arg, raw2 = spec.arg2;
            LOGOS_TRY_VOID(agg_type(spec, name));
            if (spec.distinct) {
                // DISTINCT needs the arguments' equality and sorts by them.
                if (fn == AggFn::json_agg || fn == AggFn::json_object_agg) {
                    if (is_unknown(raw)) {
                        LOGOS_TRY(raw, coerce(raw, SqlType{TypeId::text}));
                    }
                    if (raw2 && is_unknown(raw2)) {
                        LOGOS_TRY(raw2, coerce(raw2, SqlType{TypeId::text}));
                    }
                    spec.raw = raw;
                    spec.raw2 = raw2;
                }
                // At the argument, as PostgreSQL's.
                if (auto q = needs_equality(raw->type); !q) return Unexpected(with_position(std::move(q.error()), uint32_t(e.args[0]->pos)));
                if (raw2) {
                    if (auto q = needs_equality(raw2->type); !q) return Unexpected(with_position(std::move(q.error()), uint32_t(e.args[1]->pos)));
                }
            }
        }
        for (const auto& o: e.agg_order) {
            s.in_agg = true;
            auto k = expr(*o.expr, s);
            s.in_agg = false;
            LOGOS_TRY(auto ke, std::move(k));
            if (is_unknown(ke)) {
                LOGOS_TRY(ke, coerce(ke, SqlType{TypeId::text}));
            }
            if (auto q = needs_order(ke->type); !q) return Unexpected(with_position(std::move(q.error()), uint32_t(o.expr->pos)));
            LOGOS_TRY_VOID(key_collation_ok(*ke, o.expr->pos));   // G15
            if (spec.distinct && !(spec.arg && ke->key == (spec.raw ? spec.raw : spec.arg)->key)) {
                return sql_error("42P10", "in an aggregate with DISTINCT, ORDER BY expressions must appear in argument list");
            }
            spec.order.push_back(ke);
            spec.desc.push_back(o.desc);
            spec.nulls_first.push_back(o.nulls == 0 ? o.desc : o.nulls == 1);
        }
        // PostgreSQL sorts a DISTINCT aggregate's input to remove the
        // duplicates: array_agg's and string_agg's results are in its order
        // (Q-R6).
        if (spec.distinct && spec.order.empty() && spec.arg && (fn == AggFn::array_agg || fn == AggFn::string_agg)) {
            spec.order.push_back(spec.arg);
            spec.desc.push_back(false);
            spec.nulls_first.push_back(false);
        }
        // json_agg's and json_object_agg's too, by the arguments (Q-R23).
        if (spec.distinct && spec.order.empty() && spec.raw) {
            for (const auto& k: {spec.raw, spec.raw2}) {
                if (!k) continue;
                spec.order.push_back(k);
                spec.desc.push_back(false);
                spec.nulls_first.push_back(false);
            }
        }
        if (e.filter) {
            s.in_agg = true;
            auto f = expr(*e.filter, s);
            s.in_agg = false;
            LOGOS_TRY(spec.filter, std::move(f));
            LOGOS_TRY(spec.filter, boolean(spec.filter, "FILTER"));
        }
        // G15: the arguments' collation (string_agg's two, min's one) the
        // result's; explicit ones that differ fail.
        CollState agg_coll;
        if (spec.arg) coll_merge(agg_coll, coll_state(*spec.arg));
        if (spec.arg2) coll_merge(agg_coll, coll_state(*spec.arg2));
        if (agg_coll.how == CollClash) {
            auto err = sql_error("42P21", std::format("collation mismatch between explicit collations \"{}\" and \"{}\"",
                                                      collation_desc(agg_coll.coll).name, collation_desc(agg_coll.coll2).name));
            if (agg_coll.pos2) return Unexpected(with_position(std::move(err.error()), agg_coll.pos2));
            return err;
        }
        if (collatable(spec.type) && agg_coll.how) spec.type.coll = agg_coll.how == CollConflict ? CollIndeterminate : agg_coll.coll;
        auto r = mk(BK::agg, spec.type);
        if (agg_coll.how == CollExplicit && collatable(spec.type)) {
            r->coll_how = CollExplicit;
            r->coll_pos = agg_coll.pos;
        }
        r->index = int(s.aggs->size());
        s.aggs->push_back(std::move(spec));
        set_key(*r);
        return r;
    }

    if (e.filter) {
        return sql_error("42809", std::format("FILTER specified, but {} is not an aggregate function", name));
    }
    if (!e.agg_order.empty()) {
        return sql_error("42809", std::format("ORDER BY specified, but {} is not an aggregate function", name));
    }
    std::vector<BExprP> args;
    for (const auto& a: e.args) {
        LOGOS_TRY(auto b, expr(*a, s));
        args.push_back(b);
    }
    auto sig = [&] {
        std::string r = name + "(";
        for (size_t i = 0; i < args.size(); i++) {
            r += (i ? ", " : "") + tname(args[i]->type);
        }
        return r + ")";
    };
    auto nofn = [&] { return missing_function(sig(), name, args.size()); };
    auto arity = [&](size_t lo, size_t hi) { return args.size() >= lo && args.size() <= hi; };

    if (name == "json_populate_recordset" || name == "jsonb_populate_recordset") {
        // PB1: a record of the base's type a row.
        if (!s.srfs) return sql_error("0A000", std::format("set-returning functions are not allowed in {}", s.no_aggs));
        if (args.size() != 2) return nofn();
        const SqlType jt{name.starts_with("jsonb") ? TypeId::jsonb : TypeId::json};
        if (is_unknown(args[0])) return sql_error("42804", "could not determine polymorphic type because input has type unknown");
        if (args[0]->type.id != TypeId::record) return sql_error("22023", std::format("first argument of {} must be a row type", name));
        if (record_shape_fields(args[0]->type.mod).empty()) return no_row_type(name);
        if (!(is_unknown(args[1]) || args[1]->type.id == jt.id)) return nofn();
        LOGOS_TRY(args[1], coerce(args[1], jt));
        SrfCall c;
        c.kind = SrfCall::Kind::json_record;
        c.jrec = uint8_t(json_record_fn(name));
        c.shape = args[0]->type.mod;
        c.type = args[0]->type;
        c.args = std::move(args);
        auto r = mk(BK::srf, c.type);
        r->index = int(s.srfs->size());
        r->name = name;
        s.srfs->push_back(std::move(c));
        set_key(*r);
        return r;
    }
    if (name == "jsonb_populate_record_valid" && args.size() == 2) {
        // PB1 (PostgreSQL 17): whether jsonb_populate_record would make the
        // row without an error of its input (22xxx).
        if (is_unknown(args[0])) return sql_error("42804", "could not determine polymorphic type because input has type unknown");
        if (args[0]->type.id != TypeId::record) return sql_error("22023", std::format("first argument of {} must be a row type", name));
        if (record_shape_fields(args[0]->type.mod).empty()) return no_row_type(name);
        if (!(is_unknown(args[1]) || args[1]->type.id == TypeId::jsonb)) return nofn();
        LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::jsonb}));
        auto rec = json_call_expr(JsonFn::populate_record, args[0]->type, {args[0], args[1]});
        return call(Fn::valid_or_false, SqlType{TypeId::boolean}, {std::move(rec)});
    }
    // Set-returning functions: the select list's (P3), a column of the
    // project_set node each.
    if (name == "pg_listening_channels" && args.empty()) {
        // unnest of the session's channels' array.
        name = "unnest";
        args.push_back(call(Fn::listening_channels, SqlType::array_of(SqlType{TypeId::text}), {}));
    }
    // regexp_split_to_table: unnest of regexp_split_to_array; regexp_matches:
    // a text[] a match (docs/sql-regex-design.md, R2).
    if ((name == "regexp_split_to_table" || name == "regexp_matches") && arity(2, 3)) {
        for (auto& a: args) {
            if (!(is_unknown(a) || is_string(a->type.id))) return nofn();
            if (a->type.id != TypeId::text) {
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
            }
        }
        if (name == "regexp_split_to_table") {
            name = "unnest";
            args = {call(Fn::regexp_split_table, SqlType::array_of(SqlType{TypeId::text}), std::move(args))};
        }
        else {
            if (!s.srfs) {
                return sql_error("0A000", std::format("set-returning functions are not allowed in {}", s.no_aggs));
            }
            SrfCall c;
            c.kind = SrfCall::Kind::regexp_matches;
            c.type = SqlType::array_of(SqlType{TypeId::text});
            c.args = std::move(args);
            auto r = mk(BK::srf, c.type);
            r->index = int(s.srfs->size());
            r->name = name;
            s.srfs->push_back(std::move(c));
            set_key(*r);
            return r;
        }
    }
    const auto jsrf = json_srf_of(name);
    std::string srf_name = name;
    if (name == "generate_subscripts") {   // G12: generate_series over the dimension's bounds
        if (args.size() < 2 || args.size() > 3) return nofn();
        LOGOS_TRY(bool ok, subscripts_as_series(args));
        if (!ok) return nofn();
        name = "generate_series";
    }
    {
        LOGOS_TRY(bool r, range_srf(name, args));   // G14
        (void)r;
    }
    if (name == "string_to_table" && (args.size() == 2 || args.size() == 3)) {   // unnest(string_to_array(...))
        bool f = false;
        LOGOS_TRY(auto sa, array_func("string_to_array", args, f));
        if (!f || !sa) return nofn();
        args = {sa};
        name = "unnest";
    }
    const auto tsrf = tsearch::srf_of(name);
    if (name == "generate_series" || name == "unnest" || name == "information_schema._pg_expandarray"
        || name == "pg_partition_ancestors" || name == "pg_partition_tree" || name == "aclexplode" || name == "pg_options_to_table" || jsrf || tsrf) {
        SrfCall c;
        if (tsrf) {   // FTS2: ts_parse, ts_token_type, ts_debug, ts_stat: a record a row
            LOGOS_TRY_VOID(ts_srf_args(uint8_t(*tsrf), name, args));
            c.kind = SrfCall::Kind::tsearch;
            c.tsrf = uint8_t(*tsrf);
            c.type = SqlType{TypeId::record, record_shape(tsearch::srf_columns(*tsrf))};
        }
        else if (name == "aclexplode") {   // CL7: a record a privilege
            if (!arity(1, 1)) return nofn();
            const SqlType acls = SqlType::array_of(SqlType{TypeId::aclitem});
            if (!is_unknown(args[0]) && !(args[0]->type == acls)) return nofn();
            LOGOS_TRY(args[0], coerce(args[0], acls));
            c.kind = SrfCall::Kind::aclexplode;
            const auto cols = aclexplode_columns();
            c.type = SqlType{TypeId::record, record_shape(cols)};
        }
        else if (name == "pg_options_to_table") {   // PB5: a record an option
            if (!arity(1, 1)) return nofn();
            const SqlType texts = SqlType::array_of(SqlType{TypeId::text});
            if (!is_unknown(args[0]) && !(args[0]->type == texts)) return nofn();
            LOGOS_TRY(args[0], coerce(args[0], texts));
            c.kind = SrfCall::Kind::aclexplode;
            c.tsrf = 1;
            c.type = SqlType{TypeId::record, record_shape(options_table_columns())};
        }
        else if (jsrf && jsrf->first == JsonSrf::path_query) {
            LOGOS_TRY(args, json_path_args(name, std::move(args)));
            c.kind = SrfCall::Kind::json;
            c.jsrf = jsrf->first;
            c.type = SqlType{TypeId::jsonb};
        }
        else if (jsrf) {
            if (!arity(1, 1)) return nofn();
            const SqlType jt{jsrf->second ? TypeId::jsonb : TypeId::json};
            if (!is_unknown(args[0]) && args[0]->type.id != jt.id) return nofn();
            LOGOS_TRY(args[0], coerce(args[0], jt));
            c.kind = SrfCall::Kind::json;
            c.jsrf = jsrf->first;
            const auto cols = json_srf_columns(jsrf->first, jt);
            if (cols.size() == 1) c.type = cols[0].type;
            else c.type = SqlType{TypeId::record, record_shape(cols)};
        }
        else if (name == "pg_partition_ancestors" || name == "pg_partition_tree") {
            // P1b: a relation's ancestors (itself first), its tree's members;
            // no rows for one in no tree (psql's \d asks it of every table).
            if (!arity(1, 1)) return nofn();
            if (is_unknown(args[0])) {   // regclass's input: a name
                LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::regclass}));
            }
            if (is_integer(args[0]->type.id) || is_reg(args[0]->type.id)) {
                LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::oid}));
            }
            if (args[0]->type.id != TypeId::oid) return nofn();
            c.kind = SrfCall::Kind::partition;
            c.tsrf = name == "pg_partition_tree" ? 1 : 0;
            c.type = c.tsrf ? SqlType{TypeId::record, record_shape(partition_tree_columns())} : SqlType{TypeId::regclass};
        }
        else if (name == "generate_series") {
            if (!arity(2, 3)) return nofn();
            TypeId rt = TypeId::int4;
            const auto ts = timestamp_series(args);
            if (ts) {
                rt = *ts;
            }
            else for (const auto& a: args) {
                const TypeId id = a->type.id;
                if (!(is_integer(id) || id == TypeId::numeric || id == TypeId::unknown)) return nofn();
                if (id == TypeId::int8 && rt == TypeId::int4) rt = TypeId::int8;
                if (id == TypeId::numeric) rt = TypeId::numeric;
            }
            for (size_t i = 0; i < args.size(); i++) {
                LOGOS_TRY(args[i], coerce(args[i], SqlType{ts && i == 2 ? TypeId::interval : rt}));
            }
            c.kind = SrfCall::Kind::series;
            c.type = SqlType{rt};
        }
        else if (name == "unnest" && args.size() == 1 && args[0]->type.id == TypeId::tsvector) {
            // FTS1: a record a lexeme
            c.kind = SrfCall::Kind::tsearch;
            c.type = SqlType{TypeId::record, record_shape(tsearch::unnest_columns())};
        }
        else {
            if (args.size() != 1 || args[0]->type.id != TypeId::array) return nofn();
            SqlType et = args[0]->type.element();
            if (et.id == TypeId::unknown) et = SqlType{TypeId::text};
            if (name == "unnest") {
                c.kind = SrfCall::Kind::unnest;
                c.type = et;
            }
            else {
                c.kind = SrfCall::Kind::expand_array;
                const RecordField fs[] = {{"x", et}, {"n", SqlType{TypeId::int4}}};
                c.type = SqlType{TypeId::record, record_shape(fs)};
            }
        }
        if (!s.srfs) {
            return sql_error("0A000", std::format("set-returning functions are not allowed in {}", s.no_aggs));
        }
        c.args = std::move(args);
        auto r = mk(BK::srf, c.type);
        r->index = int(s.srfs->size());
        r->name = srf_name;
        s.srfs->push_back(std::move(c));
        set_key(*r);
        return r;
    }
    {
        // FTS1: tsvector's and tsquery's functions.
        LOGOS_TRY(auto r, ts_func(name, args));
        if (r) return r;
    }
    auto numeric_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i])) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::float8}));
        }
        if (!is_numeric_category(args[i]->type.id)) {
            return nofn();
        }
        return {};
    };
    auto text_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i]) || is_string(args[i]->type.id) || args[i]->type.id == TypeId::char_) {
            if (args[i]->type.id != TypeId::text) {
                LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::text}));
            }
            return {};
        }
        return nofn();
    };
    auto int_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i]) || is_integer(args[i]->type.id)) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::int4}));
            return {};
        }
        return nofn();
    };

    {
        bool found = false;
        auto r = array_func(name, args, found);
        if (found) return r;
        auto j = json_func(name, args, found);
        if (found) return j;
    }
    if (name == "coalesce" || name == "greatest" || name == "least") {
        if (args.empty()) return nofn();
        std::vector<uint32_t> apos;
        for (const auto& a: e.args) apos.push_back(uint32_t(a->pos));
        LOGOS_TRY(args, unify(std::move(args), name == "coalesce" ? "COALESCE" : name == "greatest" ? "GREATEST" : "LEAST", apos));
        const Fn fn = name == "coalesce" ? Fn::coalesce : name == "greatest" ? Fn::greatest : Fn::least;
        const SqlType t = args[0]->type;
        return call(fn, t, std::move(args));
    }
    if (name == "nullif" && arity(2, 2)) {
        // PostgreSQL returns the `=` operator's left operand (Q-R31): promoted
        // where the operator needs it (nullif(1, 1.5) numeric), the first
        // argument itself where a cross-type operator compares (int4 = int8,
        // float4 = float8, date = timestamp): then the third argument here.
        LOGOS_TRY(auto eq, binop("=", args[0], args[1]));
        const TypeId a0 = args[0]->type.id, l = eq->args[0]->type.id;
        if (a0 == TypeId::unknown || a0 == l) return call(Fn::nullif, eq->args[0]->type, eq->args);
        auto datetime = [](TypeId x) { return x == TypeId::date || x == TypeId::timestamp || x == TypeId::timestamptz; };
        auto floating = [](TypeId x) { return x == TypeId::float4 || x == TypeId::float8; };
        const bool cross = (is_integer(a0) && is_integer(l)) || (floating(a0) && floating(l)) || (datetime(a0) && datetime(l));
        if (!cross) return call(Fn::nullif, eq->args[0]->type, eq->args);
        return call(Fn::nullif, args[0]->type, {eq->args[0], eq->args[1], args[0]});
    }
    if (name == "abs" && arity(1, 1)) {
        LOGOS_TRY_VOID(numeric_arg(0));
        {
            const SqlType t0{args[0]->type.id};   // a function's result has no typmod
            return call(Fn::abs, t0, std::move(args));
        }
    }
    if (name == "sign" && arity(1, 1)) {
        LOGOS_TRY_VOID(numeric_arg(0));
        if (is_integer(args[0]->type.id) || args[0]->type.id == TypeId::float4) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::float8}));
        }
        {
            const SqlType t0{args[0]->type.id};   // a function's result has no typmod
            return call(Fn::sign, t0, std::move(args));
        }
    }
    if ((name == "round" || name == "trunc") && arity(1, 2)) {
        LOGOS_TRY_VOID(numeric_arg(0));
        const Fn fn = name == "round" ? Fn::round : Fn::trunc;
        if (args.size() == 2) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::numeric}));
            LOGOS_TRY_VOID(int_arg(1));
            return call(fn, SqlType{TypeId::numeric}, std::move(args));
        }
        if (args[0]->type.id != TypeId::numeric) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::float8}));
        }
        {
            const SqlType t0{args[0]->type.id};   // a function's result has no typmod
            return call(fn, t0, std::move(args));
        }
    }
    if ((name == "ceil" || name == "ceiling" || name == "floor") && arity(1, 1)) {
        LOGOS_TRY_VOID(numeric_arg(0));
        if (args[0]->type.id != TypeId::numeric) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::float8}));
        }
        {
            const SqlType t0{args[0]->type.id};   // a function's result has no typmod
            return call(name == "floor" ? Fn::floor : Fn::ceil, t0, std::move(args));
        }
    }
    if ((name == "sqrt" || name == "exp" || name == "ln") && arity(1, 1)) {
        LOGOS_TRY_VOID(numeric_arg(0));
        if (args[0]->type.id != TypeId::numeric) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::float8}));
        }
        {
            const SqlType t0{args[0]->type.id};   // a function's result has no typmod
            return call(name == "sqrt" ? Fn::sqrt : name == "exp" ? Fn::exp : Fn::ln, t0, std::move(args));
        }
    }
    // An untyped argument beside a numeric is a numeric (power(numeric,
    // numeric)); beside an integer, mod's is that integer.
    auto like_other = [&](bool ints) -> Expected<void> {
        for (size_t i = 0; i < 2; i++) {
            const auto& o = args[1 - i];
            if (is_unknown(args[i]) && !is_unknown(o) && (o->type.id == TypeId::numeric || (ints && is_integer(o->type.id)))) {
                LOGOS_TRY(args[i], coerce(args[i], unmodified(o->type)));
            }
        }
        return {};
    };
    if ((name == "power" || name == "pow") && arity(2, 2)) {
        LOGOS_TRY_VOID(like_other(false));
        LOGOS_TRY_VOID(numeric_arg(0));
        LOGOS_TRY_VOID(numeric_arg(1));
        return binop("^", args[0], args[1]);
    }
    if (name == "mod" && arity(2, 2)) {
        LOGOS_TRY_VOID(like_other(true));
        LOGOS_TRY_VOID(numeric_arg(0));
        LOGOS_TRY_VOID(numeric_arg(1));
        return binop("%", args[0], args[1]);
    }
    if (std::ranges::any_of(args, [](const BExprP& x) { return is_bitstring(x->type.id); })) [[unlikely]] {
        LOGOS_TRY(auto r, bit_func(name, args));
        if (r) return r;
    }
    if ((name == "length" || name == "octet_length" || name == "md5") && arity(1, 1) && args[0]->type.id == TypeId::bytea) {
        if (name == "md5") return call(Fn::md5, SqlType{TypeId::text}, std::move(args));
        return call(Fn::octet_length, SqlType{TypeId::int4}, std::move(args));
    }
    if ((name == "pg_relation_size" || name == "pg_table_size" || name == "pg_indexes_size" ||
         name == "pg_total_relation_size" || name == "memoria_large_values") && arity(1, 1)) {
        // regclass: a name, or an OID (psql's \dt+ passes pg_class.oid).
        // A name is read as regclass reads one (Q-R19: the raw text was the
        // name, "a.b" quoted or 'G' not folded).
        if (!(is_integer(args[0]->type.id) || args[0]->type.id == TypeId::oid || is_reg(args[0]->type.id))) {
            LOGOS_TRY_VOID(text_arg(0));
            args[0] = call(Fn::reg_in, SqlType{TypeId::regclass}, {args[0]});
        }
        LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::oid}));
        const RelPart part = name == "pg_indexes_size" ? RelPart::indexes
                           : name == "pg_total_relation_size" ? RelPart::total
                           : name == "pg_table_size" ? RelPart::table
                           : name == "memoria_large_values" ? RelPart::large_count : RelPart::heap;
        args.push_back(constant(Value::of_int(TypeId::int4, int64_t(part)), SqlType{TypeId::int4}));
        return call(Fn::relation_size, SqlType{TypeId::int8}, std::move(args));
    }
    if (name == "pg_database_size" && arity(1, 1)) {
        // name or oid (A-R9: psql's \l+ reads it).
        if (is_integer(args[0]->type.id) || args[0]->type.id == TypeId::oid) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::oid}));
        }
        else {
            LOGOS_TRY_VOID(text_arg(0));
        }
        return call(Fn::database_size, SqlType{TypeId::int8}, std::move(args));
    }
    if (name == "octet_length" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::octet_length, SqlType{TypeId::int4}, std::move(args));
    }
    // Dates, times, intervals and bytes (R5).
    auto temporal_arg = [&](size_t i, bool date_as_ts) -> Expected<void> {
        if (is_unknown(args[i])) {
            return sql_error("42725", std::format("function {} is not unique", sig()));
        }
        const TypeId t = args[i]->type.id;
        if (!is_datetime(t) && t != TypeId::interval) return nofn();
        if (date_as_ts && t == TypeId::date) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::timestamp}));
        }
        return {};
    };
    auto float_arg = [&](size_t i) -> Expected<void> {
        LOGOS_TRY_VOID(numeric_arg(i));
        LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::float8}));
        return {};
    };
    auto iv_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i])) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::interval}));
        }
        if (args[i]->type.id != TypeId::interval) return nofn();
        return {};
    };
    if ((name == "extract" || name == "date_part") && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(temporal_arg(1, name == "date_part"));
        if (name == "extract") return call(Fn::extract, SqlType{TypeId::numeric}, std::move(args));
        return call(Fn::date_part, SqlType{TypeId::float8}, std::move(args));
    }
    if (name == "date_trunc" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(temporal_arg(1, false));
        const TypeId t = args[1]->type.id;
        if (t == TypeId::time) return nofn();
        if (t == TypeId::date) {
            LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::timestamptz}));
        }
        const SqlType rt{args[1]->type.id};
        return call(Fn::date_trunc, rt, std::move(args));
    }
    if (name == "isfinite" && arity(1, 1)) {
        // G9: isfinite(date | timestamp | timestamptz | interval); an
        // unknown: ambiguous, as PostgreSQL's.
        if (is_unknown(args[0])) return sql_error_detail_hint("42725", std::format("function {} is not unique", sig()),
                                                              "", "Could not choose a best candidate function. You might need to add explicit type casts.");
        const TypeId t = args[0]->type.id;
        if (t != TypeId::date && t != TypeId::timestamp && t != TypeId::timestamptz && t != TypeId::interval) return nofn();
        return call(Fn::isfinite_fn, SqlType{TypeId::boolean}, std::move(args));
    }
    if (name == "timezone" && arity(1, 2)) {
        // G9: AT TIME ZONE and AT LOCAL (PostgreSQL's timestamp_zone,
        // timestamptz_zone, their interval forms): an unknown or a date value
        // is a timestamptz (the preferred type); time's are timetz's (none here).
        const size_t v = args.size() - 1;
        auto missing = [&] { return missing_function((e.qual.empty() ? "" : e.qual + ".") + sig(), name, args.size()); };
        {
            const TypeId t = args[v]->type.id;
            if (!is_unknown(args[v]) && t != TypeId::date && t != TypeId::time && t != TypeId::timestamp && t != TypeId::timestamptz) {
                return missing();
            }
        }
        if (v == 1) {
            if (is_unknown(args[0])) {
                LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::text}));
            }
            const TypeId z = args[0]->type.id;
            if (z != TypeId::text && z != TypeId::varchar && z != TypeId::bpchar && z != TypeId::name && z != TypeId::interval) return missing();
            if (z != TypeId::interval && z != TypeId::text) {
                LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::text}));
            }
        }
        if (is_unknown(args[v]) || args[v]->type.id == TypeId::date) {
            LOGOS_TRY(args[v], coerce(args[v], SqlType{TypeId::timestamptz}));
        }
        const TypeId t = args[v]->type.id;
        if (t == TypeId::time) return sql_error("0A000", "time with time zone is not supported (AT TIME ZONE of a time)");
        if (t != TypeId::timestamp && t != TypeId::timestamptz) return missing();
        return call(Fn::timezone_fn, SqlType{t == TypeId::timestamp ? TypeId::timestamptz : TypeId::timestamp}, std::move(args));
    }
    // The session's facts and settings (docs/sql-pg-compat-design.md, P4).
    auto fact = [&](SessionFact f, SqlType t) -> Expected<BExprP> {
        args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(f)), SqlType{TypeId::int4}));
        return call(Fn::session_fact, t, std::move(args));
    };
    if ((name == "current_user" || name == "user" || name == "current_role") && arity(0, 0)) {
        return fact(SessionFact::user, SqlType{TypeId::name});
    }
    if (name == "session_user" && arity(0, 0)) return fact(SessionFact::session_user, SqlType{TypeId::name});
    if ((name == "current_database" || name == "current_catalog") && arity(0, 0)) {
        return fact(SessionFact::database, SqlType{TypeId::name});
    }
    if (name == "current_schema" && arity(0, 0)) {
        return fact(SessionFact::schema, SqlType{TypeId::name});
    }
    if (name == "current_schemas" && arity(1, 1)) {
        LOGOS_TRY(args[0], boolean(args[0], "current_schemas"));
        return fact(SessionFact::schemas, SqlType::array_of(SqlType{TypeId::name}));
    }
    if (name == "version" && arity(0, 0)) {
        return fact(SessionFact::version, SqlType{TypeId::text});
    }
    if (name == "current_setting" && arity(1, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        if (args.size() == 2) {
            LOGOS_TRY(args[1], boolean(args[1], "current_setting"));
        }
        return call(Fn::current_setting, SqlType{TypeId::text}, std::move(args));
    }
    // R1 (docs/sql-fts-extensions-design.md): pg_trgm's functions, while the
    // extension is on (in its schema, or by the search path).
    if (auto tfo = trgm_function(name); !tfo && name.find('.') == std::string::npos && !user_named(name)) {
        // N-R1: pg_trgm's function in a schema off the search path: PostgreSQL's DETAIL.
        static constexpr std::string_view Names[] = {"similarity", "word_similarity", "strict_word_similarity", "similarity_dist",
            "similarity_op", "word_similarity_op", "word_similarity_commutator_op", "word_similarity_dist_op",
            "word_similarity_dist_commutator_op", "strict_word_similarity_op", "strict_word_similarity_commutator_op",
            "strict_word_similarity_dist_op", "strict_word_similarity_dist_commutator_op", "show_limit", "set_limit", "show_trgm"};
        if (std::ranges::contains(Names, name) && st_.extension("pg_trgm")) {
            return sql_error_detail_hint("42883", std::format("function {} does not exist", sig()),
                                         "A function of that name exists, but it is not in the search_path.",
                                         "");
        }
    }
    else if (tfo) {
        const auto tf = *tfo;
        auto texts = [&](size_t n) -> Expected<void> {
            for (size_t i = 0; i < n; i++) {
                LOGOS_TRY_VOID(text_arg(i));
            }
            return {};
        };
        const SqlType float4{TypeId::float4};
        if (tf.second == 0 && args.empty()) return call(tf.first, float4, std::move(args));
        if (tf.second == 1 && args.size() == 1) {
            if (tf.first == Fn::trgm_set_limit) {
                LOGOS_TRY(args[0], coerce(args[0], float4));
                return call(tf.first, float4, std::move(args));
            }
            LOGOS_TRY_VOID(texts(1));
            return call(tf.first, SqlType::array_of(SqlType{TypeId::text}), std::move(args));
        }
        if (tf.second >= 2 && args.size() == 2) {
            LOGOS_TRY_VOID(texts(2));
            return call(tf.first, tf.second == 2 ? float4 : SqlType{TypeId::boolean}, std::move(args));
        }
    }
    // PostgreSQL's regexp_* (docs/sql-regex-design.md, R2): text arguments, the
    // positions and counts int4; regexp_replace's 4th an int (a start) or text (flags).
    if (name.starts_with("regexp_")) {
        const auto textual = [&](size_t i) { return is_unknown(args[i]) || is_string(args[i]->type.id); };
        auto ints = [&](std::initializer_list<size_t> at) -> Expected<void> {
            for (size_t i: at) {
                if (i < args.size()) {
                    LOGOS_TRY_VOID(int_arg(i));
                }
            }
            return {};
        };
        auto texts = [&](std::initializer_list<size_t> at) -> Expected<void> {
            for (size_t i: at) {
                if (i < args.size()) {
                    LOGOS_TRY_VOID(text_arg(i));
                }
            }
            return {};
        };
        const SqlType text{TypeId::text}, int4{TypeId::int4};
        if ((name == "regexp_match" || name == "regexp_split_to_array") && arity(2, 3)) {
            LOGOS_TRY_VOID(texts({0, 1, 2}));
            return call(name == "regexp_match" ? Fn::regexp_match : Fn::regexp_split, SqlType::array_of(text), std::move(args));
        }
        if (name == "regexp_like" && arity(2, 3)) {
            LOGOS_TRY_VOID(texts({0, 1, 2}));
            return call(Fn::regexp_like, SqlType{TypeId::boolean}, std::move(args));
        }
        if (name == "regexp_replace" && arity(3, 6)) {
            LOGOS_TRY_VOID(texts({0, 1, 2}));
            if (args.size() == 4 && textual(3)) {   // an unknown literal: the flags (PostgreSQL's choice)
                LOGOS_TRY_VOID(text_arg(3));
            }
            else {
                LOGOS_TRY_VOID(ints({3, 4}));
                LOGOS_TRY_VOID(texts({5}));
            }
            return call(Fn::regexp_replace, text, std::move(args));
        }
        if (name == "regexp_count" && arity(2, 4)) {
            LOGOS_TRY_VOID(texts({0, 1, 3}));
            LOGOS_TRY_VOID(ints({2}));
            return call(Fn::regexp_count, int4, std::move(args));
        }
        if (name == "regexp_instr" && arity(2, 7)) {
            LOGOS_TRY_VOID(texts({0, 1, 5}));
            LOGOS_TRY_VOID(ints({2, 3, 4, 6}));
            return call(Fn::regexp_instr, int4, std::move(args));
        }
        if (name == "regexp_substr" && arity(2, 6)) {
            LOGOS_TRY_VOID(texts({0, 1, 4}));
            LOGOS_TRY_VOID(ints({2, 3, 5}));
            return call(Fn::regexp_substr, text, std::move(args));
        }
    }
    if (name == "msql_backend_thread" && arity(0, 0)) {
        return call(Fn::backend_thread, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "msql_set_domains" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::set_domains, SqlType{TypeId::text}, std::move(args));
    }
    // Sequences (docs/sql-sequences-design.md, SQ1): a regclass, or a name
    // read as regclass reads one ('s', 'public.s').
    {
        const bool seqfn = name == "nextval" || name == "currval" || name == "setval" || name == "pg_sequence_last_value";
        if (seqfn && arity(1, name == "setval" ? 3 : 1) && (name != "setval" || args.size() >= 2)) {
            // A literal name: its sequence's OID now (PostgreSQL's 's'::regclass
            // constant, resolved when parsed: its error at the literal, a
            // serial default's row costs no lookup). A change of the catalog
            // binds the statement again.
            // 'name'::regclass too (SQ3: a serial's and an identity's default,
            // nextval_default's: was looked up at each row, 12k instructions).
            BExprP a0 = args[0];
            if (a0->kind == BK::call && a0->fn == Fn::reg_in && a0->type.id == TypeId::regclass && a0->args.size() == 1
                && a0->args[0]->kind == BK::constant) {
                a0 = a0->args[0];
            }
            if (a0->kind == BK::constant && !a0->val.null && (a0->type.id == TypeId::unknown || is_string(a0->type.id))) {
                need_literal_schema(*a0);   // H-R5
                std::vector<Value> none;
                Ctx c{&st_, pool_, none, {}, {}, {}};
                auto v = reg_in(Value::of_text(TypeId::text, a0->val.s), TypeId::regclass, c);
                if (!v) {
                    if (auto it = literal_pos_.find(a0.get()); it != literal_pos_.end() && !view_depth_) {
                        return Unexpected(with_position(std::move(v.error()), it->second.second));
                    }
                    return Unexpected(std::move(v.error()));
                }
                args[0] = constant(Value::of_int(TypeId::oid, int64_t(reg_oid(v->s))), SqlType{TypeId::oid});
            }
            if (!(is_integer(args[0]->type.id) || args[0]->type.id == TypeId::oid || is_reg(args[0]->type.id))) {
                LOGOS_TRY_VOID(text_arg(0));
                args[0] = call(Fn::reg_in, SqlType{TypeId::regclass}, {args[0]});
            }
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::oid}));
            if (name == "setval") {
                if (is_unknown(args[1]) || is_integer(args[1]->type.id)) {
                    LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::int8}));
                }
                else {
                    return nofn();
                }
                if (args.size() > 2) {
                    LOGOS_TRY(args[2], coerce(args[2], SqlType{TypeId::boolean}));
                }
                writes_sequences = true;
                return call(Fn::setval, SqlType{TypeId::int8}, std::move(args));
            }
            const Fn f = name == "nextval" ? Fn::nextval : name == "currval" ? Fn::currval : Fn::seq_last_value;
            if (f == Fn::nextval) writes_sequences = true;
            return call(f, SqlType{TypeId::int8}, std::move(args));
        }
        if (name == "lastval" && arity(0, 0)) return call(Fn::lastval, SqlType{TypeId::int8}, std::move(args));
        if (name == "pg_get_serial_sequence" && arity(2, 2)) {
            for (auto& x: args) {
                LOGOS_TRY(x, coerce(x, SqlType{TypeId::text}));
            }
            return call(Fn::serial_sequence, SqlType{TypeId::text}, std::move(args));
        }
    }
    if (name.starts_with("pg_advisory_") || name.starts_with("pg_try_advisory_")) {
        // G13: advisory locks (docs/sql-pg-gaps-design.md).
        static const std::pair<std::string_view, int64_t> fns[] = {
            {"pg_advisory_lock", AdvExcl}, {"pg_advisory_lock_shared", 0},
            {"pg_try_advisory_lock", AdvExcl | AdvTry}, {"pg_try_advisory_lock_shared", AdvTry},
            {"pg_advisory_xact_lock", AdvExcl | AdvXact}, {"pg_advisory_xact_lock_shared", AdvXact},
            {"pg_try_advisory_xact_lock", AdvExcl | AdvXact | AdvTry}, {"pg_try_advisory_xact_lock_shared", AdvXact | AdvTry},
            {"pg_advisory_unlock", AdvExcl | AdvUnlock}, {"pg_advisory_unlock_shared", AdvUnlock},
            {"pg_advisory_unlock_all", AdvAll}};
        const auto* f = std::ranges::find_if(fns, [&](const auto& x) { return x.first == name; });
        if (f != std::end(fns)) {
            const int64_t flags = f->second;
            if (flags == AdvAll ? !args.empty() : (args.size() != 1 && args.size() != 2)) return nofn();
            for (auto& a: args) {
                if (!is_unknown(a) && !is_integer(a->type.id)) return nofn();
                if (args.size() == 2 && a->type.id == TypeId::int8) return nofn();   // (int4, int4) only
                LOGOS_TRY(a, coerce(a, SqlType{args.size() == 1 ? TypeId::int8 : TypeId::int4}));
            }
            args.insert(args.begin(), constant(Value::of_int(TypeId::int8, flags), SqlType{TypeId::int8}));
            // PostgreSQL's void (the lock functions'): its text is empty, pg_sleep's.
            const bool returns_bool = flags & (AdvTry | AdvUnlock);
            auto r = call(Fn::advisory, SqlType{returns_bool ? TypeId::boolean : TypeId::text}, std::move(args));
            // Volatile: each call its own (random()'s).
            auto c = std::make_shared<BExpr>(*r);
            c->key += std::format("#{}", reinterpret_cast<uintptr_t>(c.get()));
            return c;
        }
    }
    if (name == "pg_sleep" && arity(1, 1)) {
        LOGOS_TRY_VOID(float_arg(0));
        // PostgreSQL's void: its text is empty (the engine has no void type).
        return call(Fn::sleep, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_cancel_backend" && arity(1, 1)) {
        LOGOS_TRY_VOID(int_arg(0));
        return call(Fn::cancel_backend, SqlType{TypeId::boolean}, std::move(args));
    }
    if (name == "pg_terminate_backend" && arity(1, 2)) {
        LOGOS_TRY_VOID(int_arg(0));
        if (args.size() > 1) {
            if (is_unknown(args[1]) || is_integer(args[1]->type.id)) {
                LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::int8}));
            }
            else {
                return nofn();
            }
        }
        return call(Fn::terminate_backend, SqlType{TypeId::boolean}, std::move(args));
    }
    // Branches (docs/sql-branches-design.md, BR2). Each is a commit of the
    // store of its own, not the statement's (a server runs a statement that
    // names memoria_ on the database's thread: msqld's runs_here).
    if (name == "memoria_branch" && arity(1, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        if (args.size() > 1) {
            LOGOS_TRY_VOID(text_arg(1));
        }
        return call(Fn::branch_create, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "memoria_branch_delete" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::branch_delete, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "memoria_checkout" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::branch_checkout, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "memoria_branch_reset" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        return call(Fn::branch_reset, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "memoria_snapshot" && arity(0, 0)) {
        return call(Fn::current_point, SqlType{TypeId::int8}, std::move(args));
    }
    if (name == "memoria_active_branch" && arity(0, 0)) {
        return call(Fn::active_branch, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_trigger_depth" && arity(0, 0)) {
        return call(Fn::trigger_depth, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "pg_reload_conf" && arity(0, 0)) {
        return call(Fn::reload_conf, SqlType{TypeId::boolean}, std::move(args));
    }
    if (name == "pg_export_snapshot" && arity(0, 0)) {
        return call(Fn::export_snapshot, SqlType{TypeId::text}, std::move(args));
    }
    // A server is never a standby (no WAL replay): not in recovery; the
    // replay's positions NULL, PostgreSQL's on a primary.
    if (name == "pg_is_in_recovery" && arity(0, 0)) {
        return constant(Value::of_bool(false), SqlType{TypeId::boolean});
    }
    if ((name == "pg_last_wal_receive_lsn" || name == "pg_last_wal_replay_lsn") && arity(0, 0)) {
        return constant(Value::null_of(TypeId::text), SqlType{TypeId::text});
    }
    if (name == "pg_last_xact_replay_timestamp" && arity(0, 0)) {
        return constant(Value::null_of(TypeId::timestamptz), SqlType{TypeId::timestamptz});
    }
    if (name == "pg_backend_pid" && arity(0, 0)) {
        return call(Fn::backend_pid, SqlType{TypeId::int4}, std::move(args));
    }
    // LISTEN / NOTIFY (docs/sql-notify-design.md).
    if (name == "pg_notify" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        // PostgreSQL's void: its text is empty (the engine has no void type).
        return call(Fn::notify, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_notification_queue_usage" && arity(0, 0)) {
        // An inbox is a session's own: no shared queue fills.
        return constant(Value::of_float(TypeId::float8, 0.0), SqlType{TypeId::float8});
    }
    if (name == "set_config" && arity(3, 3)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        LOGOS_TRY(args[2], boolean(args[2], "set_config"));
        return call(Fn::set_config, SqlType{TypeId::text}, std::move(args));
    }
    // The catalog's functions (P4).
    if (name == "pg_typeof" && arity(1, 1)) {
        SqlType at = args[0]->type;
        if (at.id == TypeId::unknown) at = SqlType{TypeId::unknown};
        const auto text = pool_.keep(make_reg(pg_type_oid(at), at.id == TypeId::unknown ? std::string("unknown") : type_name(unmodified(at))));
        return constant(Value::of_text(TypeId::regtype, text), SqlType{TypeId::regtype});
    }
    auto oid_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i]) || is_integer(args[i]->type.id) || is_reg(args[i]->type.id)) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::oid}));
        }
        if (args[i]->type.id != TypeId::oid) return nofn();
        return {};
    };
    // PostgreSQL's to_regclass ... : the name's object, NULL when there is
    // none (Q-R19: psycopg's TypeInfo.fetch reads to_regtype).
    if ((name == "to_regclass" || name == "to_regtype" || name == "to_regnamespace" || name == "to_regproc"
         || name == "to_regprocedure") && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        const TypeId to = name == "to_regclass" ? TypeId::regclass : name == "to_regtype" ? TypeId::regtype
                        : name == "to_regnamespace" ? TypeId::regnamespace
                        : name == "to_regprocedure" ? TypeId::regprocedure : TypeId::regproc;
        return call(Fn::to_reg, SqlType{to}, std::move(args));
    }
    // PostgreSQL's soft input errors: the type's input on the text, the type named
    // by a constant (parseTypeString's: a type name as a cast takes it).
    if ((name == "pg_input_is_valid" || name == "pg_input_error_info") && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        if (args[1]->kind != BK::constant || args[1]->val.null) {
            return sql_error("0A000", std::format("{}: the type must be a constant", name));
        }
        const std::string tn(args[1]->val.s);
        auto stmts = parse_sql(std::format("SELECT NULL::{}", tn));
        const ast::Expr* cast = nullptr;
        if (stmts && stmts->size() == 1 && (*stmts)[0]->query && (*stmts)[0]->query->items.size() == 1) {
            const auto& x = (*stmts)[0]->query->items[0].expr;
            if (x && x->kind == EK::cast) cast = x.get();
        }
        if (!cast) return sql_error("42601", std::format("invalid type name \"{}\"", tn));
        LOGOS_TRY(auto ty, type_named(cast->type, &st_));
        // The name's text stays (the function is strict), the node's type the type's.
        auto named = std::make_shared<BExpr>(*args[1]);
        named->type = ty;
        args[1] = std::move(named);
        if (name == "pg_input_is_valid") return call(Fn::input_is_valid, SqlType{TypeId::boolean}, std::move(args));
        const SqlType text{TypeId::text};
        static const int32_t shape = record_shape(std::array{RecordField{"message", text}, RecordField{"detail", text},
                                                             RecordField{"hint", text}, RecordField{"sql_error_code", text}});
        return call(Fn::input_error_info, SqlType{TypeId::record, shape}, std::move(args));
    }
    if (name == "\x01multirange_array" && args.size() == 1) {
        // G14: nummultirange(VARIADIC ranges): the array of the type's ranges.
        const auto rt = range_type_named(st_, e.text);
        if (!rt) return no_function_for(e.text, args);
        const SqlType arr{TypeId::array, rt->mod, TypeId::range};
        if (is_unknown(args[0])) { LOGOS_TRY(args[0], coerce(args[0], arr)); }
        if (args[0]->type != arr) return no_function_for(e.text, args);
        return range_call_expr(int32_t(RangeFn::from_array), *rt, std::move(args));
    }
    // G14: the range types' constructors and functions.
    if (auto rt = range_type_named(st_, name)) {
        const auto& d = range_desc(rt->mod);
        if (rt->id == TypeId::range) {
            // A type's name as a function of a value of it: a cast (PostgreSQL's func_get_detail).
            if (args.size() == 1 && (args[0]->type == *rt || is_unknown(args[0]))) return coerce(args[0], *rt);
            if (args.size() < 2 || args.size() > 3) return no_function_for(name, args);
            for (size_t i = 0; i < 2; i++) {
                // H-R9: the constructor's arguments by implicit casts only
                // (int4range(1.5, 2.5) has no function).
                // A ROW(...) to the composite subtype is coerce_record's (a match).
                const bool row_to_composite = args[i]->type.id == TypeId::record && d.subtype.id == TypeId::record;
                if (!row_to_composite && !implicit_cast(args[i]->type, d.subtype)) return no_function_for(name, args);
                auto c = coerce(args[i], d.subtype);
                if (!c) return no_function_for(name, args);
                args[i] = *c;
            }
            if (args.size() == 3) {
                auto c = coerce(args[2], SqlType{TypeId::text});
                if (!c) return no_function_for(name, args);
                args[2] = *c;
            }
            // H-R9: a user range over a domain: the bounds pass the domain's
            // checks (range_constructor's input of the subtype).
            if (rt->mod >= BuiltinRanges) {
                std::string_view rs, rn = name;
                if (const auto dot = rn.rfind('.'); dot != std::string_view::npos) {
                    rs = rn.substr(0, dot);
                    rn.remove_prefix(dot + 1);
                }
                if (auto ut = st_.user_type_def(rs, rn); ut && ut->kind == 'r') {
                    if (auto dom = domain_named(ut->base_name, &st_)) {
                        for (size_t i = 0; i < 2; i++) {
                            LOGOS_TRY(args[i], domain_checked(std::move(args[i]), *dom));
                        }
                    }
                }
            }
            return call(Fn::range_ctor, *rt, std::move(args));
        }
        const SqlType one{TypeId::range, rt->mod};
        for (auto& a: args) {
            if (!(a->type == one || is_unknown(a))) return no_function_for(name, args);
            LOGOS_TRY(a, coerce(a, one));
        }
        return call(Fn::multirange_ctor, *rt, std::move(args));
    }
    if (args.size() == 2 && (ranged(args[0]->type) || ranged(args[1]->type))
        && (name.starts_with("range_") || name.starts_with("multirange_") || name.starts_with("elem_"))) {
        // The operators' functions (range_contains, multirange_overlaps_range, elem_contained_by_range, ...).
        static const std::pair<std::string_view, std::string_view> verbs[] = {
            {"eq", "="}, {"ne", "<>"}, {"lt", "<"}, {"le", "<="}, {"gt", ">"}, {"ge", ">="},
            {"contains", "@>"}, {"contained_by", "<@"}, {"overlaps", "&&"}, {"before", "<<"}, {"after", ">>"},
            {"overleft", "&<"}, {"overright", "&>"}, {"adjacent", "-|-"}, {"union", "+"}, {"intersect", "*"}, {"minus", "-"},
            {"cmp", ""}};
        std::string_view rest = std::string_view(name).substr(name.find('_') + 1);
        for (auto [verb, op]: verbs) {
            if (!rest.starts_with(verb)) continue;
            const auto tail = rest.substr(verb.size());
            if (!(tail.empty() || tail == "_elem" || tail == "_range" || tail == "_multirange")) continue;
            if (op.empty()) {
                LOGOS_TRY(auto eq, range_binop("=", args[0], args[1]));
                return range_call_expr(int32_t(RangeFn::cmp), SqlType{TypeId::int4}, {eq->args[0], eq->args[1]});
            }
            return range_binop(op, args[0], args[1]);
        }
    }
    if (!args.empty() && ranged(args[0]->type)) {
        static const std::pair<std::string_view, RangeFn> unary[] = {
            {"lower", RangeFn::lower}, {"upper", RangeFn::upper}, {"isempty", RangeFn::isempty},
            {"lower_inc", RangeFn::lower_inc}, {"upper_inc", RangeFn::upper_inc}, {"lower_inf", RangeFn::lower_inf},
            {"upper_inf", RangeFn::upper_inf}};
        const SqlType t = args[0]->type;
        const auto& d = range_desc(t.mod);
        for (auto [n, f]: unary) {
            if (name == n && args.size() == 1) {
                const SqlType rt = f == RangeFn::lower || f == RangeFn::upper ? d.subtype : SqlType{TypeId::boolean};
                return range_call_expr(int32_t(f), rt, std::move(args));
            }
        }
        if (name == "range_merge") {
            if (args.size() == 1 && t.id == TypeId::multirange) {
                return range_call_expr(int32_t(RangeFn::merge), SqlType{TypeId::range, t.mod}, std::move(args));
            }
            if (args.size() == 2 && t.id == TypeId::range) {
                if (is_unknown(args[1])) { LOGOS_TRY(args[1], coerce(args[1], t)); }
                if (args[1]->type != t) return no_function_for(name, args);
                return range_call_expr(int32_t(RangeFn::merge), t, std::move(args));
            }
        }
        if (name == "multirange" && args.size() == 1 && t.id == TypeId::range) {
            return range_call_expr(int32_t(RangeFn::to_multirange), SqlType{TypeId::multirange, t.mod}, std::move(args));
        }
    }
    if ((name == "enum_first" || name == "enum_last" || name == "enum_range") && arity(1, 2)) {
        // G3a: of the argument's enum type (its value read by enum_range of two only).
        auto no_function = [&](std::string_view n, const std::vector<BExprP>& as) -> Unexpected {
            std::string sig;
            for (const auto& a: as) sig += (sig.empty() ? "" : ", ") + tname(a->type);
            return sql_error_detail_hint("42883", std::format("function {}({}) does not exist", n, sig),
                                         "No function of that name accepts the given argument types.",
                                         "You might need to add explicit type casts.");
        };
        if (args.size() == 2 && name != "enum_range") return no_function(name, args);
        if (args.size() == 2) {
            if (is_unknown(args[0]) && args[1]->type.id == TypeId::enum_) { LOGOS_TRY(args[0], coerce(args[0], args[1]->type)); }
            if (is_unknown(args[1]) && args[0]->type.id == TypeId::enum_) { LOGOS_TRY(args[1], coerce(args[1], args[0]->type)); }
        }
        for (const auto& a: args) {
            if (a->type.id != TypeId::enum_) return no_function(name, args);
        }
        const SqlType et = args[0]->type;
        if (args.size() == 2 && enum_desc(args[1]->type.mod).oid != enum_desc(et.mod).oid) {
            return sql_error_detail("42804", "arguments declared \"anyenum\" are not all alike",
                                    std::format("{} versus {}", type_name(et), type_name(args[1]->type)));
        }
        const auto& d = enum_desc(et.mod);
        if (args.size() == 2) return call(Fn::enum_range, SqlType::array_of(et), std::move(args));
        if (name == "enum_range") {
            ArrayBuilder ab(TypeId::enum_);
            for (const auto& l: d.labels) ab.push(Value::of_text(TypeId::enum_, l.value));
            return constant(std::move(ab).value(pool_), SqlType::array_of(et));
        }
        if (d.labels.empty()) return Unexpected(unplaced(sql_error("55000", std::format("enum {} contains no values", d.name)).error()));
        return constant(Value::of_text(TypeId::enum_, name == "enum_first" ? d.labels.front().value : d.labels.back().value), et);
    }
    if (name == "quote_ident" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::quote_ident, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "format_type" && arity(2, 2)) {
        LOGOS_TRY_VOID(oid_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        return call(Fn::format_type, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_collation_for" && args.size() == 1) {
        // G15: COLLATION FOR (x): its collation's name, quoted as an identifier.
        const auto& a = args[0];
        if (is_unknown(a)) return constant(Value::null_of(TypeId::text), SqlType{TypeId::text});
        if (!collatable(a->type)) {
            // H-R10: pg_collation_for's own error, no position.
            return Unexpected(unplaced(sql_error("42804", std::format("collations are not supported by type {}", tname(a->type))).error()));
        }
        if (a->type.coll == CollIndeterminate) return constant(Value::null_of(TypeId::text), SqlType{TypeId::text});
        const auto& d = collation_desc(a->type.coll);
        const bool plain = std::ranges::all_of(d.name, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; })
                        && d.name != "default";
        return constant(Value::of_text(TypeId::text, pool_.keep(plain ? d.name : "\"" + d.name + "\"")), SqlType{TypeId::text});
    }
    if (name == "pg_get_indexdef" && arity(1, 3)) {
        LOGOS_TRY_VOID(oid_arg(0));
        if (args.size() > 1) {
            LOGOS_TRY_VOID(int_arg(1));
        }
        if (args.size() > 2) {
            LOGOS_TRY(args[2], boolean(args[2], "pg_get_indexdef"));
        }
        return call(Fn::pg_get_indexdef, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_get_expr" && arity(2, 3)) {
        // The catalog keeps an expression as its text (pg_attrdef.adbin, P5).
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(oid_arg(1));
        return args[0];
    }
    if (name == "pg_get_triggerdef" && arity(1, 2)) {
        // F5: the trigger's CREATE TRIGGER (trigger_def), NULL for no trigger's OID.
        LOGOS_TRY_VOID(oid_arg(0));
        if (args.size() > 1) {
            LOGOS_TRY(args[1], boolean(args[1], "pg_get_triggerdef"));
        }
        return call(Fn::pg_get_triggerdef, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_get_constraintdef" && arity(1, 2)) {
        LOGOS_TRY_VOID(oid_arg(0));
        if (args.size() > 1) {
            LOGOS_TRY(args[1], boolean(args[1], "pg_get_constraintdef"));
        }
        return call(Fn::pg_get_constraintdef, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "pg_get_function_arguments" || name == "pg_get_function_identity_arguments") && arity(1, 1)) {
        LOGOS_TRY_VOID(oid_arg(0));
        args.push_back(constant(Value::of_int(TypeId::int4, name == "pg_get_function_identity_arguments"), SqlType{TypeId::int4}));
        return call(Fn::function_args, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_size_pretty" && arity(1, 1)) {
        if (!is_unknown(args[0]) && !is_integer(args[0]->type.id)) return nofn();
        LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::int8}));
        return call(Fn::size_pretty, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_get_functiondef" && arity(1, 1)) {
        LOGOS_TRY_VOID(oid_arg(0));
        return call(Fn::functiondef, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_get_function_sqlbody" && arity(1, 1)) {   // docs/sql-pg-dump-design.md
        LOGOS_TRY_VOID(oid_arg(0));
        return call(Fn::function_sqlbody, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_get_function_result" && arity(1, 1)) {
        LOGOS_TRY_VOID(oid_arg(0));
        return call(Fn::function_result, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "pg_function_is_visible" || name == "pg_operator_is_visible" || name == "pg_opclass_is_visible"
         || name == "pg_opfamily_is_visible" || name == "pg_conversion_is_visible" || name == "pg_collation_is_visible"
         || name == "pg_statistics_obj_is_visible" || name == "pg_ts_parser_is_visible" || name == "pg_ts_dict_is_visible"
         || name == "pg_ts_template_is_visible" || name == "pg_ts_config_is_visible")
        && arity(1, 1)) {
        // Every such object is in pg_catalog, searched first: true for one
        // there is, NULL for an OID of none (PostgreSQL's).
        LOGOS_TRY_VOID(oid_arg(0));
        if (name == "pg_function_is_visible" || name == "pg_collation_is_visible" || name.starts_with("pg_ts_")) {
            // 0 a function, 1 a collation; FTS3: 'p', 't', 'd', 'c' a text search object.
            const int k = name == "pg_function_is_visible"    ? 0
                          : name == "pg_collation_is_visible" ? 1
                          : name == "pg_ts_parser_is_visible" ? 'p'
                          : name == "pg_ts_template_is_visible" ? 't'
                          : name == "pg_ts_dict_is_visible"   ? 'd'
                                                              : 'c';
            args.push_back(constant(Value::of_int(TypeId::int4, k), SqlType{TypeId::int4}));
            return call(Fn::object_visible, SqlType{TypeId::boolean}, std::move(args));
        }
        return constant(Value::null_of(TypeId::boolean), SqlType{TypeId::boolean});
    }
    if (name == "amvalidate" && arity(1, 1)) {
        // An operator class's check (PostgreSQL's opclass validators): the engine's
        // are built in, each valid.
        LOGOS_TRY_VOID(oid_arg(0));
        return constant(Value::of_bool(true), SqlType{TypeId::boolean});
    }
    if (name == "pg_get_viewdef" && arity(1, 2)) {
        // (oid | regclass [, pretty]); a view's name as text: looked up as regclass.
        if (is_string(args[0]->type.id)) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::regclass}));
        }
        LOGOS_TRY_VOID(oid_arg(0));
        if (args.size() > 1) {
            // pretty (boolean) or a wrap column (integer): the text is as stored.
            if (!is_integer(args[1]->type.id)) {
                LOGOS_TRY(args[1], boolean(args[1], "pg_get_viewdef"));
            }
            args.pop_back();
        }
        return call(Fn::get_viewdef, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "satisfies_hash_partition" && args.size() >= 3) {
        // N-R5: a hash partition's constraint (partbounds.c's): its relation,
        // modulus and remainder, then the row's key values.
        if (is_unknown(args[0]) || is_integer(args[0]->type.id) || is_reg(args[0]->type.id)) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::oid}));
        }
        if (args[0]->type.id != TypeId::oid) return nofn();
        for (size_t i = 1; i < 3; i++) {
            if (is_unknown(args[i]) || args[i]->type.id == TypeId::int2) { LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::int4})); }
            if (args[i]->type.id != TypeId::int4) return nofn();
        }
        args.insert(args.begin() + 1, constant(Value::of_int(TypeId::int4, 4), SqlType{TypeId::int4}));
        return call(Fn::partition_info, SqlType{TypeId::boolean}, std::move(args));
    }
    if ((name == "pg_get_partkeydef" || name == "pg_get_partition_constraintdef" || name == "pg_partition_root") && arity(1, 1)) {
        // P1b: a partitioned table's key, a partition's constraint, a tree's root.
        if (name == "pg_partition_root") {
            if (is_unknown(args[0])) {
                LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::regclass}));
            }
            if (is_integer(args[0]->type.id) || is_reg(args[0]->type.id)) {
                LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::oid}));
            }
            if (args[0]->type.id != TypeId::oid) return nofn();
        }
        else {
            LOGOS_TRY_VOID(oid_arg(0));
        }
        const int op = name == "pg_get_partkeydef" ? 0 : name == "pg_get_partition_constraintdef" ? 1 : 2;
        args.push_back(constant(Value::of_int(TypeId::int4, op), SqlType{TypeId::int4}));
        return call(Fn::partition_info, SqlType{op == 2 ? TypeId::regclass : TypeId::text}, std::move(args));
    }
    if ((name == "pg_get_statisticsobjdef_columns" || name == "pg_get_statisticsobjdef"
         || name == "pg_get_ruledef"
         || name == "pg_get_publication_tables")
        && arity(1, 2)) {
        // Definitions of objects the engine has none of: NULL, PostgreSQL's for
        // an OID of no such object (psql's \d names them).
        LOGOS_TRY_VOID(oid_arg(0));
        return constant(Value::null_of(TypeId::text), SqlType{TypeId::text});
    }
    if (name == "pg_relation_is_publishable" && arity(1, 1)) {
        // A user's table is (no publications exist to say otherwise).
        LOGOS_TRY_VOID(oid_arg(0));
        return constant(Value::of_bool(true), SqlType{TypeId::boolean});
    }
    if (name == "pg_encoding_to_char" && arity(1, 1)) {
        LOGOS_TRY_VOID(int_arg(0));
        return call(Fn::encoding_to_char, SqlType{TypeId::name}, std::move(args));
    }
    if (name == "pg_get_userbyid" && arity(1, 1)) {
        // One role, the bootstrap superuser's OID (10): the session's user.
        LOGOS_TRY_VOID(oid_arg(0));
        return call(Fn::get_userbyid, SqlType{TypeId::name}, std::move(args));
    }
    if (name == "pg_is_other_temp_schema" && arity(1, 1)) {
        LOGOS_TRY_VOID(oid_arg(0));
        return call(Fn::is_other_temp_schema, SqlType{TypeId::boolean}, std::move(args));
    }
    if (name == "pg_my_temp_schema" && arity(0, 0)) {
        // The session's temporary schema (0: none yet); a plan is bound again when it changes.
        const auto oid = st_.schema_oid("pg_temp");
        return constant(Value::of_int(TypeId::oid, oid ? st_.pg_oid(*oid) : 0), SqlType{TypeId::oid});
    }
    if (name == "pg_relation_is_updatable" && arity(2, 2)) {   // P1a
        LOGOS_TRY_VOID(oid_arg(0));
        LOGOS_TRY(args[1], boolean(args[1], "pg_relation_is_updatable"));
        return call(Fn::relation_is_updatable, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "pg_column_is_updatable" && arity(3, 3)) {   // P1a
        LOGOS_TRY_VOID(oid_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        LOGOS_TRY(args[2], boolean(args[2], "pg_column_is_updatable"));
        return call(Fn::column_is_updatable, SqlType{TypeId::boolean}, std::move(args));
    }
    if ((name == "pg_table_is_visible" || name == "pg_type_is_visible") && arity(1, 1)) {
        LOGOS_TRY_VOID(oid_arg(0));
        return call(name == "pg_table_is_visible" ? Fn::table_is_visible : Fn::type_is_visible, SqlType{TypeId::boolean},
                    std::move(args));
    }
    if ((name == "obj_description" && arity(1, 2)) || (name == "col_description" && arity(2, 2))
        || (name == "shobj_description" && arity(2, 2))) {
        // G10: the comments (COMMENT ON): (kind 0 obj, 1 col, 2 shobj; the OID;
        // the catalog's name or the column's number).
        LOGOS_TRY_VOID(oid_arg(0));
        if (args.size() == 2) {
            if (name == "col_description") {
                if (is_unknown(args[1]) || is_integer(args[1]->type.id)) {
                    LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::int4}));
                }
                if (args[1]->type.id != TypeId::int4) return nofn();
            }
            else {
                LOGOS_TRY_VOID(text_arg(1));
            }
        }
        const int64_t kind = name == "obj_description" ? 0 : name == "col_description" ? 1 : 2;
        args.insert(args.begin(), constant(Value::of_int(TypeId::int4, kind), SqlType{TypeId::int4}));
        return call(Fn::description_fn, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "row_security_active" && arity(1, 1)) {
        // G16: the table's policies apply to the current user (check_enable_rls, no error).
        const auto t = args[0]->type.id;
        if (!(t == TypeId::oid || is_integer(t) || is_reg(t))) { LOGOS_TRY(args[0], coerce(std::move(args[0]), SqlType{TypeId::text})); }
        return fact(SessionFact::rls_active, SqlType{TypeId::boolean});
    }
    if ((name == "has_table_privilege" || name == "has_schema_privilege" || name == "has_database_privilege"
         || name == "has_column_privilege" || name == "has_function_privilege" || name == "has_any_column_privilege"
         || name == "has_tablespace_privilege" || name == "has_sequence_privilege" || name == "has_type_privilege"
         || name == "has_language_privilege")
        && arity(2, 4)) {
        // G7b: the session's answer.
        const char what = name == "has_table_privilege" ? 't' : name == "has_column_privilege" ? 'c' : name == "has_any_column_privilege" ? 'a'
                        : name == "has_sequence_privilege" ? 's' : name == "has_schema_privilege" ? 'n' : name == "has_database_privilege" ? 'd'
                        : name == "has_function_privilege" ? 'f' : name == "has_type_privilege" ? 'T' : name == "has_language_privilege" ? 'l' : 'p';
        const size_t own = what == 'c' ? 3 : 2;   // the arguments but the user
        if (args.size() == own || args.size() == own + 1) {
            if (args.size() == own) args.insert(args.begin(), constant(Value::of_text(TypeId::text, ""), SqlType{TypeId::text}));
            for (size_t i = 0; i < args.size(); i++) {
                const auto t = args[i]->type.id;
                const bool last = i + 1 == args.size();
                if (!last && (t == TypeId::oid || is_integer(t) || is_reg(t))) continue;
                LOGOS_TRY(args[i], coerce(std::move(args[i]), SqlType{TypeId::text}));
            }
            args.insert(args.begin(), constant(Value::of_int(TypeId::int4, what), SqlType{TypeId::int4}));
            return call(Fn::has_privilege, SqlType{TypeId::boolean}, std::move(args));
        }
    }
    if (name == "acldefault" && arity(2, 2)) {
        LOGOS_TRY(args[0], coerce(std::move(args[0]), SqlType{TypeId::text}));
        LOGOS_TRY_VOID(oid_arg(1));
        return call(Fn::acl_default_fn, SqlType::array_of(SqlType{TypeId::aclitem}), std::move(args));
    }
    if (name == "makeaclitem" && arity(4, 4)) {
        LOGOS_TRY_VOID(oid_arg(0));
        LOGOS_TRY_VOID(oid_arg(1));
        LOGOS_TRY(args[2], coerce(std::move(args[2]), SqlType{TypeId::text}));
        LOGOS_TRY(args[3], coerce(std::move(args[3]), SqlType{TypeId::boolean}));
        return call(Fn::makeaclitem, SqlType{TypeId::aclitem}, std::move(args));
    }
    if (name == "aclcontains" && arity(2, 2)) {
        LOGOS_TRY(args[0], coerce(std::move(args[0]), SqlType::array_of(SqlType{TypeId::aclitem})));
        LOGOS_TRY(args[1], coerce(std::move(args[1]), SqlType{TypeId::aclitem}));
        return call(Fn::aclcontains, SqlType{TypeId::boolean}, std::move(args));
    }
    if (name == "pg_tablespace_location" && arity(1, 1)) {
        // pg_default and pg_global are the data directory's: '' (PostgreSQL's).
        return constant(Value::of_text(TypeId::text, ""), SqlType{TypeId::text});
    }
    if (name == "pg_has_role" && arity(2, 3)) {
        // G7: the session's answer (a predefined role pg_*: a superuser's).
        if (args.size() == 2) args.insert(args.begin(), constant(Value::of_text(TypeId::text, ""), SqlType{TypeId::text}));
        for (size_t i = 0; i < 3; i++) {
            const auto t = args[i]->type.id;
            if (i < 2 && (t == TypeId::oid || t == TypeId::int4 || t == TypeId::int8)) continue;
            LOGOS_TRY(args[i], coerce(std::move(args[i]), SqlType{TypeId::text}));
        }
        return call(Fn::pg_has_role, SqlType{TypeId::boolean}, std::move(args));
    }
    if ((name == "now" || name == "transaction_timestamp" || name == "statement_timestamp" || name == "clock_timestamp"
         || name == "current_timestamp" || name == "localtimestamp" || name == "current_date" || name == "localtime")
        && arity(0, 0)) {
        const TypeId t = name == "current_date" ? TypeId::date : name == "localtimestamp" ? TypeId::timestamp
                       : name == "localtime" ? TypeId::time : TypeId::timestamptz;
        return call(name == "statement_timestamp" ? Fn::stmt_now : Fn::now_fn, SqlType{t}, std::move(args));
    }
    if (name == "make_date" && arity(3, 3)) {
        for (size_t i = 0; i < 3; i++) {
            LOGOS_TRY_VOID(int_arg(i));
        }
        return call(Fn::make_date, SqlType{TypeId::date}, std::move(args));
    }
    if (name == "make_time" && arity(3, 3)) {
        LOGOS_TRY_VOID(int_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        LOGOS_TRY_VOID(float_arg(2));
        return call(Fn::make_time, SqlType{TypeId::time}, std::move(args));
    }
    if ((name == "make_timestamp" || name == "make_timestamptz") && arity(6, 6)) {
        for (size_t i = 0; i < 5; i++) {
            LOGOS_TRY_VOID(int_arg(i));
        }
        LOGOS_TRY_VOID(float_arg(5));
        return call(Fn::make_timestamp, SqlType{name == "make_timestamp" ? TypeId::timestamp : TypeId::timestamptz},
                    std::move(args));
    }
    if (name == "to_timestamp" && arity(1, 1)) {
        LOGOS_TRY_VOID(float_arg(0));
        return call(Fn::to_timestamp, SqlType{TypeId::timestamptz}, std::move(args));
    }
    if (name == "to_timestamp" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        return call(Fn::to_timestamp_fmt, SqlType{TypeId::timestamptz}, std::move(args));
    }
    if (name == "to_date" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        return call(Fn::to_date_fmt, SqlType{TypeId::date}, std::move(args));
    }
    if (name == "to_char" && arity(2, 2)) {
        // PostgreSQL's to_char of a timestamp, a timestamptz (a date's, the
        // preferred type's) or an interval (a time's); a number's is F31's.
        if (is_unknown(args[0])) {
            return sql_error_detail_hint("42725", std::format("function {} is not unique", sig()), "Could not choose a best candidate function.",
                                         "You might need to add explicit type casts.");
        }
        LOGOS_TRY_VOID(text_arg(1));
        const TypeId t0 = args[0]->type.id;
        if (t0 == TypeId::date) {
            // As a timestamp: PostgreSQL's timestamptz is the date's local
            // midnight, here UTC's (values in UTC, Q-R13's open item), which
            // the session's zone shifted to the day before (Q-R35).
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::timestamp}));
        }
        else if (t0 == TypeId::time) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::interval}));
        }
        else if (t0 != TypeId::timestamp && t0 != TypeId::timestamptz && t0 != TypeId::interval) {
            return nofn();
        }
        return call(Fn::to_char_fn, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "age" && args.size() == 1 && args[0]->type.id == TypeId::xid) {
        // PB5: age(xid) int4 (xid_age): msqld numbers no transactions, the
        // permanent ones' (0 to 2) INT_MAX as PostgreSQL's, another's 0.
        return call(Fn::xid_age, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "age" && arity(1, 2)) {
        for (size_t i = 0; i < args.size(); i++) {
            if (is_unknown(args[i])) {
                LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::timestamptz}));
            }
            LOGOS_TRY_VOID(temporal_arg(i, true));
            if (args[i]->type.id != TypeId::timestamp && args[i]->type.id != TypeId::timestamptz) return nofn();
        }
        if (args.size() == 2) {
            auto c = datetime_common(args[0]->type.id, args[1]->type.id);
            LOGOS_TRY(args[0], coerce(args[0], SqlType{*c}));
            LOGOS_TRY(args[1], coerce(args[1], SqlType{*c}));
        }
        return call(Fn::age, SqlType{TypeId::interval}, std::move(args));
    }
    if (name == "make_interval" && arity(0, 7)) {
        // H-R6: PostgreSQL's make_interval(years, months, weeks, days, hours,
        // mins int4, secs float8), its arguments' defaults 0.
        while (args.size() < 7) {
            args.push_back(args.size() < 6 ? constant(Value::of_int(TypeId::int4, 0), SqlType{TypeId::int4})
                                           : constant(Value::of_float(TypeId::float8, 0.0), SqlType{TypeId::float8}));
        }
        for (size_t i = 0; i < 6; i++) {
            LOGOS_TRY_VOID(int_arg(i));
        }
        LOGOS_TRY_VOID(float_arg(6));
        return call(Fn::make_interval, SqlType{TypeId::interval}, std::move(args));
    }
    if (name == "date_bin" && arity(3, 3)) {
        // H-R6: date_bin(interval, timestamp, timestamp) and its timestamptz
        // form (the preferred type's for unknowns and dates).
        LOGOS_TRY_VOID(iv_arg(0));
        TypeId t = TypeId::timestamptz;
        const TypeId t1 = is_unknown(args[1]) ? TypeId::unknown : args[1]->type.id;
        const TypeId t2 = is_unknown(args[2]) ? TypeId::unknown : args[2]->type.id;
        auto ok = [](TypeId x) { return x == TypeId::unknown || x == TypeId::date || x == TypeId::timestamp || x == TypeId::timestamptz; };
        if (!ok(t1) || !ok(t2)) return nofn();
        // The timestamptz form for a timestamptz argument (a timestamp's
        // cast to it is implicit, not back), else the timestamp form for a
        // timestamp one, else the preferred type's.
        if (t1 != TypeId::timestamptz && t2 != TypeId::timestamptz && (t1 == TypeId::timestamp || t2 == TypeId::timestamp)) {
            t = TypeId::timestamp;
        }
        LOGOS_TRY(args[1], coerce(args[1], SqlType{t}));
        LOGOS_TRY(args[2], coerce(args[2], SqlType{t}));
        return call(Fn::date_bin, SqlType{t}, std::move(args));
    }
    if ((name == "justify_days" || name == "justify_hours" || name == "justify_interval") && arity(1, 1)) {
        LOGOS_TRY_VOID(iv_arg(0));
        const Fn fn = name == "justify_days" ? Fn::justify_days : name == "justify_hours" ? Fn::justify_hours : Fn::justify_interval;
        return call(fn, SqlType{TypeId::interval}, std::move(args));
    }
    if (name == "encode" && arity(2, 2)) {
        if (is_unknown(args[0])) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::bytea}));
        }
        if (args[0]->type.id != TypeId::bytea) return nofn();
        LOGOS_TRY_VOID(text_arg(1));
        return call(Fn::encode, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "decode" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        return call(Fn::decode, SqlType{TypeId::bytea}, std::move(args));
    }
    if (name == "get_byte" && arity(2, 2)) {
        if (is_unknown(args[0])) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::bytea}));
        }
        if (args[0]->type.id != TypeId::bytea) return nofn();
        LOGOS_TRY_VOID(int_arg(1));
        return call(Fn::get_byte, SqlType{TypeId::int4}, std::move(args));
    }
    if ((name == "length" || name == "char_length" || name == "character_length") && arity(1, 1)) {
        if (args[0]->type.id == TypeId::bpchar) {
            return call(Fn::length, SqlType{TypeId::int4}, std::move(args));
        }
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::length, SqlType{TypeId::int4}, std::move(args));
    }
    if ((name == "lower" || name == "upper") && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(name == "lower" ? Fn::lower : Fn::upper, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "substr" || name == "substring") && arity(2, 3) && args[0]->type.id == TypeId::bytea) {
        LOGOS_TRY_VOID(int_arg(1));
        if (args.size() == 3) {
            LOGOS_TRY_VOID(int_arg(2));
        }
        return call(Fn::bytea_substr, SqlType{TypeId::bytea}, std::move(args));
    }
    // The regex form when the third argument (SIMILAR's escape) is text too:
    // substring(text, unknown, int) is the positional one (Q-R22).
    if (name == "substring" && arity(2, 3) && (is_unknown(args[1]) || is_string(args[1]->type.id))
        && (args.size() == 2 || is_unknown(args[2]) || is_string(args[2]->type.id))) {
        // textregexsubstr; with an escape, SIMILAR's: substring(s, similar_to_escape(p, e)).
        for (size_t i = 0; i < args.size(); i++) {
            LOGOS_TRY_VOID(text_arg(i));
        }
        if (args.size() == 3) {
            args = {args[0], call(Fn::similar_to_escape, SqlType{TypeId::text}, {args[1], args[2]})};
        }
        return call(Fn::regex_substring, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "similar_to_escape" && arity(1, 2)) || (name == "similar_escape" && arity(2, 2))) {
        for (size_t i = 0; i < args.size(); i++) {
            LOGOS_TRY_VOID(text_arg(i));
        }
        return call(name == "similar_escape" ? Fn::similar_escape : Fn::similar_to_escape, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "substr" || name == "substring") && arity(2, 3)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        if (args.size() == 3) {
            LOGOS_TRY_VOID(int_arg(2));
        }
        return call(Fn::substr, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "replace" && arity(3, 3)) {
        for (size_t i = 0; i < 3; i++) {
            LOGOS_TRY_VOID(text_arg(i));
        }
        return call(Fn::replace, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "ltrim" || name == "rtrim" || name == "btrim") && arity(1, 2)) {
        for (size_t i = 0; i < args.size(); i++) {
            LOGOS_TRY_VOID(text_arg(i));
        }
        return call(name == "ltrim" ? Fn::ltrim : name == "rtrim" ? Fn::rtrim : Fn::btrim, SqlType{TypeId::text},
                    std::move(args));
    }
    if ((name == "strpos" || name == "position") && arity(2, 2)) {
        // position(bytea IN bytea): its bytes' (Q-R36: 42883 naming strpos).
        const bool bytes = args[0]->type.id == TypeId::bytea || args[1]->type.id == TypeId::bytea;
        if (bytes && !is_unknown(args[0]) && !is_unknown(args[1]) &&
            (args[0]->type.id != TypeId::bytea || args[1]->type.id != TypeId::bytea)) {
            return nofn();
        }
        if (bytes) {
            for (size_t i = 0; i < 2; i++) {
                LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::bytea}));
            }
            return call(Fn::position, SqlType{TypeId::int4}, std::move(args));
        }
        for (size_t i = 0; i < 2; i++) {
            LOGOS_TRY_VOID(text_arg(i));
        }
        return call(Fn::position, SqlType{TypeId::int4}, std::move(args));
    }

    // Q6's (6.5, R6).
    auto any_text = [&](size_t i) -> Expected<void> {
        // concat's arguments: any type, as its output's text (the evaluation's).
        if (is_unknown(args[i])) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::text}));
        }
        return {};
    };
    if (name == "concat" && !args.empty()) {
        for (size_t i = 0; i < args.size(); i++) {
            LOGOS_TRY_VOID(any_text(i));
        }
        return call(Fn::concat_fn, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "format" && !args.empty()) {
        // format(formatstr text [, VARIADIC "any"]): PostgreSQL's text_format.
        if (!(is_unknown(args[0]) || is_string(args[0]->type.id))) return nofn();
        if (args[0]->type.id != TypeId::text) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::text}));
        }
        for (size_t i = 1; i < args.size(); i++) {
            LOGOS_TRY_VOID(any_text(i));
        }
        return call(Fn::format_fn, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "quote_literal" || name == "quote_nullable") && args.size() == 1) {
        LOGOS_TRY_VOID(any_text(0));
        return call(name == "quote_literal" ? Fn::quote_literal : Fn::quote_nullable, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "concat_ws" && args.size() >= 2) {
        LOGOS_TRY_VOID(text_arg(0));
        for (size_t i = 1; i < args.size(); i++) {
            LOGOS_TRY_VOID(any_text(i));
        }
        return call(Fn::concat_ws, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "split_part" && arity(3, 3)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        LOGOS_TRY_VOID(int_arg(2));
        return call(Fn::split_part, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "left" || name == "right" || name == "repeat") && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        return call(name == "left" ? Fn::left : name == "right" ? Fn::right : Fn::repeat, SqlType{TypeId::text},
                    std::move(args));
    }
    if ((name == "reverse" || name == "initcap" || name == "md5" || name == "casefold") && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(name == "reverse" ? Fn::reverse : name == "initcap" ? Fn::initcap : name == "casefold" ? Fn::casefold : Fn::md5,
                    SqlType{TypeId::text}, std::move(args));
    }
    // translate(string, from, to): character by character (UTF-8 code points).
    if (name == "translate" && arity(3, 3)) {
        for (size_t i = 0; i < 3; i++) {
            LOGOS_TRY_VOID(text_arg(i));
        }
        return call(Fn::translate, SqlType{TypeId::text}, std::move(args));
    }
    // sha224, sha256, sha384, sha512 (bytea): PostgreSQL's cryptohashfuncs.c (PB2).
    if ((name == "sha224" || name == "sha256" || name == "sha384" || name == "sha512") && arity(1, 1)) {
        if (is_unknown(args[0])) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::bytea}));
        }
        if (args[0]->type.id != TypeId::bytea) return nofn();
        const Fn f = name == "sha224" ? Fn::sha224 : name == "sha256" ? Fn::sha256 : name == "sha384" ? Fn::sha384 : Fn::sha512;
        return call(f, SqlType{TypeId::bytea}, std::move(args));
    }
    // PostgreSQL's text hashes (advisory locks' keys): its values.
    if (name == "hashtext" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::hashtext, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "hashtextextended" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::int8}));
        if (args[1]->type.id != TypeId::int8) return nofn();
        return call(Fn::hashtextextended, SqlType{TypeId::int8}, std::move(args));
    }
    if (name == "normalize" && arity(1, 2)) {
        // G15: Unicode normalization (NFC when not given).
        LOGOS_TRY_VOID(text_arg(0));
        if (args.size() == 1) args.push_back(constant(Value::of_text(TypeId::text, "nfc"), SqlType{TypeId::text}));
        else { LOGOS_TRY_VOID(text_arg(1)); }
        return call(Fn::normalize_fn, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "getdatabaseencoding" || name == "pg_client_encoding") && arity(0, 0)) {
        // G15: the server's encoding, the client's (the engine's strings are UTF-8).
        return constant(Value::of_text(TypeId::name, "UTF8"), SqlType{TypeId::name});
    }
    if ((name == "convert_to" || name == "convert_from") && arity(2, 2)) {
        // G15: a string's bytes in an encoding (UTF8 only), or back.
        if (name == "convert_to") { LOGOS_TRY_VOID(text_arg(0)); }
        else if (is_unknown(args[0])) { LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::bytea})); }
        if (name == "convert_from" && args[0]->type.id != TypeId::bytea) return nofn();
        LOGOS_TRY_VOID(text_arg(1));
        args.push_back(constant(Value::of_bool(name == "convert_to"), SqlType{TypeId::boolean}));
        return call(Fn::convert_enc, SqlType{name == "convert_to" ? TypeId::bytea : TypeId::text}, std::move(args));
    }
    if (name == "ascii" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::ascii, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "chr" && arity(1, 1)) {
        LOGOS_TRY_VOID(int_arg(0));
        return call(Fn::chr, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "starts_with" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        return call(Fn::starts_with, SqlType{TypeId::boolean}, std::move(args));
    }
    if ((name == "lpad" || name == "rpad") && arity(2, 3)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        if (args.size() == 3) {
            LOGOS_TRY_VOID(text_arg(2));
        }
        return call(name == "lpad" ? Fn::lpad : Fn::rpad, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "to_hex" && arity(1, 1)) {
        if (is_unknown(args[0]) || (is_integer(args[0]->type.id) && args[0]->type.id != TypeId::int8)) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{is_unknown(args[0]) ? TypeId::int8 : TypeId::int4}));
        }
        if (!is_integer(args[0]->type.id)) return nofn();
        return call(Fn::to_hex, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "div" && arity(2, 2)) {
        for (size_t i = 0; i < 2; i++) {
            LOGOS_TRY_VOID(numeric_arg(i));
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::numeric}));
        }
        return call(Fn::div_int, SqlType{TypeId::numeric}, std::move(args));
    }
    if ((name == "gcd" || name == "lcm") && arity(2, 2)) {
        const bool num = (!is_unknown(args[0]) && args[0]->type.id == TypeId::numeric)
                         || (!is_unknown(args[1]) && args[1]->type.id == TypeId::numeric);
        if (num) {
            // gcd(numeric, numeric): integers made numeric (an implicit cast).
            for (auto& a: args) {
                if (!is_unknown(a) && !is_integer(a->type.id) && a->type.id != TypeId::numeric) return nofn();
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::numeric}));
            }
            return call(name == "gcd" ? Fn::gcd : Fn::lcm, SqlType{TypeId::numeric}, std::move(args));
        }
        for (size_t i = 0; i < 2; i++) {
            if (!is_unknown(args[i]) && !is_integer(args[i]->type.id)) return nofn();
        }
        LOGOS_TRY(args, unify(std::move(args), name));
        if (args[0]->type.id == TypeId::int2) {
            for (auto& a: args) {
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::int4}));
            }
        }
        const SqlType t0 = args[0]->type;
        return call(name == "gcd" ? Fn::gcd : Fn::lcm, t0, std::move(args));
    }
    if ((name == "log" || name == "log10") && arity(1, name == "log" ? 2 : 1)) {
        // log(numeric), log10(numeric) and log(b, x), numeric only (a float8
        // is not made numeric implicitly).
        const bool num = args.size() == 2 || (!is_unknown(args[0]) && args[0]->type.id == TypeId::numeric);
        if (num) {
            for (auto& a: args) {
                if (!is_unknown(a) && !is_integer(a->type.id) && a->type.id != TypeId::numeric) return nofn();
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::numeric}));
            }
            const Fn fn = args.size() == 1 ? Fn::log : Fn::log_base;
            return call(fn, SqlType{TypeId::numeric}, std::move(args));
        }
        for (size_t i = 0; i < args.size(); i++) {
            LOGOS_TRY_VOID(numeric_arg(i));
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::float8}));
        }
        const Fn fn = args.size() == 1 ? Fn::log : Fn::log_base;   // before args is moved
        return call(fn, SqlType{TypeId::float8}, std::move(args));
    }
    if ((name == "scale" || name == "min_scale" || name == "trim_scale") && arity(1, 1)) {
        if (!is_unknown(args[0]) && !is_integer(args[0]->type.id) && args[0]->type.id != TypeId::numeric) return nofn();
        LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::numeric}));
        const Fn fn = name == "scale" ? Fn::scale : name == "min_scale" ? Fn::min_scale : Fn::trim_scale;
        return call(fn, SqlType{fn == Fn::trim_scale ? TypeId::numeric : TypeId::int4}, std::move(args));
    }
    if (name == "factorial" && arity(1, 1)) {
        if (!is_unknown(args[0]) && !is_integer(args[0]->type.id)) return nofn();
        LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::int8}));
        return call(Fn::factorial, SqlType{TypeId::numeric}, std::move(args));
    }
    if (name == "width_bucket" && arity(4, 4)) {
        // width_bucket(numeric, numeric, numeric, int) when one of the first
        // three is numeric, else float8's.
        bool num = false;
        for (size_t i = 0; i < 3; i++) {
            LOGOS_TRY_VOID(numeric_arg(i));
            num = num || args[i]->type.id == TypeId::numeric;
        }
        for (size_t i = 0; i < 3; i++) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{num ? TypeId::numeric : TypeId::float8}));
        }
        LOGOS_TRY_VOID(int_arg(3));
        return call(Fn::width_bucket, SqlType{TypeId::int4}, std::move(args));
    }
    // PostgreSQL's trigonometric functions (float.c): op, x[, y].
    static constexpr std::string_view trig_names[] = {"sin",  "cos",  "tan",  "cot",  "asin",  "acos",  "atan",  "atan2",
                                                      "sind", "cosd", "tand", "cotd", "asind", "acosd", "atand", "atan2d",
                                                      "sinh", "cosh", "tanh", "asinh", "acosh", "atanh"};
    if (auto it = std::ranges::find(trig_names, name); it != std::end(trig_names)) {
        const int op = int(it - std::begin(trig_names));
        const size_t n = name == "atan2" || name == "atan2d" ? 2 : 1;
        if (arity(n, n)) {
            for (size_t i = 0; i < n; i++) {
                LOGOS_TRY_VOID(numeric_arg(i));
                LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::float8}));
            }
            args.insert(args.begin(), constant(Value::of_int(TypeId::int4, op), SqlType{TypeId::int4}));
            return call(Fn::trig, SqlType{TypeId::float8}, std::move(args));
        }
    }
    if ((name == "cbrt" || name == "degrees" || name == "radians") && arity(1, 1)) {
        LOGOS_TRY_VOID(numeric_arg(0));
        LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::float8}));
        return call(name == "cbrt" ? Fn::cbrt : name == "degrees" ? Fn::degrees : Fn::radians, SqlType{TypeId::float8},
                    std::move(args));
    }
    if (name == "random" && args.empty()) {
        // Volatile: each call its own (no two are one expression).
        auto r = call(Fn::random, SqlType{TypeId::float8}, std::move(args));
        auto c = std::make_shared<BExpr>(*r);
        c->key += std::format("#{}", reinterpret_cast<uintptr_t>(c.get()));
        return c;
    }
    if (name == "pi" && args.empty()) {
        return call(Fn::pi, SqlType{TypeId::float8}, std::move(args));
    }
    // G5: uuids. The generators volatile as random()'s.
    if (((name == "gen_random_uuid" || name == "uuidv4") && args.empty())
        || (name == "uuidv7" && arity(0, 1) && (args.empty() || is_unknown(args[0]) || args[0]->type.id == TypeId::interval))) {
        if (!args.empty()) { LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::interval})); }
        auto r = call(name == "uuidv7" ? Fn::uuidv7 : Fn::uuid_random, SqlType{TypeId::uuid}, std::move(args));
        auto c = std::make_shared<BExpr>(*r);
        c->key += std::format("#{}", reinterpret_cast<uintptr_t>(c.get()));
        return c;
    }
    if ((name == "uuid_extract_version" || name == "uuid_extract_timestamp") && arity(1, 1)
        && (is_unknown(args[0]) || args[0]->type.id == TypeId::uuid)) {
        LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::uuid}));
        if (name == "uuid_extract_version") return call(Fn::uuid_version, SqlType{TypeId::int2}, std::move(args));
        return call(Fn::uuid_time, SqlType{TypeId::timestamptz}, std::move(args));
    }
    return nofn();
}

// ---- FROM

namespace {

// A plan reads its correlation frame (BK::outer) itself, not in a subquery's.
bool correlated(const BExpr& e)
{
    if (e.kind == BK::outer) return true;
    for (const auto& a: e.args) {
        if (a && correlated(*a)) return true;
    }
    for (const auto& a: e.items) {
        if (a && correlated(*a)) return true;
    }
    return (e.else_ && correlated(*e.else_)) || (e.lhs && correlated(*e.lhs));
}

bool correlated(const Plan& p)
{
    auto any = [](const std::vector<BExprP>& es) {
        for (const auto& e: es) {
            if (e && correlated(*e)) return true;
        }
        return false;
    };
    if ((p.pred && correlated(*p.pred)) || any(p.exprs) || any(p.exprs2)) return true;
    for (const auto& r: p.rows) {
        if (any(r)) return true;
    }
    // A LATERAL item's body and an apply's reads their own frame (made of in's
    // row by exprs, checked above), not this plan's (PB5: pg-boss's queue stats).
    if (p.kind == PK::lateral || p.kind == PK::apply) return p.in && correlated(*p.in);
    return (p.in && correlated(*p.in)) || (p.in2 && correlated(*p.in2));
}

// The work table's reads in a plan: its tree's and its expressions' subqueries'.
int work_reads(const Plan& p, int cte);

int work_reads(const BExpr& e, int cte)
{
    int n = e.sub ? work_reads(*e.sub, cte) : 0;
    for (const auto& a: e.args) n += a ? work_reads(*a, cte) : 0;
    for (const auto& a: e.items) n += a ? work_reads(*a, cte) : 0;
    if (e.else_) n += work_reads(*e.else_, cte);
    if (e.lhs) n += work_reads(*e.lhs, cte);
    return n;
}

int work_reads(const Plan& p, int cte)
{
    int n = p.kind == PK::worktable && p.cte == cte;
    if (p.in) n += work_reads(*p.in, cte);
    if (p.in2) n += work_reads(*p.in2, cte);
    if (p.pred) n += work_reads(*p.pred, cte);
    for (const auto& e: p.exprs) n += e ? work_reads(*e, cte) : 0;
    for (const auto& e: p.exprs2) n += e ? work_reads(*e, cte) : 0;
    return n;
}

// PostgreSQL's checks of a recursive term (checkWellFormedRecursion): it reads
// the work table once, not in a subquery, not on an outer join's nullable
// side, not under an aggregate. Each would loop or be wrong.
Expected<void> check_recursive_term(const Plan& p, int cte, const std::string& name)
{
    auto err = [&](std::string m) { return sql_error("42P19", std::move(m)); };
    auto in_sub = [&](const BExprP& e) { return e && work_reads(*e, cte) > 0; };
    if (in_sub(p.pred)) return err(std::format("recursive reference to query \"{}\" must not appear within a subquery", name));
    for (const auto& e: p.exprs) {
        if (in_sub(e)) return err(std::format("recursive reference to query \"{}\" must not appear within a subquery", name));
    }
    if (p.kind == PK::aggregate && p.in && work_reads(*p.in, cte)) {
        return err("aggregate functions are not allowed in a recursive query's recursive term");
    }
    if (p.kind == PK::join || p.kind == PK::bind_join || p.kind == PK::lateral) {
        const bool l = p.in && work_reads(*p.in, cte), r = p.in2 && work_reads(*p.in2, cte);
        if ((p.join == JoinKind::left && r) || (p.join == JoinKind::right && l) || (p.join == JoinKind::full && (l || r))) {
            return err(std::format("recursive reference to query \"{}\" must not appear within an outer join", name));
        }
    }
    if (p.in) {
        LOGOS_TRY_VOID(check_recursive_term(*p.in, cte, name));
    }
    if (p.in2) {
        LOGOS_TRY_VOID(check_recursive_term(*p.in2, cte, name));
    }
    return {};
}

}

Expected<PlanP> Binder::unknowns_as_text(PlanP p)
{
    bool any = false;
    for (const auto& t: p->types) any |= t.id == TypeId::unknown;
    if (!any) return p;
    auto pr = std::make_shared<Plan>();
    pr->kind = PK::project;
    pr->in = p;
    pr->names = p->names;
    pr->origins = p->origins;
    for (size_t i = 0; i < p->types.size(); i++) {
        auto c = colref(int(i), p->types[i]);
        if (p->types[i].id == TypeId::unknown) {
            LOGOS_TRY(c, coerce(c, SqlType{TypeId::text}));
        }
        pr->types.push_back(c->type);
        pr->exprs.push_back(std::move(c));
    }
    return PlanP(pr);
}

Expected<PlanP> Binder::cte_plan(CteDef& c)
{
    if (stack_too_deep()) [[unlikely]] return stack_depth_error();
    auto saved = cte_env_;
    cte_env_ = c.env;
    auto restore = [&] { cte_env_ = saved; };

    Scope sc;
    sc.parent = c.parent;
    sc.corr = c.corr;

    const Query& q = *c.q;
    const bool recursive = c.recursive && q.op == SetOp::union_ && q.order.empty() && !q.limit && !q.offset && !q.locking;
    if (!recursive) {
        if (c.recursive) cte_env_.push_back(&c);
        c.binding = c.recursive;
        auto p = query(q, c.parent, c.corr);
        c.binding = false;
        restore();
        if (!p) return p;
        return unknowns_as_text(*p);
    }

    // The body's own WITH: visible to both terms.
    std::vector<std::unique_ptr<CteDef>> inner;
    for (const auto& w: q.with) {
        auto d = std::make_unique<CteDef>();
        d->name = w.name;
        d->cols = w.cols;
        d->q = w.query.get();
        d->recursive = q.recursive;
        d->parent = c.parent;
        d->corr = c.corr;
        d->env = cte_env_;
        cte_env_.push_back(d.get());
        inner.push_back(std::move(d));
    }

    // The anchor, then the recursive term over the work table.
    cte_env_.push_back(&c);
    c.binding = c.in_anchor = true;
    auto anchor = query(*q.left, c.parent, c.corr);
    c.binding = c.in_anchor = false;
    cte_env_.pop_back();
    if (!anchor) {
        restore();
        return anchor;
    }
    auto anchor_text = unknowns_as_text(*anchor);
    if (!anchor_text) {
        restore();
        return anchor_text;
    }
    PlanP a = *anchor_text;
    c.work_id = next_cte_++;
    c.work_types = a->types;
    // Its column list names the anchor's first columns (Q-R11: it replaced
    // the names whole, a longer list read past the row).
    if (c.cols.size() > a->types.size()) {
        restore();
        return sql_error("42P10", std::format("WITH query \"{}\" has {} columns available but {} columns specified", c.name,
                                              a->types.size(), c.cols.size()));
    }
    c.work_names = a->names;
    for (size_t i = 0; i < c.cols.size(); i++) c.work_names[i] = c.cols[i];
    c.work_used = false;
    cte_env_.push_back(&c);
    auto rterm = query(*q.right, c.parent, c.corr);
    restore();
    if (!rterm) {
        c.work_id = 0;
        return rterm;
    }
    if (!c.work_used) {
        // A query of WITH RECURSIVE that does not read itself is not
        // recursive (PostgreSQL's): its UNION once.
        c.work_id = 0;
        cte_env_ = c.env;
        auto p = query(q, c.parent, c.corr);
        restore();
        return p;
    }
    PlanP r = *rterm;
    LOGOS_TRY_VOID(check_recursive_term(*r, c.work_id, c.name));
    if (work_reads(*r, c.work_id) > 1) {
        return sql_error("42P19", std::format("recursive reference to query \"{}\" must not appear more than once", c.name));
    }
    if (r->types.size() != a->types.size()) {
        return sql_error("42601", "each UNION query must have the same number of columns");
    }
    // The recursive term's types are the anchor's: the UNION's type of a
    // column must be the anchor's, typmod too (PostgreSQL's 42804; Q-R11: a
    // wider type was cast back each step, which could loop forever). An
    // integer of another width is cast back, checked (22003 past the
    // anchor's): `SELECT 37 UNION ALL SELECT bigint_id ...` is taken, where
    // PostgreSQL refuses it.
    bool cast_needed = false;
    for (size_t i = 0; i < a->types.size(); i++) {
        if (is_integer(a->types[i].id) && is_integer(r->types[i].id)) {
            if (r->types[i].id != a->types[i].id) cast_needed = true;
            continue;
        }
        const auto t = common_type(a->types[i], r->types[i]);
        const int mod = a->types[i].mod == r->types[i].mod ? a->types[i].mod : -1;
        if (!t || t->id != a->types[i].id || (t->id == TypeId::array && t->elem != a->types[i].elem) || mod != a->types[i].mod) {
            const SqlType overall{t ? t->id : r->types[i].id, mod, t ? t->elem : r->types[i].elem};
            return sql_error("42804", std::format("recursive query \"{}\" column {} has type {} in non-recursive term but type {} overall",
                                                  c.name, i + 1, tname(a->types[i]), tname(overall)));
        }
        if (r->types[i].id != a->types[i].id) cast_needed = true;
    }
    if (cast_needed) {
        auto p = std::make_shared<Plan>();
        p->kind = PK::project;
        p->in = r;
        p->types = a->types;
        p->names = a->names;
        for (size_t i = 0; i < a->types.size(); i++) {
            LOGOS_TRY(auto x, coerce(colref(int(i), r->types[i]), a->types[i]));
            p->exprs.push_back(x);
        }
        r = p;
    }
    auto p = std::make_shared<Plan>();
    p->kind = PK::recursive;
    p->in = a;
    p->in2 = r;
    p->all = q.all;
    p->cte = c.work_id;
    p->types = a->types;
    p->names = c.work_names;
    c.work_id = 0;
    return p;
}

// A relation of FROM: a table, a view, a CTE, a subquery. Its plan's rows are
// the relation's columns; the scope gets its Rel.
Expected<PlanP> Binder::relation(const TableRef& t, Scope& s)
{
    auto r = relation_body(t, s);
    if (!r && t.pos && !view_depth_ && t.kind != TableRef::K::subquery && t.kind != TableRef::K::join) [[unlikely]] {
        return Unexpected(with_position(std::move(r.error()), t.pos));
    }
    return r;
}

Expected<PlanP> Binder::relation_body(const TableRef& t, Scope& s)
{
    if (t.has_col_defs && t.kind != TableRef::K::function) [[unlikely]] {
        // PB1: gram.y's alias_clause of a table or a subquery takes names only.
        const auto& d = t.col_defs[0].type;
        const auto word = d.name.substr(0, d.name.find(' '));
        return sql_error_at("42601", std::format("syntax error at or near \"{}\"", word), d.pos);
    }
    PlanP plan;
    std::string alias = t.alias;
    std::string rel_schema;
    std::vector<BExprP> lat_corr;   // LATERAL's: its correlation values over the FROM's slots
    std::vector<ColumnOrigin> origins;
    std::vector<int> pk_cols;   // a table's primary key (F67)
    std::vector<int> not_null_cols;
    uint32_t table_oid = 0;
    std::string ext_key;
    auto own_origins = [&](uint64_t rid, size_t n) {
        table_oid = st_.pg_oid(rid);
        const uint32_t oid = st_.pg_oid(rid);
        for (size_t i = 0; i < n; i++) origins.push_back(ColumnOrigin{oid, int16_t(i + 1)});
    };
    if (t.kind == TableRef::K::subquery && t.lateral) {
        lateral_++;
        auto lq = query(*t.query, &s, &lat_corr);
        lateral_--;
        LOGOS_TRY(plan, std::move(lq));
        origins = plan->origins;
        if (alias.empty() || alias == "*subquery*") {
            alias = "";
        }
    }
    else if (t.kind == TableRef::K::function) {
        // generate_series(start, stop[, step]) of integers or numerics, PostgreSQL's: its
        // arguments see the FROM's items before it (LATERAL), as a LATERAL
        // subquery's body does.
        Scope fs;
        fs.parent = &s;
        fs.corr = &lat_corr;
        fs.no_aggs = "functions in FROM";
        // Named and VARIADIC arguments as positional ones.
        std::vector<ExprP> targs = t.args;
        const std::string fq = t.schema.empty() || t.schema == "pg_catalog" ? t.name : t.schema + "." + t.name;
        const bool user = user_named(fq);
        if (!user && (!t.arg_names.empty() || t.variadic >= 0)) {
            Expr fe;
            fe.kind = EK::func;
            fe.pos = t.pos;
            fe.op = t.name;
            fe.args = t.args;
            fe.arg_names = t.arg_names;
            fe.arg_name_pos = t.arg_name_pos;
            fe.variadic = t.variadic;
            LOGOS_TRY(auto n, named_args(fe, fs));
            if (n->kind != EK::func) return sql_error("0A000", std::format("VARIADIC arguments of {} in FROM are not supported", t.name));
            targs = n->args;
        }
        std::vector<BExprP> args;
        for (const auto& a: targs) {
            LOGOS_TRY(auto e, expr(*a, fs));
            args.push_back(std::move(e));
        }
        // PB1: a column definition list's fields (its function's columns).
        LOGOS_TRY(const auto cdefs, col_def_fields(t));
        bool cdefs_taken = false;
        // G12: generate_subscripts(a, d[, reverse]) as generate_series over the dimension's bounds.
        bool subscripts = false;
        if (t.name == "generate_subscripts" && (args.size() == 2 || args.size() == 3)) {
            LOGOS_TRY(subscripts, subscripts_as_series(args));
        }
        // string_to_table(...) as unnest(string_to_array(...)).
        bool split = false;
        std::string range_name = t.name;   // G14: unnest(multirange), range_minus_multi, ...
        LOGOS_TRY(const bool ranged_srf, range_srf(range_name, args));
        if (t.name == "string_to_table" && (args.size() == 2 || args.size() == 3)) {
            LOGOS_TRY(auto sa, array_func("string_to_array", args, split));
            if (split && sa) args = {sa};
            else split = false;
        }
        auto arg_types = [&] {
            std::string r;
            for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->type);
            return r;
        };
        if (t.jtable) {
            LOGOS_TRY(plan, json_table(t, fs));
            if (alias.empty()) alias = "json_table";
            if (t.col_aliases.size() > plan->types.size()) {
                return Unexpected(unplaced(sql_error("42P10", std::format("JSON_TABLE function has {} columns available but {} columns specified",
                                                                          plan->types.size(), t.col_aliases.size()))
                                               .error()));
            }
        }
        else if (t.name == "pg_get_keywords" && (t.schema.empty() || t.schema == "pg_catalog")) {
            // pg_get_keywords(): PostgreSQL's columns, the grammar's words.
            if (!args.empty()) {
                return missing_function(std::format("{}({})", t.name, arg_types()), t.name, args.size());
            }
            plan = std::make_shared<Plan>();
            plan->kind = PK::values;
            const SqlType text{TypeId::text};
            for (const auto& k: sql_keywords()) {
                const bool u = k.catcode == 'U';
                plan->rows.push_back({constant(Value::of_text(TypeId::text, k.word), text),
                                      constant(Value::of_text(TypeId::text, u ? "U" : "R"), text),
                                      constant(Value::of_bool(k.bare), SqlType{TypeId::boolean}),
                                      constant(Value::of_text(TypeId::text, u ? "unreserved" : "reserved"), text),
                                      constant(Value::of_text(TypeId::text, k.bare ? "can be bare label" : "requires AS"), text)});
            }
            plan->types = {text, text, SqlType{TypeId::boolean}, text, text};
            plan->names = {"word", "catcode", "barelabel", "catdesc", "baredesc"};
            if (alias.empty()) alias = t.name;
        }
        else if ((t.name == "pg_available_extensions" || t.name == "pg_available_extension_versions") &&
                 (t.schema.empty() || t.schema == "pg_catalog")) {
            // E1 (docs/sql-fts-extensions-design.md): the built-in extensions,
            // the installed versions (psql's \dx).
            if (!args.empty()) {
                return missing_function(std::format("{}({})", t.name, arg_types()), t.name, args.size());
            }
            plan = std::make_shared<Plan>();
            plan->kind = PK::values;
            const SqlType name{TypeId::name}, text{TypeId::text}, boolean{TypeId::boolean};
            auto txt = [&](std::string_view v) { return constant(Value::of_text(TypeId::text, std::string(v)), text); };
            auto nm = [&](std::string_view v) { return constant(Value::of_text(TypeId::name, std::string(v)), name); };
            auto installed = [&](const BuiltinExtension& b) -> std::optional<std::string> {
                if (b.name == "plpgsql") return std::string("1.0");
                if (auto x = st_.extension(b.name)) return x->version;
                return std::nullopt;
            };
            if (t.name == "pg_available_extensions") {
                for (const auto& b: builtin_extensions()) {
                    const auto v = installed(b);
                    plan->rows.push_back({nm(b.name), txt(b.default_version), v ? txt(*v) : constant(Value::null_of(TypeId::text), text),
                                          txt(b.comment)});
                }
                plan->types = {name, text, text, text};
                plan->names = {"name", "default_version", "installed_version", "comment"};
            }
            else {
                for (const auto& b: builtin_extensions()) {
                    const auto v = installed(b);
                    for (auto ver: b.versions) {
                        plan->rows.push_back({nm(b.name), txt(ver), constant(Value::of_bool(v && *v == ver), boolean),
                                              constant(Value::of_bool(b.superuser), boolean), constant(Value::of_bool(b.trusted), boolean),
                                              constant(Value::of_bool(b.relocatable), boolean),
                                              b.name == "plpgsql" ? nm("pg_catalog") : constant(Value::null_of(TypeId::name), name),
                                              constant(Value::null_of(TypeId::array), SqlType::array_of(name)), txt(b.comment)});
                    }
                }
                plan->types = {name, text, boolean, boolean, boolean, boolean, name, SqlType::array_of(name), text};
                plan->names = {"name", "version", "installed", "superuser", "trusted", "relocatable", "schema", "requires", "comment"};
            }
            if (alias.empty()) alias = t.name;
        }
        else if ((t.name == "aclexplode" || t.name == "pg_options_to_table") && (t.schema.empty() || t.schema == "pg_catalog")) {
            // CL7: aclexplode(aclitem[]): a project_set over one row, a column a
            // SrfCall; PB5: pg_options_to_table(text[]) as it (tsrf 1).
            const bool options = t.name == "pg_options_to_table";
            const SqlType acls = SqlType::array_of(SqlType{options ? TypeId::text : TypeId::aclitem});
            if (args.size() != 1 || !(is_unknown(args[0]) || args[0]->type == acls)) {
                return missing_function(std::format("{}({})", t.name, arg_types()), t.name, args.size());
            }
            LOGOS_TRY(args[0], coerce(args[0], acls));
            const auto cols = options ? options_table_columns() : aclexplode_columns();
            auto one = std::make_shared<Plan>();
            one->kind = PK::one;
            plan = std::make_shared<Plan>();
            plan->kind = PK::project_set;
            plan->in = one;
            for (size_t i = 0; i < cols.size(); i++) {
                SrfCall c;
                c.kind = SrfCall::Kind::aclexplode;
                c.tsrf = options ? 1 : 0;
                c.col = int(i);
                c.type = cols[i].type;
                c.args = {args[0]};
                plan->srfs.push_back(std::move(c));
                plan->types.push_back(cols[i].type);
                plan->names.push_back(cols[i].name);
            }
            if (alias.empty()) alias = t.name;
        }
        else if (const int jr = json_record_fn(t.name); jr >= 0 && (t.schema.empty() || t.schema == "pg_catalog")) {
            // PB1 (docs/sql-pgboss-design.md): json[b]_to_record[set] (a column
            // definition list's columns), json[b]_populate_record[set] (its
            // base's type's): a project_set over one row, a column a SrfCall.
            const SqlType jt{jr & 1 ? TypeId::jsonb : TypeId::json};
            const bool populate = jr & 4;
            if (args.size() != (populate ? 2u : 1u) || !(is_unknown(args.back()) || args.back()->type.id == jt.id)) {
                return missing_function(std::format("{}({})", t.name, arg_types()), t.name, args.size());
            }
            LOGOS_TRY(args.back(), coerce(args.back(), jt));
            std::vector<RecordField> fields;
            int32_t bshape = -1;
            bool anon = false;
            if (populate) {
                if (is_unknown(args[0])) {
                    return sql_error("42804", "could not determine polymorphic type because input has type unknown");
                }
                if (args[0]->type.id != TypeId::record) return sql_error("22023", std::format("first argument of {} must be a row type", t.name));
                if (!record_shape_name(args[0]->type.mod)) {
                    // A record of no type (ROW(...), NULL::record): the result
                    // is record, its columns a column definition list's; a
                    // base's own shape matched against it as it runs.
                    if (!t.has_col_defs) return sql_error_at("42601", "a column definition list is required for functions returning \"record\"", t.pos);
                    fields = cdefs;
                    cdefs_taken = true;
                    anon = true;
                    bshape = args[0]->type.mod;
                }
                else {
                    if (t.has_col_defs) {
                        return sql_error_at("42601", "a column definition list is only allowed for functions returning \"record\"", t.col_defs_pos);
                    }
                    const auto fs = record_shape_fields(args[0]->type.mod);
                    fields.assign(fs.begin(), fs.end());
                }
            }
            else {
                if (!t.has_col_defs) return sql_error_at("42601", "a column definition list is required for functions returning \"record\"", t.pos);
                fields = cdefs;
                cdefs_taken = true;
            }
            const int32_t shape = record_shape(fields);
            auto one = std::make_shared<Plan>();
            one->kind = PK::one;
            plan = std::make_shared<Plan>();
            plan->kind = PK::project_set;
            plan->in = one;
            for (size_t i = 0; i < fields.size(); i++) {
                SrfCall c;
                c.kind = SrfCall::Kind::json_record;
                c.jrec = uint8_t(jr | (anon ? 8 : 0));
                c.shape = shape;
                c.bshape = bshape;
                c.col = int(i);
                c.type = fields[i].type;
                c.args = args;
                plan->srfs.push_back(std::move(c));
                plan->types.push_back(fields[i].type);
                plan->names.push_back(fields[i].name);
            }
            if (alias.empty()) alias = t.name;
        }
        else if (const auto js = json_srf_of(t.name)) {
            // json(b)_each, _object_keys, _array_elements (J2): a project_set over one
            // row, a function per column, their rows side by side.
            const SqlType jt{js->second ? TypeId::jsonb : TypeId::json};
            if (js->first == JsonSrf::path_query) {
                LOGOS_TRY(args, json_path_args(t.name, std::move(args)));
            }
            else {
                if (args.size() != 1 || !(is_unknown(args[0]) || args[0]->type.id == jt.id)) {
                    return missing_function(std::format("{}({})", t.name, arg_types()), t.name, args.size());
                }
                LOGOS_TRY(args[0], coerce(args[0], jt));
            }
            const auto cols = json_srf_columns(js->first, jt);
            auto one = std::make_shared<Plan>();
            one->kind = PK::one;
            plan = std::make_shared<Plan>();
            plan->kind = PK::project_set;
            plan->in = one;
            for (size_t i = 0; i < cols.size(); i++) {
                SrfCall c;
                c.kind = SrfCall::Kind::json;
                c.jsrf = js->first;
                c.col = int(i);
                c.type = cols[i].type;
                c.args = js->first == JsonSrf::path_query ? args : std::vector<BExprP>{args[0]};
                plan->srfs.push_back(std::move(c));
                plan->types.push_back(cols[i].type);
                plan->names.push_back(cols[i].name);
            }
            if (alias.empty()) alias = t.name;
            // A function without OUT parameters: its column is its alias
            // (json(b)_array_elements' is `value`).
            else if (t.col_aliases.empty() && js->first == JsonSrf::path_query) plan->names = {alias};
        }
        else if ((t.name == "regexp_matches" || t.name == "regexp_split_to_table") && (args.size() == 2 || args.size() == 3)
                 && std::ranges::all_of(args, [](const BExprP& a) { return is_unknown(a) || is_string(a->type.id); })) {
            // docs/sql-regex-design.md, R2: regexp_matches a text[] a match;
            // regexp_split_to_table the pieces, unnest of regexp_split_to_array's.
            for (auto& a: args) {
                if (a->type.id != TypeId::text) {
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
                }
            }
            const SqlType texts = SqlType::array_of(SqlType{TypeId::text});
            auto one = std::make_shared<Plan>();
            one->kind = PK::one;
            plan = std::make_shared<Plan>();
            plan->in = one;
            if (t.name == "regexp_matches") {
                plan->kind = PK::project_set;
                SrfCall c;
                c.kind = SrfCall::Kind::regexp_matches;
                c.type = texts;
                c.args = std::move(args);
                plan->srfs.push_back(std::move(c));
                plan->types = {texts};
            }
            else {
                plan->kind = PK::range;
                plan->series = true;
                plan->unnest = true;
                plan->exprs = {call(Fn::regexp_split_table, texts, std::move(args))};
                plan->types = {SqlType{TypeId::text}};
            }
            plan->names = {alias.empty() || !t.col_aliases.empty() ? t.name : alias};
            if (alias.empty()) alias = t.name;
        }
        else if ((t.name == "unnest" && args.size() == 1 && args[0]->type.id == TypeId::tsvector)
                 || (tsearch::srf_of(t.name) && (t.schema.empty() || t.schema == "pg_catalog"))) {
            // FTS1: unnest(tsvector), FTS2: ts_parse, ts_token_type, ts_debug,
            // ts_stat: a project_set over one row, a column a SrfCall.
            const auto f = tsearch::srf_of(t.name).value_or(tsearch::Srf::unnest);
            if (f != tsearch::Srf::unnest) {
                LOGOS_TRY_VOID(ts_srf_args(uint8_t(f), t.name, args));
            }
            const auto cols = tsearch::srf_columns(f);
            auto one = std::make_shared<Plan>();
            one->kind = PK::one;
            plan = std::make_shared<Plan>();
            plan->kind = PK::project_set;
            plan->in = one;
            for (size_t i = 0; i < cols.size(); i++) {
                SrfCall c;
                c.kind = SrfCall::Kind::tsearch;
                c.tsrf = uint8_t(f);
                c.col = int(i);
                c.type = cols[i].type;
                c.args = args;
                plan->srfs.push_back(std::move(c));
                plan->types.push_back(cols[i].type);
                plan->names.push_back(cols[i].name);
            }
            if (alias.empty()) alias = t.name;
        }
        else if (t.name == "unnest" || split || ranged_srf || (t.name == "pg_listening_channels" && args.empty())) {
            // unnest(array): its elements, a row each; pg_listening_channels():
            // the session's channels' (docs/sql-notify-design.md).
            if (t.name == "pg_listening_channels") {
                args.push_back(call(Fn::listening_channels, SqlType::array_of(SqlType{TypeId::text}), {}));
            }
            if (t.name == "unnest" && args.size() >= 2
                && std::ranges::all_of(args, [](const BExprP& a) { return a->type.id == TypeId::array; })) {
                // H-R8: unnest(a, b, ...) in FROM (PostgreSQL's ROWS FROM of each
                // unnest): the arrays side by side, the shorter ones' rows NULL.
                auto one = std::make_shared<Plan>();
                one->kind = PK::one;
                plan = std::make_shared<Plan>();
                plan->kind = PK::project_set;
                plan->in = one;
                for (auto& a: args) {
                    SrfCall c;
                    c.kind = SrfCall::Kind::unnest;
                    const SqlType et = a->type.element();
                    c.type = et.id == TypeId::unknown ? SqlType{TypeId::text} : et;
                    c.args = {a};
                    plan->types.push_back(c.type);
                    plan->names.push_back("unnest");
                    plan->srfs.push_back(std::move(c));
                }
                if (alias.empty()) alias = t.name;
            }
            else if (args.size() != 1 || args[0]->type.id != TypeId::array) {
                return missing_function(std::format("{}({})", t.name, arg_types()), t.name, args.size());
            }
            else {
                auto one = std::make_shared<Plan>();
                one->kind = PK::one;
                plan = std::make_shared<Plan>();
                plan->kind = PK::range;
                plan->series = true;
                plan->unnest = true;
                plan->in = one;
                const SqlType et = args[0]->type.element();
                plan->exprs = std::move(args);
                plan->types = {et.id == TypeId::unknown ? SqlType{TypeId::text} : et};
                plan->names = {t.name};
                if (alias.empty()) alias = t.name;
                else if (t.col_aliases.empty()) plan->names = {alias};
            }
        }
        else if (t.name != "generate_series" && !subscripts) {
            // Another function: a scalar one's value as one row, PostgreSQL's; a
            // composite's fields its columns (pg_input_error_info's).
            ast::Expr fe;
            fe.kind = EK::func;
            fe.pos = t.pos;
            fe.op = t.schema.empty() || t.schema == "pg_catalog" ? t.name : t.schema + "." + t.name;
            fe.args = targs;
            if (user) {
                fe.arg_names = t.arg_names;
                fe.arg_name_pos = t.arg_name_pos;
                fe.variadic = t.variadic;
            }
            // A user function's set (docs/sql-functions-design.md): a project_set
            // over one row, a column each of its result's.
            std::vector<SrfCall> fsrfs;
            fs.srfs = &fsrfs;
            LOGOS_TRY(auto v, expr(fe, fs));
            fs.srfs = nullptr;
            if (v->kind == BK::srf && fsrfs.size() == 1 && fsrfs[0].kind == SrfCall::Kind::partition) {
                // P1b: pg_partition_ancestors (a column), pg_partition_tree (its record's).
                auto one = std::make_shared<Plan>();
                one->kind = PK::one;
                plan = std::make_shared<Plan>();
                plan->kind = PK::project_set;
                plan->in = one;
                if (fsrfs[0].tsrf == 1) {
                    const auto cols = partition_tree_columns();
                    for (size_t i = 0; i < cols.size(); i++) {
                        SrfCall c = fsrfs[0];
                        c.col = int(i);
                        c.type = cols[i].type;
                        plan->srfs.push_back(std::move(c));
                        plan->types.push_back(cols[i].type);
                        plan->names.push_back(cols[i].name);
                    }
                }
                else {
                    SrfCall c = fsrfs[0];
                    c.col = 0;
                    plan->srfs.push_back(c);
                    plan->types.push_back(c.type);
                    plan->names.push_back("relid");   // its OUT parameter's
                }
                if (alias.empty()) alias = t.name;
            }
            else if (v->kind == BK::srf && fsrfs.size() == 1 && fsrfs[0].kind == SrfCall::Kind::user) {
                SrfCall base = fsrfs[0];
                LOGOS_TRY(base.ufn, col_defs_applied(t, base.ufn, cdefs));
                if (t.has_col_defs) base.type = base.ufn->ret;
                cdefs_taken = true;
                const Function& uf = *base.ufn;
                auto one = std::make_shared<Plan>();
                one->kind = PK::one;
                plan = std::make_shared<Plan>();
                plan->kind = PK::project_set;
                plan->in = one;
                if (uf.ret.id == TypeId::record && !uf.cols.empty()) {
                    for (size_t i = 0; i < uf.cols.size(); i++) {
                        SrfCall c = base;
                        c.col = int(i);
                        c.type = uf.cols[i].second;
                        plan->srfs.push_back(std::move(c));
                        plan->types.push_back(uf.cols[i].second);
                        plan->names.push_back(uf.cols[i].first);
                    }
                }
                else {
                    SrfCall c = base;
                    c.col = 0;
                    plan->srfs.push_back(std::move(c));
                    plan->types.push_back(base.type);
                    // One OUT or TABLE column: its name; else the alias, the function's.
                    plan->names.push_back(!uf.cols.empty() ? uf.cols[0].first : alias.empty() ? t.name : alias);
                }
                if (alias.empty()) alias = t.name;
            }
            else {
            if (v->kind == BK::srf) return sql_error("0A000", "set-returning functions must appear at top level of FROM");
            if (v->kind == BK::call && v->fn == Fn::user && v->ufn) {
                LOGOS_TRY(v->ufn, col_defs_applied(t, v->ufn, cdefs));
                if (t.has_col_defs) v->type = v->ufn->ret;
                cdefs_taken = true;
            }
            auto one = std::make_shared<Plan>();
            one->kind = PK::one;
            plan = std::make_shared<Plan>();
            plan->kind = PK::project;
            plan->in = one;
            const auto fields = v->type.id == TypeId::record ? record_shape_fields(v->type.mod) : std::span<const RecordField>{};
            if (!fields.empty()) {
                for (size_t i = 0; i < fields.size(); i++) {
                    plan->exprs.push_back(call(Fn::record_field, fields[i].type,
                                               {v, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4})}));
                    plan->types.push_back(fields[i].type);
                    plan->names.push_back(fields[i].name);
                }
            }
            else {
                plan->types = {v->type};
                plan->exprs.push_back(std::move(v));
                plan->names = {alias.empty() ? t.name : alias};   // a scalar function's column is its alias
            }
            if (alias.empty()) alias = t.name;
            }
        }
        else {
        bool ok = (t.name == "generate_series" || subscripts) && (args.size() == 2 || args.size() == 3);
        TypeId rt = TypeId::int4;
        const auto ts = ok ? timestamp_series(args) : std::nullopt;
        if (ts) {
            rt = *ts;
        }
        else for (const auto& a: args) {
            const TypeId id = a->type.id;
            ok = ok && (is_integer(id) || id == TypeId::numeric || id == TypeId::unknown);
            if (id == TypeId::int8 && rt == TypeId::int4) rt = TypeId::int8;
            if (id == TypeId::numeric) rt = TypeId::numeric;
        }
        if (!ok) {
            return missing_function(std::format("{}({})", t.name, arg_types()), t.name, args.size());
        }
        for (size_t i = 0; i < args.size(); i++) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{ts && i == 2 ? TypeId::interval : rt}));
        }
        auto one = std::make_shared<Plan>();
        one->kind = PK::one;
        plan = std::make_shared<Plan>();
        plan->kind = PK::range;
        plan->series = true;
        plan->in = one;
        plan->exprs = std::move(args);
        plan->types = {SqlType{rt}};
        plan->names = {t.name};
        if (alias.empty()) alias = t.name;
        else if (t.col_aliases.empty()) plan->names = {alias};   // PostgreSQL: a scalar function's column is its alias
        }
        if (t.has_col_defs && !cdefs_taken) {
            return sql_error_at("42601", "a column definition list is only allowed for functions returning \"record\"", t.col_defs_pos);
        }
    }
    else if (t.kind == TableRef::K::subquery) {
        // Not LATERAL: the enclosing query's scope, this query's frame.
        from_sub_.push_back(depth_);
        auto sq = query(*t.query, s.parent, s.corr);
        from_sub_.pop_back();
        LOGOS_TRY(plan, std::move(sq));
        LOGOS_TRY(plan, unknowns_as_text(plan));
        origins = plan->origins;
        if (alias.empty() || alias == "*subquery*") {
            alias = "";
        }
    }
    else {
        const bool aliased = !alias.empty();
        if (alias.empty()) {
            alias = t.name;
        }
        CteDef* cte = nullptr;
        for (auto it = cte_env_.rbegin(); it != cte_env_.rend() && t.schema.empty(); ++it) {
            if ((*it)->name == t.name) {
                cte = *it;
                break;
            }
        }
        const std::string key = cte ? std::string{} : st_.resolve(t.schema, t.name);
        if (!aliased && !key.empty()) rel_schema = st_.schema_name(key_schema(key));
        if (!key.empty() && !t.schema.empty()) need_schema(key_schema(key), uint32_t(t.pos));
        if (cte && cte->binding) {
            if (cte->in_anchor) {
                return sql_error("42P19", std::format("recursive reference to query \"{}\" must not appear within its non-recursive term",
                                                      cte->name));
            }
            const Query& cq = *cte->q;
            if (cq.op == SetOp::union_ && !cq.order.empty()) return sql_error("0A000", "ORDER BY in a recursive query is not implemented");
            if (cq.op == SetOp::union_ && cq.limit) return sql_error("0A000", "LIMIT in a recursive query is not implemented");
            if (cq.op == SetOp::union_ && cq.offset) return sql_error("0A000", "OFFSET in a recursive query is not implemented");
            if (cq.op == SetOp::union_ && cq.locking) {
                return sql_error("0A000", "FOR UPDATE/SHARE in a recursive query is not implemented");
            }
            return sql_error("42P19", std::format("recursive query \"{}\" does not have the form non-recursive-term UNION [ALL] recursive-term",
                                                  cte->name));
        }
        if (cte && cte->dml && !cte->returning) {
            return sql_error("0A000", std::format("WITH query \"{}\" does not have a RETURNING clause", cte->name));
        }
        if (cte) {
            if (cte->work_id) {
                cte->work_used = true;
                plan = std::make_shared<Plan>();
                plan->kind = PK::worktable;
                plan->cte = cte->work_id;
                plan->types = cte->work_types;
                plan->names = cte->work_names;
            }
            else {
                LOGOS_TRY(plan, cte_plan(*cte));
                if (s.parent != cte->parent && correlated(*plan)) {
                    // Its correlation frame is its own level's, not this one's.
                    return sql_error("0A000", std::format("WITH query \"{}\" refers to an outer query's columns: it is read "
                                                          "only at the level of its WITH, not in a subquery", cte->name));
                }
                if (!cte->cols.empty()) {
                    if (cte->cols.size() > plan->names.size()) {
                        return sql_error("42P10", std::format("WITH query \"{}\" has {} columns available but {} columns specified",
                                                              cte->name, plan->names.size(), cte->cols.size()));
                    }
                    for (size_t i = 0; i < cte->cols.size(); i++) plan->names[i] = cte->cols[i];
                }
                origins = plan->origins;
            }
        }
        else if (auto v = st_.view(key)) {
            // A view reading itself (CREATE OR REPLACE VIEW makes one):
            // PostgreSQL's error, not an endless descent (Q-R7).
            if (std::ranges::find(view_keys_, key) != view_keys_.end()) {
                return sql_error("42P17", std::format("infinite recursion detected in rules for relation \"{}\"", v->name));
            }
            auto saved = cte_env_;
            cte_env_.clear();
            need_relation(v->oid, 'r', "view", v->name, nullptr, nullptr);   // G7b2
            view_depth_++;
            view_keys_.push_back(std::string(key));
            // Its relations: its owner's privileges and policies; H-R5: a
            // security_invoker view's the reader's (an enclosing view's owner).
            perm_as_.push_back(v->security_invoker() ? AsInvoker : st_.owner_of(v->oid));
            view_locking_ = locking_;   // P1a: FOR UPDATE | SHARE reaches its relations (markQueryForLocking)
            auto p = query(*v->query, nullptr, nullptr);
            perm_as_.pop_back();
            view_keys_.pop_back();
            view_depth_--;
            cte_env_ = saved;
            LOGOS_TRY(plan, std::move(p));
            for (size_t i = 0; i < v->cols.size() && i < plan->names.size(); i++) plan->names[i] = v->cols[i];
            own_origins(v->oid, plan->names.size());   // PostgreSQL's: the view's columns, not its tables'
        }
        else if (auto ext = st_.external(key)) {
            plan = std::make_shared<Plan>();
            plan->kind = PK::external;
            plan->ext = ext;
            ext_key = key;
            if (ext->name == "pg_hba_file_rules" && st_.has_roles()) {   // CL6
                PermNeed n;
                n.kind = 'S';
                n.name = ext->name;
                perms.push_back(std::move(n));
            }
            plan->pattern = scan_pattern_of(*ext);
            plan->types = ext->types;
            plan->names = ext->cols;
        }
        else if (auto seq = st_.sequence(key)) {
            // A sequence's one row (SQ1).
            LOGOS_TRY(auto ext, sequence_relation(seq));
            plan = std::make_shared<Plan>();
            plan->kind = PK::external;
            plan->ext = ext;
            plan->pattern = scan_pattern_of(*ext);
            plan->types = ext->types;
            plan->names = ext->cols;
            own_origins(seq->oid, ext->cols.size());
            need_relation(seq->oid, 's', "sequence", seq->name, nullptr, nullptr);   // G7b2
        }
        else if (auto tab = st_.table(key)) {
            if (!tab->populated && check_populated) {   // G11: ExecCheckRelationsScannable's
                return Unexpected(unplaced(sql_error_detail_hint("55000", std::format("materialized view \"{}\" has not been populated", tab->name),
                                                                 "", "Use the REFRESH MATERIALIZED VIEW command.").error()));
            }
            if (locking_ && tab->matview()) {   // H-R7: CheckValidRowMarkRel's
                return Unexpected(unplaced(sql_error("42809", std::format("cannot lock rows in materialized view \"{}\"", tab->name)).error()));
            }
            if (locking_ && !st_.temporary(key)) locks_rows = true;   // CC4: the transaction's first write
            plan = std::make_shared<Plan>();
            plan->kind = PK::scan;
            plan->table = tab;
            for (const auto& c: tab->cols) {
                plan->types.push_back(c.type);
                plan->names.push_back(c.name);
            }
            plan->cols_used = std::make_shared<std::vector<uint8_t>>(tab->cols.size(), uint8_t(0));
            need_relation(tab->oid, 'r', tab->matview() ? "materialized view" : "table", tab->name, tab, plan->cols_used);   // G7b2
            own_origins(tab->oid, tab->cols.size());
            for (size_t i = 0; i < tab->cols.size(); i++) origins[origins.size() - tab->cols.size() + i].column = attnum_of(*tab, i);
            if (!tab->uniques.empty() && tab->uniques[0].primary) pk_cols = tab->uniques[0].cols;
            for (size_t i = 0; i < tab->cols.size(); i++) {
                if (tab->cols[i].not_null) not_null_cols.push_back(int(i));
            }
            // G16: its row security, a filter under the query's predicates (its
            // functions see no row the policies hide). The scan reads every
            // column (the policies' too); the filter keeps the columns the
            // query reads (G7b2's).
            if (tab->rls && !rls_off) {
                LOGOS_TRY(auto pred, rls_filter(*tab, locking_ ? "wr" : "r", ""));
                auto f = std::make_shared<Plan>();
                f->kind = PK::filter;
                f->types = plan->types;
                f->names = plan->names;
                f->cols_used = std::exchange(plan->cols_used, nullptr);
                f->pred = std::move(pred);
                f->in = std::move(plan);
                plan = std::move(f);
            }
            // H-R1: a table the statement's CTEs write, read by the
            // statement: the rows the plan reads before they run (a work
            // table; the plan reads every column).
            if (snap_keys_ && snap_keys_->contains(key)) {
                auto w = std::make_shared<Plan>();
                w->kind = PK::worktable;
                w->cte = -1000000 - int(snapshots.size());
                w->types = plan->types;
                w->names = plan->names;
                w->cols_used = std::exchange(plan->cols_used, nullptr);
                snapshots.emplace_back(w->cte, std::move(plan));
                plan = std::move(w);
            }
        }
        else {
            // Another session's temporary schema (docs/sql-temp-tables-design.md):
            // its relations are in that session's store, not seen here
            // (docs/session-store-design.md, SS-2), so whatever the name.
            if (st_.other_temp(t.schema)) {
                return sql_error("0A000", "cannot access temporary tables of other sessions");
            }
            return sql_error("42P01", std::format("relation \"{}\" does not exist", Storage::shown(t.schema, t.name)));
        }
    }

    if (t.ordinality) {
        // WITH ORDINALITY: the rows numbered from 1 in the function's order (a
        // window's row_number over its rows; its sort is stable).
        if (t.kind != TableRef::K::function) return sql_error_at("42601", "syntax error at or near \"WITH\"", t.pos);
        auto wp = std::make_shared<Plan>();
        wp->kind = PK::window;
        wp->in = plan;
        wp->types = plan->types;
        wp->names = plan->names;
        WinSpec w;
        w.fn = WinFn::row_number;
        w.type = SqlType{TypeId::int8};
        wp->types.push_back(w.type);
        wp->names.push_back("ordinality");
        wp->wins.push_back(std::move(w));
        if (!origins.empty()) origins.push_back(ColumnOrigin{});
        plan = wp;
    }

    for (const auto& r: s.rels) {
        if (!alias.empty() && r.alias == alias && r.schema == rel_schema) {
            return sql_error("42712", std::format("table name \"{}\" specified more than once", alias));
        }
    }

    {
        SeenRel x;
        x.ref = alias.empty() ? t.name : alias;
        x.aliased = !t.alias.empty();
        if (t.kind == TableRef::K::table) x.key = st_.resolve(t.schema, t.name);
        x.depth = depth_;
        seen_.push_back(std::move(x));
    }
    Rel rel;
    rel.alias = alias;
    rel.schema = rel_schema;
    rel.cols = plan->names;
    if (t.col_aliases.size() > rel.cols.size()) {
        return sql_error("42P10", std::format("table \"{}\" has {} columns available but {} columns specified", alias,
                                              rel.cols.size(), t.col_aliases.size()));
    }
    for (size_t i = 0; i < t.col_aliases.size(); i++) rel.cols[i] = t.col_aliases[i];
    rel.types = plan->types;
    rel.offset = s.width;
    rel.hidden.assign(rel.cols.size(), false);
    rel.used = plan->cols_used;
    rel.table_oid = table_oid;
    rel.ext_key = std::move(ext_key);
    rel.scalar = t.kind == TableRef::K::function && rel.cols.size() == 1 && rel.types[0].id != TypeId::record;
    if (origins.size() == rel.cols.size()) rel.origins = std::move(origins);
    rel.pk = std::move(pk_cols);
    rel.not_null = std::move(not_null_cols);
    s.width += int(rel.cols.size());
    const int ri = int(s.rels.size());
    for (size_t c = 0; c < rel.cols.size(); c++) s.star.emplace_back(ri, int(c));
    s.rels.push_back(std::move(rel));
    if (!lat_corr.empty()) {
        // The unit of a LATERAL subquery: joined per row of what it refers to.
        auto u = std::make_shared<Plan>();
        u->kind = PK::lateral;
        u->in2 = plan;
        u->exprs = std::move(lat_corr);
        u->types = plan->types;
        u->names = plan->names;
        u->join = JoinKind::inner;
        plan = u;
    }
    return plan;
}

namespace {

bool is_lateral_unit(const PlanP& p)
{
    return p && p->kind == PK::lateral && !p->in;
}

// A LATERAL unit joined to `in` (null: alone), its frame's values remapped to in's row.
PlanP lateral_join(const PlanP& unit, PlanP in, const std::vector<int>& map, ast::JoinKind join)
{
    if (!in) {
        in = std::make_shared<Plan>();
        in->kind = PK::one;
    }
    auto j = std::make_shared<Plan>();
    j->kind = PK::lateral;
    j->join = join;
    j->in = in;
    j->in2 = unit->in2;
    for (const auto& e: unit->exprs) j->exprs.push_back(remap(e, map));
    j->types = in->types;
    j->types.insert(j->types.end(), unit->types.begin(), unit->types.end());
    j->names = in->names;
    j->names.insert(j->names.end(), unit->names.begin(), unit->names.end());
    return j;
}

}

bool key_compatible(SqlType col, SqlType val)
{
    return col.id == val.id || (is_integer(col.id) && is_integer(val.id));
}

// A conjunct a GIN index reads for (G3): `col op x`, `col` an indexed column of the
// table (its slots `of_table`'s, `lo` its first), `x` over no slot; nothing else.
std::shared_ptr<const GinRead> gin_read(const BExpr& e, const std::vector<GinIndex>& gins, const std::function<bool(int)>& of_table, int lo)
{
    if (e.kind != BK::call && e.kind != BK::like) return nullptr;
    BExprP col, val;
    std::optional<GinStrategy> st;
    if (e.fn == Fn::json_fn && e.args.size() == 3 && e.args[0]->kind == BK::constant) {
        const auto f = JsonFn(e.args[0]->val.i);
        st = f == JsonFn::contains ? std::optional(GinStrategy::contains)
             : f == JsonFn::exists ? std::optional(GinStrategy::exists)
             : f == JsonFn::exists_any ? std::optional(GinStrategy::exists_any)
             : f == JsonFn::exists_all ? std::optional(GinStrategy::exists_all)
             : f == JsonFn::path_exists ? std::optional(GinStrategy::path_exists)
             : f == JsonFn::path_match ? std::optional(GinStrategy::path_match) : std::nullopt;
        col = e.args[1];
        val = e.args[2];
    }
    else if (e.fn == Fn::array_contains && e.args.size() == 2) {
        st = GinStrategy::contains;
        col = e.args[0];
        val = e.args[1];
    }
    else if ((e.fn == Fn::array_overlap || e.fn == Fn::eq) && e.args.size() == 2 && e.args[0]->type.id == TypeId::array) {
        st = e.fn == Fn::eq ? GinStrategy::equal : GinStrategy::overlap;
        col = e.args[0];
        val = e.args[1];
        if (col->kind != BK::column) std::swap(col, val);
    }
    else if (e.args.size() == 2 && (e.fn == Fn::trgm_similarity_op || e.fn == Fn::trgm_word_similarity_op
                                    || e.fn == Fn::trgm_word_similarity_commutator_op || e.fn == Fn::trgm_strict_word_similarity_op
                                    || e.fn == Fn::trgm_strict_word_similarity_commutator_op)) {
        // R2 (docs/sql-fts-extensions-design.md): pg_trgm's operators; `x <% col`
        // is `col %> x`, `%` either way round.
        const bool word = e.fn == Fn::trgm_word_similarity_op || e.fn == Fn::trgm_word_similarity_commutator_op;
        const bool strict = e.fn == Fn::trgm_strict_word_similarity_op || e.fn == Fn::trgm_strict_word_similarity_commutator_op;
        st = word ? GinStrategy::word_similarity : strict ? GinStrategy::strict_word_similarity : GinStrategy::similarity;
        const bool col_right = e.fn == Fn::trgm_word_similarity_op || e.fn == Fn::trgm_strict_word_similarity_op;
        col = e.args[col_right ? 1 : 0];
        val = e.args[col_right ? 0 : 1];
        if (e.fn == Fn::trgm_similarity_op && col->kind != BK::column) std::swap(col, val);
    }
    else if (e.fn == Fn::eq && e.args.size() == 2 && is_string(e.args[0]->type.id) && is_string(e.args[1]->type.id)) {
        st = GinStrategy::equal;   // R2: a text's = by gin_trgm_ops
        col = e.args[0];
        val = e.args[1];
        if (col->kind != BK::column) std::swap(col, val);
    }
    if (e.fn == Fn::ts_fn && e.args.size() == 3 && e.args[0]->kind == BK::constant) {
        // FTS4: tsvector @@ tsquery either way round (tsvector_ops); a tsquery's
        // col @> x, x <@ col (tsquery_ops' contains), col <@ x, x @> col (contained).
        const auto name = tsearch::signatures()[size_t(e.args[0]->val.i)].name;
        const bool first = e.args[1]->kind == BK::column;
        if (name == "ts_match_vq" || name == "ts_match_qv") {
            st = GinStrategy::ts_match;
            col = e.args[name == "ts_match_vq" ? 1 : 2];
            val = e.args[name == "ts_match_vq" ? 2 : 1];
        }
        else if (name == "tsq_mcontains" || name == "tsq_mcontained") {
            col = e.args[first ? 1 : 2];
            val = e.args[first ? 2 : 1];
            st = (name == "tsq_mcontains") == first ? GinStrategy::contains : GinStrategy::contained;
        }
    }
    if ((e.fn == Fn::regex || e.fn == Fn::regex_i) && e.kind == BK::call && e.args.size() == 2) {
        // R2b: col ~ x, col ~* x (gin_trgm_ops).
        st = e.fn == Fn::regex ? GinStrategy::regex : GinStrategy::iregex;
        col = e.args[0];
        val = e.args[1];
    }
    if (e.kind == BK::like && !e.negated && e.args.size() == 2) {
        // R2: LIKE, ILIKE (no ESCAPE: the pattern's escape is the backslash).
        st = e.flag ? GinStrategy::ilike : GinStrategy::like;
        col = e.args[0];
        val = e.args[1];
    }
    // R2: a varchar column as text (binary-coercible, PostgreSQL's): the column.
    if (st && col && col->kind == BK::cast && col->args.size() == 1 && col->args[0]->kind == BK::column
        && is_string(col->type.id) && col->type.id != TypeId::bpchar && col->args[0]->type.id == TypeId::varchar) {
        col = col->args[0];
    }
    if (!st || !col) return nullptr;
    std::vector<int> vs;
    slots_of(*val, vs);
    if (!vs.empty()) return nullptr;
    // FTS4: an expression of the table's columns an index's expression
    // (to_tsvector('english', body)): its key with the table's slots as the
    // index's (bound over the table alone).
    std::string expr_key;
    if (col->kind != BK::column) {
        std::vector<int> cs;
        slots_of(*col, cs);
        if (cs.empty() || !std::ranges::all_of(cs, of_table)) return nullptr;
        if (std::ranges::none_of(gins, [](const GinIndex& g) { return g.ix != nullptr; })) return nullptr;
        std::vector<int> map(size_t(*std::ranges::max_element(cs)) + 1, -1);
        for (int c: cs) map[size_t(c)] = c - lo;
        expr_key = remap(col, map)->key;
    }
    else if (!of_table(col->index)) {
        return nullptr;
    }
    const int local = col->kind == BK::column ? col->index - lo : -1;
    for (const auto& g: gins) {
        if (!gin_supports(GinOpclass(g.opclass), *st)) continue;
        if (local >= 0 ? g.col != local : (!g.ix || g.expr_key != expr_key)) continue;
        auto r = std::make_shared<GinRead>();
        r->ctr = g.ctr;
        r->opclass = g.opclass;
        r->strategy = uint8_t(*st);
        r->col = uint32_t(local);
        r->query = val;
        r->index = g.name;
        return r;
    }
    return nullptr;
}

IndexRead choose_index(Storage& st, const Table& t, const std::vector<std::pair<uint32_t, BExprP>>& eqs, size_t need_from,
                       const std::vector<ColumnBound>& ranges)
{
    const int64_t rows = std::max<int64_t>(1, t.size_hint - 1);
    IndexRead best;
    for (const auto& [ctr, cols]: st.indexes_of(t)) {
        IndexRead ch;
        ch.ctr = ctr;
        bool needed = need_from >= eqs.size();
        for (int c: cols) {
            size_t at = eqs.size();
            for (size_t i = 0; i < eqs.size(); i++) {
                if (eqs[i].first == uint32_t(c)) {
                    at = i;
                    break;
                }
            }
            if (at == eqs.size()) break;
            needed = needed || at >= need_from;
            ch.cols.push_back(uint32_t(c));
            ch.vals.push_back(eqs[at].second);
        }
        if (!needed) continue;
        bool unique = false;
        for (const auto& k: t.uniques) unique = unique || (k.ctr == ctr && k.cols.size() == ch.cols.size());
        ch.est = unique ? 1 : ch.cols.empty() ? rows : std::max<int64_t>(1, rows / int64_t(10 * ch.cols.size()));
        // The next column's values (IN), else its range (not with a unique
        // key bound whole).
        if (!unique && ch.cols.size() < cols.size()) {
            const uint32_t next = uint32_t(cols[ch.cols.size()]);
            for (const auto& b: ranges) {
                if (b.col != next || b.items.empty()) continue;
                ch.in_items = b.items;
                ch.cols.push_back(next);
                bool unique_in = false;
                for (const auto& k: t.uniques) unique_in = unique_in || (k.ctr == ctr && k.cols.size() == ch.cols.size());
                const int64_t one = unique_in ? 1 : std::max<int64_t>(1, rows / int64_t(10 * ch.cols.size()));
                ch.est = std::min(rows, one * int64_t(b.items.size()));
                break;
            }
        }
        if (!unique && ch.in_items.empty() && ch.cols.size() < cols.size()) {
            const uint32_t next = uint32_t(cols[ch.cols.size()]);
            for (const auto& b: ranges) {
                if (b.col != next || !b.items.empty()) continue;
                if ((b.op == Fn::gt || b.op == Fn::ge) && !ch.lo) {
                    ch.lo = b.val;
                    ch.lo_strict = b.op == Fn::gt;
                }
                if ((b.op == Fn::lt || b.op == Fn::le) && !ch.hi) {
                    ch.hi = b.val;
                    ch.hi_strict = b.op == Fn::lt;
                }
            }
            if (ch.lo || ch.hi) {
                ch.cols.push_back(next);
                ch.est = std::max<int64_t>(1, ch.est / (ch.lo && ch.hi ? 10 : 3));
            }
        }
        if (ch.cols.empty()) continue;
        if (!best.ctr || ch.est < best.est) best = std::move(ch);
    }
    return best;
}

std::vector<ColumnBound> column_ranges(const BExprP& pred, const std::function<bool (const std::vector<int>&)>& values_ok)
{
    auto taken = [&](const std::vector<int>& vs) { return values_ok ? values_ok(vs) : vs.empty(); };
    std::vector<ColumnBound> r;
    std::vector<BExprP> cs;
    std::function<void (const BExprP&)> walk = [&](const BExprP& e) {
        if (e->kind == BK::call && e->fn == Fn::and_) {
            walk(e->args[0]);
            walk(e->args[1]);
        }
        else {
            cs.push_back(e);
        }
    };
    walk(pred);
    for (const auto& c: cs) {
        if (c->kind == BK::in_list && !c->negated && c->args[0]->kind == BK::column && !collate_nondeterministic(c->coll)) {
            const BExprP& col = c->args[0];
            ColumnBound b{uint32_t(col->index), Fn::eq, nullptr, {}};
            bool ok = true;
            for (size_t i = 1; i < c->args.size() && ok; i++) {
                std::vector<int> vs;
                slots_of(*c->args[i], vs);
                ok = taken(vs) && key_compatible(col->type, c->args[i]->type);
                b.items.push_back(c->args[i]);
            }
            if (ok && !b.items.empty()) r.push_back(std::move(b));
            continue;
        }
        if (c->kind != BK::call || !(c->fn == Fn::lt || c->fn == Fn::le || c->fn == Fn::gt || c->fn == Fn::ge)) continue;
        // G15 (C2): a key's order is its bytes'; another collation's order is a filter's.
        if (c->coll != 0 && (c->coll == CollIndeterminate || !collation_desc(c->coll).bytes_order())) continue;
        for (int side = 0; side < 2; side++) {
            const BExprP& col = c->args[size_t(side)];
            const BExprP& val = c->args[size_t(1 - side)];
            if (col->kind != BK::column) continue;
            std::vector<int> vs;
            slots_of(*val, vs);
            if (!taken(vs) || !key_compatible(col->type, val->type)) continue;
            Fn op = c->fn;
            if (side == 1) {   // value op column: the column's op flipped
                op = op == Fn::lt ? Fn::gt : op == Fn::le ? Fn::ge : op == Fn::gt ? Fn::lt : Fn::le;
            }
            r.push_back(ColumnBound{uint32_t(col->index), op, val});
        }
    }
    return r;
}

std::vector<std::pair<uint32_t, BExprP>> column_equalities(const BExprP& pred)
{
    std::vector<std::pair<uint32_t, BExprP>> r;
    std::vector<BExprP> cs;
    std::function<void (const BExprP&)> walk = [&](const BExprP& e) {
        if (e->kind == BK::call && e->fn == Fn::and_) {
            walk(e->args[0]);
            walk(e->args[1]);
        }
        else {
            cs.push_back(e);
        }
    };
    walk(pred);
    for (const auto& c: cs) {
        // G15b: a nondeterministic collation's equality is not the keys' (bytes').
        if (c->kind != BK::call || c->fn != Fn::eq || collate_nondeterministic(c->coll)) continue;
        for (int side = 0; side < 2; side++) {
            const BExprP& col = c->args[size_t(side)];
            const BExprP& val = c->args[size_t(1 - side)];
            if (col->kind != BK::column) continue;
            std::vector<int> vs;
            slots_of(*val, vs);
            if (!vs.empty() || !key_compatible(col->type, val->type)) continue;
            r.emplace_back(uint32_t(col->index), val);
        }
    }
    return r;
}

namespace {

void conjuncts_of(const BExprP& e, std::vector<BExprP>& out)
{
    if (e->kind == BK::call && e->fn == Fn::and_) {
        conjuncts_of(e->args[0], out);
        conjuncts_of(e->args[1], out);
    }
    else {
        out.push_back(e);
    }
}

PlanP filter(PlanP in, BExprP pred)
{
    auto p = std::make_shared<Plan>();
    p->kind = PK::filter;
    p->in = in;
    p->pred = std::move(pred);
    p->types = in->types;
    p->names = in->names;
    return p;
}

BExprP and_all(const std::vector<BExprP>& cs)
{
    BExprP r;
    for (const auto& c: cs) {
        r = r ? call(Fn::and_, SqlType{TypeId::boolean}, {r, c}) : c;
    }
    return r;
}

}

// A FROM item: units and conjuncts for the inner joins (flatten), one plan for
// an outer join.
Expected<PlanP> Binder::from_item(const TableRef& t, Scope& s, std::vector<BExprP>& conjuncts, bool flatten,
                                  std::vector<Unit>* units)
{
    if (t.kind != TableRef::K::join) {
        const int lo = s.width;
        LOGOS_TRY(auto p, relation(t, s));
        if (t.only && t.kind == TableRef::K::table) {
            // P1b: ONLY a partitioned table (or partition): its own rows, none.
            const auto key = st_.resolve(t.schema, t.name);
            auto rt = key.empty() ? nullptr : st_.table(key);
            if (rt && rt->part_spec) {
                p = filter(p, constant(Value::of_bool(false), SqlType{TypeId::boolean}));
            }
        }
        if (flatten) units->push_back(Unit{p, lo, s.width});
        return p;
    }

    const bool inner = t.join == JoinKind::inner || t.join == JoinKind::cross;
    const int lo = s.width;
    const size_t rel_lo = s.rels.size();
    // Inside an outer join nothing is flattened: these stay empty.
    std::vector<BExprP> own;
    std::vector<Unit> sub_units;
    const bool flat = flatten && inner;
    LOGOS_TRY(auto left, from_item(*t.left, s, flat ? conjuncts : own, flat, flat ? units : &sub_units));
    const int mid = s.width;
    const size_t rel_mid = s.rels.size();
    LOGOS_TRY(auto right, from_item(*t.right, s, flat ? conjuncts : own, flat, flat ? units : &sub_units));
    // The sides an outer join null-extends.
    if (t.join == JoinKind::left || t.join == JoinKind::full) {
        for (size_t r = rel_mid; r < s.rels.size(); r++) s.rels[r].nullable = true;
    }
    if (t.join == JoinKind::right || t.join == JoinKind::full) {
        for (size_t r = rel_lo; r < rel_mid; r++) s.rels[r].nullable = true;
    }

    // USING and NATURAL: equalities of the named columns; the right's copy hidden.
    std::vector<std::string> using_cols = t.using_cols;
    if (t.natural) {
        for (size_t r = rel_lo; r < rel_mid; r++) {
            for (const auto& c: s.rels[r].cols) {
                for (size_t r2 = rel_mid; r2 < s.rels.size(); r2++) {
                    if (std::find(s.rels[r2].cols.begin(), s.rels[r2].cols.end(), c) != s.rels[r2].cols.end()
                        && std::find(using_cols.begin(), using_cols.end(), c) == using_cols.end()) {
                        using_cols.push_back(c);
                    }
                }
            }
        }
    }
    BExprP cond;
    std::vector<std::pair<int, int>> using_first;
    // A USING column is the left's copy (an inner or a left join), the right's
    // (a right join) or COALESCE of both (a full join: new slots after the
    // sides', made by a projection over the join).
    std::vector<std::pair<BExprP, BExprP>> merged;
    for (const auto& name: using_cols) {
        auto find_in = [&](size_t from, size_t to) -> std::pair<int, int> {
            for (size_t r = from; r < to; r++) {
                for (size_t c = 0; c < s.rels[r].cols.size(); c++) {
                    if (s.rels[r].cols[c] == name && !s.rels[r].hidden[c]) return {int(r), int(c)};
                }
            }
            return {-1, -1};
        };
        auto [lr, lc] = find_in(rel_lo, rel_mid);
        auto [rr, rc] = find_in(rel_mid, s.rels.size());
        if (lr < 0 || rr < 0) {
            return sql_error("42703", std::format("column \"{}\" specified in USING clause does not exist in {} table", name,
                                                  lr < 0 ? "left" : "right"));
        }
        s.rels[size_t(lr)].mark(size_t(lc));
        s.rels[size_t(rr)].mark(size_t(rc));
        auto a = colref(s.rels[size_t(lr)].offset + lc, s.rels[size_t(lr)].types[size_t(lc)]);
        auto b = colref(s.rels[size_t(rr)].offset + rc, s.rels[size_t(rr)].types[size_t(rc)]);
        LOGOS_TRY(auto eq, binop("=", a, b));
        cond = cond ? call(Fn::and_, SqlType{TypeId::boolean}, {cond, eq}) : eq;
        if (t.join == JoinKind::full) {
            s.rels[size_t(lr)].hidden[size_t(lc)] = true;
            s.rels[size_t(rr)].hidden[size_t(rc)] = true;
            merged.emplace_back(a, b);
        }
        else if (t.join == JoinKind::right) {
            s.rels[size_t(lr)].hidden[size_t(lc)] = true;
            using_first.emplace_back(rr, rc);
        }
        else {
            s.rels[size_t(rr)].hidden[size_t(rc)] = true;
            using_first.emplace_back(lr, lc);
        }
    }
    std::vector<BExprP> merged_exprs;
    if (!merged.empty()) {
        Rel m;
        m.offset = s.width;
        for (size_t i = 0; i < merged.size(); i++) {
            LOGOS_TRY(auto both, unify({merged[i].first, merged[i].second}, "JOIN/USING"));
            const SqlType type = both[0]->type;
            auto c = call(Fn::coalesce, type, std::move(both));
            m.cols.push_back(using_cols[i]);
            m.types.push_back(c->type);
            m.hidden.push_back(false);
            merged_exprs.push_back(std::move(c));
            using_first.emplace_back(int(s.rels.size()), int(i));
        }
        s.width += int(merged.size());
        s.rels.push_back(std::move(m));
    }
    if (!using_first.empty()) {
        // '*': the USING columns first, then the others of both sides.
        std::vector<std::pair<int, int>> star;
        for (auto x: using_first) star.push_back(x);
        for (auto x: s.star) {
            if (x.first < int(rel_lo)) continue;
            if (std::find(using_first.begin(), using_first.end(), x) != using_first.end()) continue;
            if (s.rels[size_t(x.first)].hidden[size_t(x.second)]) continue;
            star.push_back(x);
        }
        std::vector<std::pair<int, int>> head;
        for (auto x: s.star) {
            if (x.first < int(rel_lo)) head.push_back(x);
        }
        head.insert(head.end(), star.begin(), star.end());
        s.star = std::move(head);
    }
    if (t.on) {
        auto saved = s.no_aggs;
        s.no_aggs = "JOIN conditions";
        auto aggs = s.aggs;
        s.aggs = nullptr;
        auto on = expr(*t.on, s);
        s.aggs = aggs;
        s.no_aggs = saved;
        LOGOS_TRY(auto c, std::move(on));
        LOGOS_TRY(c, boolean(c, "JOIN/ON"));
        // The ON sees its join's sides only: a FROM item before them (`a, b
        // left join c on ... a.x`) is PostgreSQL's 42P01 (Q-R14: its slot
        // shifted below the join's, a crash or wrong rows).
        std::vector<int> sl;
        slots_of(*c, sl);
        for (int x: sl) {
            if (x >= lo) continue;
            std::string name;
            for (const auto& r: s.rels) {
                if (x >= r.offset && x < r.offset + int(r.cols.size())) name = r.alias;
            }
            return sql_error("42P01", std::format("invalid reference to FROM-clause entry for table \"{}\"", name));
        }
        cond = cond ? call(Fn::and_, SqlType{TypeId::boolean}, {cond, c}) : c;
    }

    if (flat) {
        if (cond) conjuncts_of(cond, conjuncts);
        return PlanP{};
    }

    // An outer join, or a join inside one: one plan of slots lo..width, its
    // sides' plans joined here (their conjuncts are this join's ON).
    PlanP lp = left, rp = right;
    auto deps_in = [&](const PlanP& u, int from, int to) {
        for (const auto& e: u->exprs) {
            std::vector<int> sl;
            slots_of(*e, sl);
            for (int x: sl) {
                if (x < from || x >= to) return false;
            }
        }
        return true;
    };
    std::vector<int> shift(size_t(s.width), 0);
    for (int i = 0; i < s.width; i++) shift[size_t(i)] = i - lo;
    if (is_lateral_unit(lp)) {
        if (!deps_in(lp, 0, 0)) {
            return sql_error("0A000", "a LATERAL subquery refers to a FROM item outside its join");
        }
        lp = lateral_join(lp, nullptr, shift, JoinKind::inner);
    }
    if (is_lateral_unit(rp)) {
        if (t.join == JoinKind::right || t.join == JoinKind::full) {
            return sql_error("42601", "The combining JOIN type must be INNER or LEFT for a LATERAL reference.");
        }
        if (!deps_in(rp, lo, mid)) {
            return sql_error("0A000", "a LATERAL subquery refers to a FROM item outside its join");
        }
        auto p = lateral_join(rp, lp, shift, t.join == JoinKind::left ? JoinKind::left : JoinKind::inner);
        if (cond) p->pred = remap(cond, shift);
        if (flatten) units->push_back(Unit{p, lo, s.width});
        return PlanP(p);
    }
    auto p = std::make_shared<Plan>();
    p->kind = PK::join;
    p->join = t.join;
    p->in = lp;
    p->in2 = rp;
    p->types = lp->types;
    p->types.insert(p->types.end(), rp->types.begin(), rp->types.end());
    p->names = lp->names;
    p->names.insert(p->names.end(), rp->names.begin(), rp->names.end());
    // Hash keys: the equalities between the sides.
    std::vector<BExprP> cs, rest;
    if (cond) conjuncts_of(cond, cs);
    const int lw = int(lp->types.size());
    for (auto& c: cs) {
        bool key = false;
        if (c->kind == BK::call && c->fn == Fn::eq && !collate_nondeterministic(c->coll)) {
            std::vector<int> sa, sb;
            slots_of(*c->args[0], sa);
            slots_of(*c->args[1], sb);
            auto side = [&](const std::vector<int>& v) {
                int r = 0;
                for (int x: v) r |= (x - lo) < lw ? 1 : 2;
                return r;
            };
            const int a = side(sa), b = side(sb);
            if ((a == 1 && b == 2) || (a == 2 && b == 1)) {
                std::vector<int> lmap(size_t(s.width), 0), rmap(size_t(s.width), 0);
                for (int i = 0; i < s.width; i++) {
                    lmap[size_t(i)] = i - lo;
                    rmap[size_t(i)] = i - lo - lw;
                }
                auto le = a == 1 ? c->args[0] : c->args[1];
                auto re = a == 1 ? c->args[1] : c->args[0];
                p->exprs.push_back(remap(le, lmap));
                p->exprs2.push_back(remap(re, rmap));
                key = true;
            }
        }
        if (!key) rest.push_back(c);
    }
    if (!rest.empty()) {
        std::vector<int> map(size_t(s.width), 0);
        for (int i = 0; i < s.width; i++) map[size_t(i)] = i - lo;
        p->pred = remap(and_all(rest), map);
    }
    if (p->join == JoinKind::cross) p->join = JoinKind::inner;
    if (!merged_exprs.empty()) {
        // The full join's USING columns after its sides' (slots lo + lw + rw ...).
        std::vector<int> map(size_t(s.width), 0);
        for (int i = 0; i < s.width; i++) map[size_t(i)] = i - lo;
        auto pr = std::make_shared<Plan>();
        pr->kind = PK::project;
        pr->in = p;
        for (size_t i = 0; i < p->types.size(); i++) {
            pr->exprs.push_back(colref(int(i), p->types[i]));
            pr->names.push_back(i < p->names.size() ? p->names[i] : std::string());
        }
        for (size_t i = 0; i < merged_exprs.size(); i++) {
            pr->exprs.push_back(remap(merged_exprs[i], map));
            pr->names.push_back(using_cols[i]);
        }
        for (const auto& e: pr->exprs) pr->types.push_back(e->type);
        if (flatten) units->push_back(Unit{pr, lo, s.width});
        return PlanP(pr);
    }

    // A LEFT join of a table by an index (C5): per left row, its key's
    // equalities, IN list or range to values of the left row. When there is no
    // hash key (a nested loop otherwise), or the left side is a table few
    // beside the right.
    if (p->join == JoinKind::left && rp->kind == PK::scan && rp->table && !rp->index && !rp->part) {
        auto of_left = [&](const std::vector<int>& vs) {
            bool ok = !vs.empty();
            for (int x: vs) ok = ok && x >= lo && x < mid;
            return ok;
        };
        std::vector<int> lmap(size_t(s.width), 0);
        for (int i = 0; i < s.width; i++) lmap[size_t(i)] = i - lo;
        std::vector<std::pair<uint32_t, BExprP>> eqs;
        std::vector<ColumnBound> ranges;
        for (auto& c: cs) {
            if (c->kind == BK::call && c->fn == Fn::eq && !collate_nondeterministic(c->coll)) {
                for (int side = 0; side < 2; side++) {
                    const BExprP& col = c->args[size_t(side)];
                    const BExprP& val = c->args[size_t(1 - side)];
                    if (col->kind != BK::column || col->index < mid || col->index >= s.width) continue;
                    std::vector<int> vs;
                    slots_of(*val, vs);
                    if (!of_left(vs) || !key_compatible(col->type, val->type)) continue;
                    eqs.emplace_back(uint32_t(col->index - mid), remap(val, lmap));
                }
            }
            for (auto& b: column_ranges(c, of_left)) {
                if (int(b.col) < mid || int(b.col) >= s.width) continue;
                b.col -= uint32_t(mid);
                if (b.val) b.val = remap(b.val, lmap);
                for (auto& it: b.items) it = remap(it, lmap);
                ranges.push_back(std::move(b));
            }
        }
        const int64_t right_rows = table_rows(st_, *rp->table);
        const int64_t left_rows = lp->kind == PK::scan && lp->table && !lp->index && !lp->part ? table_rows(st_, *lp->table) : 1000;
        // E2: a partitioned table's leaves by the left row's values.
        std::shared_ptr<const PartRead> pr;
        if (rp->table->part_spec && !(eqs.empty() && ranges.empty())) {
            pr = choose_part_read(st_, *rp->table, eqs, 0, ranges);
            if (pr && (!pr->joined || (!p->exprs.empty() && left_rows * 8 > right_rows))) pr = nullptr;
        }
        auto ch = rp->table->part_spec ? IndexRead{} : choose_index(st_, *rp->table, eqs, 0, ranges);
        if (pr) {
            auto sp = std::make_shared<Plan>(*rp);
            sp->part = std::move(pr);
            auto j = std::make_shared<Plan>();
            j->kind = PK::bind_join;
            j->join = JoinKind::left;
            j->in = lp;
            j->in2 = sp;
            j->types = p->types;
            j->names = p->names;
            if (cond) j->pred = remap(cond, lmap);
            p = j;
        }
        else if (ch.ctr && (p->exprs.empty() || left_rows * 8 <= right_rows)) {
            auto sp = std::make_shared<Plan>(*rp);
            sp->index = ch.ctr;
            sp->bind_cols = std::move(ch.cols);
            sp->exprs = std::move(ch.vals);
            sp->lo = ch.lo;
            sp->hi = ch.hi;
            sp->lo_strict = ch.lo_strict;
            sp->hi_strict = ch.hi_strict;
            sp->in_items = std::move(ch.in_items);
            auto j = std::make_shared<Plan>();
            j->kind = PK::bind_join;
            j->join = JoinKind::left;
            j->in = lp;
            j->in2 = sp;
            j->types = p->types;
            j->names = p->names;
            if (cond) j->pred = remap(cond, lmap);   // the whole ON, checked again after the read
            p = j;
        }
    }
    if (flatten) units->push_back(Unit{p, lo, s.width});
    return p;
}

Expected<PlanP> Binder::from_clause(const Query& q, Scope& s)
{
    std::vector<Unit> units;
    std::vector<BExprP> conjuncts;
    for (const auto& t: q.from) {
        LOGOS_TRY(auto p, from_item(*t, s, conjuncts, true, &units));
        (void)p;
    }
    if (q.where) {
        auto saved = s.aggs;
        s.aggs = nullptr;
        s.no_aggs = "WHERE";
        auto w = expr(*q.where, s);
        s.aggs = saved;
        LOGOS_TRY(auto c, std::move(w));
        LOGOS_TRY(c, boolean(c, "WHERE", leftmost_pos(*q.where)));
        conjuncts_of(c, conjuncts);
    }

    if (units.empty()) {
        auto p = std::make_shared<Plan>();
        p->kind = PK::one;
        if (!conjuncts.empty()) {
            return filter(p, and_all(conjuncts));
        }
        return p;
    }

    // Each conjunct's units.
    struct Conj {
        BExprP e;
        UnitSet units{};
        bool used{};
    };
    std::vector<Conj> cs;
    auto unit_of = [&](int slot) {
        for (size_t u = 0; u < units.size(); u++) {
            if (slot >= units[u].lo && slot < units[u].hi) return int(u);
        }
        return 0;
    };
    for (auto& c: conjuncts) {
        std::vector<int> sl;
        slots_of(*c, sl);
        UnitSet m;
        for (int x: sl) m |= UnitSet::bit(size_t(unit_of(x)));
        cs.push_back(Conj{c, m});
    }

    // Greedy: the first unit, then a unit with an equality to what is joined.
    std::vector<int> map(size_t(s.width), -1);   // canonical slot -> slot of the joined row
    UnitSet joined;
    int width = 0;
    PlanP plan;
    auto place = [&](size_t u) {
        for (int i = units[u].lo; i < units[u].hi; i++) map[size_t(i)] = width + (i - units[u].lo);
        width += units[u].hi - units[u].lo;
        joined |= UnitSet::bit(u);
    };
    auto is_equi = [&](const Conj& c, size_t u) {
        if (c.e->kind != BK::call || c.e->fn != Fn::eq || collate_nondeterministic(c.e->coll)) return false;
        std::vector<int> sa, sb;
        slots_of(*c.e->args[0], sa);
        slots_of(*c.e->args[1], sb);
        if (sa.empty() || sb.empty()) return false;
        UnitSet ma, mb;
        for (int x: sa) ma |= UnitSet::bit(size_t(unit_of(x)));
        for (int x: sb) mb |= UnitSet::bit(size_t(unit_of(x)));
        const UnitSet um = UnitSet::bit(u);
        if (is_lateral_unit(units[u].plan)) return false;
        return (ma == um && (mb & ~joined) == 0) || (mb == um && (ma & ~joined) == 0);
    };
    auto apply_ready = [&]() {
        std::vector<BExprP> ready;
        for (auto& c: cs) {
            if (!c.used && (c.units & ~joined) == 0) {
                c.used = true;
                ready.push_back(remap(c.e, map));
            }
        }
        if (!ready.empty()) plan = filter(plan, and_all(ready));
    };

    // External relations (R3): an equality of a column to what does not depend
    // on the FROM's row binds it; to what is joined before, a bind join may.
    auto is_ext = [&](size_t u) { return units[u].plan->kind == PK::external; };
    // The (column, value) equalities of unit u's columns, the values over no
    // slots or (`over_joined`) over the joined units' slots only.
    auto ext_eqs = [&](size_t u, bool over_joined) {
        std::vector<std::pair<uint32_t, BExprP>> r;
        for (auto& c: cs) {
            if (c.e->kind != BK::call || c.e->fn != Fn::eq || collate_nondeterministic(c.e->coll)) continue;
            for (int side = 0; side < 2; side++) {
                const BExprP& col = c.e->args[size_t(side)];
                const BExprP& val = c.e->args[size_t(1 - side)];
                if (col->kind != BK::column || unit_of(col->index) != int(u)) continue;
                std::vector<int> vs;
                slots_of(*val, vs);
                bool ok = over_joined ? !vs.empty() : vs.empty();
                for (int x: vs) ok = ok && joined.test(size_t(unit_of(x)));
                if (!ok) continue;
                const uint32_t ci = uint32_t(col->index - units[u].lo);
                if (col->type.id != units[u].plan->ext->types[ci].id) continue;
                r.emplace_back(ci, over_joined ? remap(val, map) : val);
            }
        }
        return r;
    };
    // The cheapest pattern whose columns the equalities give (all of `need` used
    // when not empty); -1 when none.
    auto best_pattern = [&](size_t u, const std::vector<std::pair<uint32_t, BExprP>>& eqs, uint64_t need) {
        const auto ps = units[u].plan->ext->rel->patterns();
        uint64_t have = 0;
        for (auto& [c, e]: eqs) have |= uint64_t(1) << c;
        int32_t best = -1;
        for (size_t i = 0; i < ps.size(); i++) {
            const uint64_t eq = ps[i].eq.bits();
            if ((eq & ~have) || (need && !(eq & need))) continue;
            if (best < 0 || ps[i].cost < ps[size_t(best)].cost) best = int32_t(i);
        }
        return best;
    };
    auto bind = [&](Plan& p, int32_t pattern, const std::vector<std::pair<uint32_t, BExprP>>& eqs) {
        p.pattern = pattern;
        p.bind_cols.clear();
        p.exprs.clear();
        for (auto c: p.ext->rel->patterns()[size_t(pattern)].eq.indices()) {
            for (auto& [ec, e]: eqs) {
                if (ec == c) {
                    p.bind_cols.push_back(uint32_t(c));
                    p.exprs.push_back(e);
                    break;
                }
            }
        }
    };
    std::vector<std::vector<std::pair<uint32_t, BExprP>>> fixed(units.size());
    std::vector<double> standalone(units.size(), 0);   // its pattern's cost; -1 none
    for (size_t u = 0; u < units.size(); u++) {
        if (!is_ext(u)) continue;
        auto p = std::make_shared<Plan>(*units[u].plan);
        fixed[u] = ext_eqs(u, false);
        const int32_t pat = best_pattern(u, fixed[u], 0);
        if (pat >= 0) {
            bind(*p, pat, fixed[u]);
            standalone[u] = p->ext->rel->patterns()[size_t(pat)].cost;
        }
        else {
            p->pattern = -1;
            standalone[u] = -1;
        }
        units[u].plan = p;
    }
    // Tables (C5): an equality of an index's leading columns to what does not
    // depend on the FROM's row reads the table by the index; to what is joined
    // before, an index nested loop may read it per row. The equalities stay
    // conjuncts (checked again after the read).
    auto is_tab = [&](size_t u) { return units[u].plan->kind == PK::scan && units[u].plan->table; };
    auto tab_size = [&](size_t u) { return table_rows(st_, *units[u].plan->table); };
    auto tab_eqs = [&](size_t u, bool over_joined) {
        std::vector<std::pair<uint32_t, BExprP>> r;
        for (auto& c: cs) {
            if (c.e->kind != BK::call || c.e->fn != Fn::eq || collate_nondeterministic(c.e->coll)) continue;
            for (int side = 0; side < 2; side++) {
                const BExprP& col = c.e->args[size_t(side)];
                const BExprP& val = c.e->args[size_t(1 - side)];
                if (col->kind != BK::column || unit_of(col->index) != int(u)) continue;
                std::vector<int> vs;
                slots_of(*val, vs);
                bool ok = over_joined ? !vs.empty() : vs.empty();
                for (int x: vs) ok = ok && joined.test(size_t(unit_of(x)));
                if (!ok || !key_compatible(col->type, val->type)) continue;
                r.emplace_back(uint32_t(col->index - units[u].lo), over_joined ? remap(val, map) : val);
            }
        }
        return r;
    };
    using IndexChoice = IndexRead;
    auto by_index = [&](size_t u, IndexChoice ch) {
        auto p = std::make_shared<Plan>(*units[u].plan);
        p->gin = nullptr;
        p->index = ch.ctr;
        p->bind_cols = std::move(ch.cols);
        p->exprs = std::move(ch.vals);
        p->lo = ch.lo;
        p->hi = ch.hi;
        p->lo_strict = ch.lo_strict;
        p->hi_strict = ch.hi_strict;
        p->in_items = std::move(ch.in_items);
        return p;
    };
    // The ranges `column op value` of unit u's columns, the values over no slots.
    auto tab_ranges = [&](size_t u) {
        std::vector<ColumnBound> r;
        for (auto& c: cs) {
            if (c.units != UnitSet::bit(u)) continue;
            for (auto& b: column_ranges(c.e)) {
                if (unit_of(int(b.col)) != int(u)) continue;
                b.col -= uint32_t(units[u].lo);
                r.push_back(std::move(b));
            }
        }
        return r;
    };
    std::vector<int64_t> est(units.size(), 1000);   // a unit's rows, estimated
    for (size_t u = 0; u < units.size(); u++) {
        if (!is_tab(u)) continue;
        est[u] = tab_size(u);
        auto eqs = tab_eqs(u, false);
        if (units[u].plan->table->part_spec) {
            // E2: a partitioned table's leaves pruned, each by its index.
            if (auto pr = choose_part_read(st_, *units[u].plan->table, eqs, eqs.size(), tab_ranges(u))) {
                auto p = std::make_shared<Plan>(*units[u].plan);
                p->part = pr;
                est[u] = std::min(est[u], pr->est);
                units[u].plan = p;
            }
            continue;
        }
        auto ch = choose_index(st_, *units[u].plan->table, eqs, eqs.size(), tab_ranges(u));
        if (ch.ctr) {
            est[u] = ch.est;
            units[u].plan = by_index(u, std::move(ch));
            continue;
        }
        // Else a GIN index's conjunct (G3).
        const auto gins = st_.gin_indexes_of(*units[u].plan->table);
        if (gins.empty()) continue;
        for (auto& c: cs) {
            if (c.units != UnitSet::bit(u)) continue;
            auto g = gin_read(*c.e, gins, [&](int slot) { return unit_of(slot) == int(u); }, units[u].lo);
            if (!g) continue;
            auto p = std::make_shared<Plan>(*units[u].plan);
            p->index = g->ctr;
            p->gin = std::move(g);
            est[u] = std::max<int64_t>(1, tab_size(u) / 10);
            units[u].plan = p;
            break;
        }
    }

    // LATERAL units: placed after the units they refer to, never by a hash join.
    std::vector<UnitSet> deps(units.size());
    for (size_t u = 0; u < units.size(); u++) {
        if (!is_lateral_unit(units[u].plan)) continue;
        for (const auto& e: units[u].plan->exprs) {
            std::vector<int> sl;
            slots_of(*e, sl);
            for (int x: sl) deps[u] |= UnitSet::bit(size_t(unit_of(x)));
        }
    }
    auto placeable = [&](size_t u) {
        return (!is_ext(u) || standalone[u] >= 0) && (deps[u] & ~joined) == 0;
    };

    // First a unit of ours (an external one may then be bound by it), else the
    // cheapest external one that reads alone.
    size_t first = units.size();
    for (size_t u = 0; u < units.size() && first == units.size(); u++) {
        if (!is_ext(u) && placeable(u)) first = u;
    }
    for (size_t u = 0; u < units.size() && first == units.size(); u++) {
        if (placeable(u)) first = u;
    }
    for (size_t u = 0; u < units.size(); u++) {
        if (first < units.size() && is_ext(first) && placeable(u) && standalone[u] < standalone[first]) first = u;
    }
    // A table read by an index before a table scanned.
    if (first < units.size() && is_tab(first)) {
        for (size_t u = 0; u < units.size(); u++) {
            if (is_tab(u) && placeable(u) && (units[u].plan->index || units[u].plan->part) && est[u] < est[first]) first = u;
        }
    }
    if (first == units.size()) first = 0;
    int64_t left_est = est[first];
    place(first);
    plan = is_lateral_unit(units[first].plan) ? lateral_join(units[first].plan, nullptr, map, JoinKind::inner)
                                              : units[first].plan;
    apply_ready();
    for (size_t step = 1; step < units.size(); step++) {
        // A bind join, when it reads an external relation cheaper.
        bool bound = false;
        for (size_t u = 0; u < units.size() && !bound; u++) {
            if (joined.test(u) || !is_ext(u)) continue;
            auto eqs = fixed[u];
            uint64_t need = 0;
            for (auto& [c, e]: ext_eqs(u, true)) {
                eqs.emplace_back(c, e);
                need |= uint64_t(1) << c;
            }
            if (!need) continue;
            const int32_t pat = best_pattern(u, eqs, need);
            if (pat < 0) continue;
            const double cost = units[u].plan->ext->rel->patterns()[size_t(pat)].cost;
            if (standalone[u] >= 0 && cost >= standalone[u]) continue;
            auto ep = std::make_shared<Plan>(*units[u].plan);
            bind(*ep, pat, eqs);
            auto j = std::make_shared<Plan>();
            j->kind = PK::bind_join;
            j->in = plan;
            j->in2 = ep;
            j->types = plan->types;
            j->types.insert(j->types.end(), ep->types.begin(), ep->types.end());
            j->names = plan->names;
            j->names.insert(j->names.end(), ep->names.begin(), ep->names.end());
            place(u);
            std::vector<BExprP> ready;
            for (auto& c: cs) {
                if (!c.used && (c.units & ~joined) == 0) {
                    c.used = true;
                    ready.push_back(remap(c.e, map));
                }
            }
            if (!ready.empty()) j->pred = and_all(ready);
            plan = j;
            bound = true;
        }
        if (bound) continue;

        // An index nested loop (C5): the left side few beside the table. Its
        // key: equalities, then the next column's IN list or range, to values
        // of the rows joined before (and constants).
        for (size_t u = 0; u < units.size() && !bound; u++) {
            if (joined.test(u) || !is_tab(u)) continue;
            auto eqs = tab_eqs(u, false);
            const size_t from = eqs.size();
            for (auto& e: tab_eqs(u, true)) eqs.push_back(std::move(e));
            const UnitSet self = UnitSet::bit(u);
            std::vector<ColumnBound> ranges;
            for (auto& c: cs) {
                if (c.used || !(c.units & self) || (c.units & ~(joined | self)) != 0 || c.units == self) continue;
                auto over_joined = [&](const std::vector<int>& vs) {
                    bool ok = !vs.empty();
                    for (int x: vs) ok = ok && joined.test(size_t(unit_of(x)));
                    return ok;
                };
                for (auto& b: column_ranges(c.e, over_joined)) {
                    if (unit_of(int(b.col)) != int(u)) continue;
                    b.col -= uint32_t(units[u].lo);
                    if (b.val) b.val = remap(b.val, map);
                    for (auto& it: b.items) it = remap(it, map);
                    ranges.push_back(std::move(b));
                }
            }
            if (eqs.size() == from && ranges.empty()) continue;
            if (units[u].plan->table->part_spec) {
                // E2: a partitioned table's leaves by the joined row's values:
                // each leaf's index, or the pruning, reads by them.
                auto pr = choose_part_read(st_, *units[u].plan->table, eqs, from, ranges);
                // Every leaf by its index: as a table's index (its rows few beside
                // the table's); by the pruning alone, a leaf's scan a row: the
                // rows so read few.
                if (!pr || !pr->joined || left_est * 8 > tab_size(u) || (!pr->ix_joined && left_est * pr->est > tab_size(u) * 4)) continue;
                left_est = std::max<int64_t>(1, left_est * pr->est);
                auto sp = std::make_shared<Plan>(*units[u].plan);
                sp->part = std::move(pr);
                auto j = std::make_shared<Plan>();
                j->kind = PK::bind_join;
                j->in = plan;
                j->in2 = sp;
                j->types = plan->types;
                j->types.insert(j->types.end(), sp->types.begin(), sp->types.end());
                j->names = plan->names;
                j->names.insert(j->names.end(), sp->names.begin(), sp->names.end());
                place(u);
                std::vector<BExprP> ready;
                for (auto& c: cs) {
                    if (!c.used && (c.units & ~joined) == 0) {
                        c.used = true;
                        ready.push_back(remap(c.e, map));
                    }
                }
                if (!ready.empty()) j->pred = and_all(ready);
                plan = j;
                bound = true;
                continue;
            }
            auto ch = choose_index(st_, *units[u].plan->table, eqs, from, ranges);
            // Of the joined values: an equality (choose_index's need_from), or the range or IN list.
            const bool joined_key = eqs.size() > from || ch.lo || ch.hi || !ch.in_items.empty();
            if (!ch.ctr || !joined_key || left_est * 8 > tab_size(u)) continue;
            left_est = std::max<int64_t>(1, left_est * ch.est);
            auto sp = std::make_shared<Plan>(*units[u].plan);
            sp->gin = nullptr;
            sp->index = ch.ctr;
            sp->bind_cols = std::move(ch.cols);
            sp->exprs = std::move(ch.vals);
            sp->lo = ch.lo;   // a standalone choice's range is of another index
            sp->hi = ch.hi;
            sp->lo_strict = ch.lo_strict;
            sp->hi_strict = ch.hi_strict;
            sp->in_items = std::move(ch.in_items);
            auto j = std::make_shared<Plan>();
            j->kind = PK::bind_join;
            j->in = plan;
            j->in2 = sp;
            j->types = plan->types;
            j->types.insert(j->types.end(), sp->types.begin(), sp->types.end());
            j->names = plan->names;
            j->names.insert(j->names.end(), sp->names.begin(), sp->names.end());
            place(u);
            std::vector<BExprP> ready;
            for (auto& c: cs) {
                if (!c.used && (c.units & ~joined) == 0) {
                    c.used = true;
                    ready.push_back(remap(c.e, map));
                }
            }
            if (!ready.empty()) j->pred = and_all(ready);
            plan = j;
            bound = true;
        }
        if (bound) continue;

        size_t next = 0;
        bool found = false;
        for (size_t u = 0; u < units.size() && !found; u++) {
            if ((joined & UnitSet::bit(u)) || !placeable(u)) continue;
            for (auto& c: cs) {
                if (!c.used && is_equi(c, u)) {
                    next = u;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            for (size_t u = 0; u < units.size() && !found; u++) {
                if (!(joined & UnitSet::bit(u)) && placeable(u)) {
                    next = u;
                    found = true;
                }
            }
        }
        if (!found) {
            for (size_t u = 0; u < units.size(); u++) {
                if (!(joined & UnitSet::bit(u))) {
                    next = u;   // an external relation its run refuses: the message there
                    break;
                }
            }
        }
        const Unit& un = units[next];
        left_est = std::max(left_est, est[next]);
        if (is_lateral_unit(un.plan)) {
            auto j = lateral_join(un.plan, plan, map, JoinKind::inner);
            place(next);
            std::vector<BExprP> ready;
            for (auto& c: cs) {
                if (!c.used && (c.units & ~joined) == 0) {
                    c.used = true;
                    ready.push_back(remap(c.e, map));
                }
            }
            if (!ready.empty()) j->pred = and_all(ready);
            plan = j;
            continue;
        }
        auto j = std::make_shared<Plan>();
        j->kind = PK::join;
        j->join = JoinKind::inner;
        j->in = plan;
        j->in2 = un.plan;
        j->types = plan->types;
        j->types.insert(j->types.end(), un.plan->types.begin(), un.plan->types.end());
        j->names = plan->names;
        j->names.insert(j->names.end(), un.plan->names.begin(), un.plan->names.end());
        std::vector<int> local(size_t(s.width), 0);
        for (int i = un.lo; i < un.hi; i++) local[size_t(i)] = i - un.lo;
        for (auto& c: cs) {
            if (c.used || !is_equi(c, next)) continue;
            std::vector<int> sa;
            slots_of(*c.e->args[0], sa);
            const bool a_is_new = unit_of(sa[0]) == int(next);
            auto le = a_is_new ? c.e->args[1] : c.e->args[0];
            auto re = a_is_new ? c.e->args[0] : c.e->args[1];
            j->exprs.push_back(remap(le, map));
            j->exprs2.push_back(remap(re, local));
            c.used = true;
        }
        place(next);
        // The rest that the join makes ready: its residual.
        std::vector<BExprP> ready;
        for (auto& c: cs) {
            if (!c.used && (c.units & ~joined) == 0) {
                c.used = true;
                ready.push_back(remap(c.e, map));
            }
        }
        if (!ready.empty()) j->pred = and_all(ready);
        plan = j;
    }

    // Back to the canonical order of slots.
    bool identity = true;
    for (int i = 0; i < s.width; i++) {
        if (map[size_t(i)] != i) identity = false;
    }
    if (!identity) {
        auto p = std::make_shared<Plan>();
        p->kind = PK::project;
        p->in = plan;
        p->types.resize(size_t(s.width));
        p->names.resize(size_t(s.width));
        for (int i = 0; i < s.width; i++) {
            p->types[size_t(i)] = plan->types[size_t(map[size_t(i)])];
            p->names[size_t(i)] = plan->names[size_t(map[size_t(i)])];
            p->exprs.push_back(colref(map[size_t(i)], p->types[size_t(i)]));
        }
        plan = p;
    }
    return plan;
}

// ---- queries

namespace {

// Grouped: group expressions to their slots, aggregates after them.
Expected<BExprP> regroup(const BExprP& e, const std::vector<BExprP>& groups, int ngroups, int gid)
{
    if (!e) return e;
    if (e->kind == BK::call && e->fn == Fn::grouping) {
        // GROUPING(a, ...): a bit per argument, set when the row's grouping set
        // lacks it (PostgreSQL's); 0 for a plain GROUP BY.
        auto r = mk(BK::call, SqlType{TypeId::int4});
        r->fn = Fn::grouping_bits;
        r->args.push_back(gid >= 0 ? colref(gid, SqlType{TypeId::int8}) : constant(Value::of_int(TypeId::int8, 0), SqlType{TypeId::int8}));
        for (const auto& a: e->args) {
            int found = -1;
            for (size_t g = 0; g < groups.size() && found < 0; g++) {
                if (groups[g]->key == a->key) found = int(g);
            }
            if (found < 0) {
                const size_t i = size_t(&a - e->args.data());
                return sql_error_at("42803", "arguments to GROUPING must be grouping expressions of the associated query level",
                                    i < e->items.size() ? uint32_t(e->items[i]->val.i) : 0);
            }
            r->args.push_back(constant(Value::of_int(TypeId::int4, found), SqlType{TypeId::int4}));
        }
        set_key(*r);
        return r;
    }
    for (size_t g = 0; g < groups.size(); g++) {
        if (groups[g]->key == e->key) {
            return colref(int(g), e->type);
        }
    }
    if (e->kind == BK::agg) {
        return colref(ngroups + e->index, e->type);
    }
    if (e->kind == BK::column) {
        return sql_error("42803", std::format("column \"{}\" must appear in the GROUP BY clause or be used in an aggregate function",
                                              e->name));
    }
    auto c = std::make_shared<BExpr>(*e);
    for (size_t i = 0; i < row_args(*c); i++) {
        LOGOS_TRY(c->args[i], regroup(c->args[i], groups, ngroups, gid));
    }
    LOGOS_TRY(c->lhs, regroup(c->lhs, groups, ngroups, gid));
    for (auto& a: c->items) {
        LOGOS_TRY(a, regroup(a, groups, ngroups, gid));
    }
    LOGOS_TRY(c->else_, regroup(c->else_, groups, ngroups, gid));
    set_key(*c);
    return c;
}

// A set-returning function's call replaced by its column of the project_set node.
BExprP resrf(const BExprP& e, int base)
{
    if (!e) return e;
    if (e->kind == BK::srf) {
        return colref(base + e->index, e->type, e->name);
    }
    auto c = std::make_shared<BExpr>(*e);
    for (auto& a: c->args) a = resrf(a, base);
    c->lhs = resrf(c->lhs, base);
    for (auto& a: c->items) a = resrf(a, base);
    c->else_ = resrf(c->else_, base);
    set_key(*c);
    return c;
}

bool has_srf(const BExprP& e)
{
    if (!e) return false;
    if (e->kind == BK::srf) return true;
    for (const auto& a: e->args) {
        if (has_srf(a)) return true;
    }
    for (const auto& a: e->items) {
        if (has_srf(a)) return true;
    }
    return has_srf(e->lhs) || has_srf(e->else_);
}

// PostgreSQL's places a set-returning function may not be in: a CASE's or
// COALESCE's branches (evaluated lazily), an aggregate's or a window function's
// arguments; and, here, another one's arguments (PostgreSQL runs those as
// ProjectSet nodes one over another).
Expected<void> srf_in_lazy(const BExprP& e)
{
    if (!e) return {};
    if (e->kind == BK::case_ && has_srf(e)) {
        return sql_error("0A000", "set-returning functions are not allowed in CASE");
    }
    if (e->kind == BK::call && e->fn == Fn::coalesce && has_srf(e)) {
        return sql_error("0A000", "set-returning functions are not allowed in COALESCE");
    }
    for (const auto& a: e->args) {
        LOGOS_TRY_VOID(srf_in_lazy(a));
    }
    for (const auto& a: e->items) {
        LOGOS_TRY_VOID(srf_in_lazy(a));
    }
    LOGOS_TRY_VOID(srf_in_lazy(e->lhs));
    return srf_in_lazy(e->else_);
}

Expected<void> check_srfs(const std::vector<BExprP>& items, const std::vector<AggSpec>& aggs, const std::vector<WinSpec>& wins,
                          const std::vector<SrfCall>& srfs)
{
    if (srfs.empty()) return {};
    for (const auto& it: items) {
        LOGOS_TRY_VOID(srf_in_lazy(it));
    }
    for (const auto& a: aggs) {
        bool in = has_srf(a.arg) || has_srf(a.arg2) || has_srf(a.filter);
        for (const auto& o: a.order) in |= has_srf(o);
        if (in) return sql_error("42803", "aggregate function calls cannot contain set-returning function calls");
    }
    for (const auto& w: wins) {
        bool in = has_srf(w.agg.arg);
        for (const auto* v: {&w.args, &w.partition, &w.order}) {
            for (const auto& x: *v) in |= has_srf(x);
        }
        if (in) return sql_error("42803", "window function calls cannot contain set-returning function calls");
    }
    for (const auto& c: srfs) {
        for (const auto& a: c.args) {
            if (has_srf(a)) {
                return sql_error("0A000", "a set-returning function in another's arguments is not supported");
            }
        }
    }
    return {};
}

// A window function's call replaced by its column of the window node.
BExprP rewin(const BExprP& e, int base)
{
    if (!e) return e;
    if (e->kind == BK::window) {
        return colref(base + e->index, e->type, e->name);
    }
    auto c = std::make_shared<BExpr>(*e);
    for (auto& a: c->args) a = rewin(a, base);
    c->lhs = rewin(c->lhs, base);
    for (auto& a: c->items) a = rewin(a, base);
    c->else_ = rewin(c->else_, base);
    set_key(*c);
    return c;
}

PlanP project(PlanP in, std::vector<BExprP> exprs, std::vector<std::string> names)
{
    auto p = std::make_shared<Plan>();
    p->kind = PK::project;
    p->in = std::move(in);
    for (const auto& e: exprs) p->types.push_back(e->type);
    p->exprs = std::move(exprs);
    p->names = std::move(names);
    return p;
}

bool is_int_literal(const Expr& e)
{
    return e.kind == EK::literal && e.lit == Lit::integer;
}

// PostgreSQL's findTargetlistEntrySQL92: a constant there is a position or 42601.
Expected<void> no_other_constant(const Expr& e, std::string_view clause)
{
    if (e.kind == EK::literal && e.lit != Lit::integer) {
        auto err = sql_error("42601", std::format("non-integer constant in {}", clause));
        if (e.pos) return Unexpected(with_position(std::move(err.error()), uint32_t(e.pos)));
        return err;
    }
    return {};
}

}

Expected<PlanP> Binder::select(const Query& q, Scope* parent, std::vector<BExprP>* corr)
{
    struct Level {
        Binder& b;
        size_t mark;
        ~Level()
        {
            b.seen_.resize(mark);
            b.depth_--;
        }
    } level{*this, seen_.size()};
    depth_++;
    Scope s;
    s.parent = parent;
    s.corr = corr;
    LOGOS_TRY(auto plan, from_clause(q, s));

    // The select list: '*' expanded.
    std::vector<AggSpec> aggs;
    s.aggs = &aggs;
    s.no_aggs = "WHERE";
    bool grouping_used = false;
    s.has_grouping = &grouping_used;
    std::vector<WinSpec> wins;
    s.wins = &wins;
    // G8: the WINDOW clause checked whole (PostgreSQL's: its entries used or not).
    s.named_windows = &q.windows;
    for (size_t i = 0; i < q.windows.size(); i++) {
        for (size_t k = 0; k < i; k++) {
            if (q.windows[k].first == q.windows[i].first) {
                return sql_error_at("42P20", std::format("window \"{}\" is already defined", q.windows[i].first), q.windows[i].second->pos);
            }
        }
        LOGOS_TRY_VOID(resolved_window(*q.windows[i].second, &q.windows, i, true));
    }
    std::vector<SrfCall> srfs;
    s.srfs = &srfs;
    std::vector<BExprP> items;
    std::vector<std::string> names;
    std::vector<const Expr*> item_ast;
    for (const auto& it: q.items) {
        if (it.star) {
            bool any = false;
            // '*': the FROM's columns, USING's first and once; t.*: t's own,
            // in its order, a USING column too (PostgreSQL's).
            std::vector<std::pair<int, int>> own;
            if (!it.star_qual.empty()) {
                for (size_t r = 0; r < s.rels.size(); r++) {
                    if (!qual_matches(s.rels[r], it.star_qual)) continue;
                    for (size_t c = 0; c < s.rels[r].cols.size(); c++) own.emplace_back(int(r), int(c));
                }
            }
            const bool text = view_text && view_text->stars && !view_depth_ && it.pos;
            std::string expanded;
            for (auto [r, c]: it.star_qual.empty() ? s.star : own) {
                const auto& rel = s.rels[size_t(r)];
                if (text) {
                    // A USING column (merged: its right copy hidden) unqualified.
                    const auto& n = rel.cols[size_t(c)];
                    const bool merged = it.star_qual.empty() && std::ranges::any_of(s.rels, [&](const Rel& x) {
                        for (size_t k = 0; k < x.cols.size(); k++) {
                            if (x.hidden[k] && x.cols[k] == n) return true;
                        }
                        return false;
                    });
                    expanded += expanded.empty() ? "" : ", ";
                    expanded += merged || rel.alias.empty() ? sql_ident(n) : sql_ident(rel.alias) + "." + sql_ident(n);
                }
                rel.mark(size_t(c));
                items.push_back(colref(rel.offset + c, rel.types[size_t(c)], rel.alias + "." + rel.cols[size_t(c)]));
                names.push_back(rel.cols[size_t(c)]);
                item_ast.push_back(nullptr);
                any = true;
            }
            if (!it.star_qual.empty() && !any) {
                bool known = false;
                for (const auto& rel: s.rels) known |= qual_matches(rel, it.star_qual);
                if (!known) {
                    return it.pos && !view_depth_ ? Unexpected(with_position(std::move(missing_rte(it.star_qual, s).error()), uint32_t(it.pos)))
                                                  : missing_rte(it.star_qual, s);
                }
            }
            if (it.star_qual.empty() && s.rels.empty()) {
                return sql_error("42601", "SELECT * with no tables specified is not valid");
            }
            if (text) view_text->star_text[uint32_t(it.pos)] = std::move(expanded);
            continue;
        }
        if (it.expr->kind == EK::field && it.expr->star) {
            // (x).*: x's fields, each a column (PostgreSQL's expansion).
            LOGOS_TRY(auto x, expr(*it.expr->args[0], s));
            if (x->type.id != TypeId::record || x->type.mod < 0) {
                return sql_error("42809", std::format("type {} is not composite", tname(x->type)));
            }
            const auto fields = record_shape_fields(x->type.mod);
            for (size_t i = 0; i < fields.size(); i++) {
                items.push_back(call(Fn::record_field, fields[i].type, {x, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4})}));
                names.push_back(fields[i].name);
                item_ast.push_back(nullptr);
            }
            continue;
        }
        if (view_text && !view_depth_ && it.alias.empty() && it.expr->kind == EK::column && it.expr->pos) {
            view_text->named_items.insert(uint32_t(it.expr->pos));   // H-R2: its name the column's
        }
        LOGOS_TRY(auto e, expr(*it.expr, s));
        if (e->kind == BK::call && e->fn == Fn::array_ctor && e->type.id == TypeId::array && e->type.elem == TypeId::unknown && e->args.empty()) {
            // ARRAY[] output without a cast (transformArrayExpr's).
            return Unexpected(with_position(std::move(sql_error_detail_hint("42P18", "cannot determine type of empty array", "",
                                                                            "Explicitly cast to the desired type, for example ARRAY[]::integer[].")
                                                          .error()),
                                            it.expr->pos));
        }
        names.push_back(it.alias.empty() ? col_name(*e, *it.expr) : it.alias);
        items.push_back(e);
        item_ast.push_back(it.expr.get());
    }
    s.srfs = nullptr;
    LOGOS_TRY_VOID(check_srfs(items, aggs, wins, srfs));
    // The columns' sources: a column of the FROM's relations as it is.
    std::vector<ColumnOrigin> origins(items.size());
    bool any_origin = false;
    for (size_t i = 0; i < items.size(); i++) {
        if (items[i]->kind != BK::column) continue;
        for (const auto& rel: s.rels) {
            const int c = items[i]->index - rel.offset;
            if (c >= 0 && size_t(c) < rel.cols.size()) {
                if (size_t(c) < rel.origins.size()) {
                    origins[i] = rel.origins[size_t(c)];
                    any_origin = any_origin || origins[i].table_oid != 0;
                }
                break;
            }
        }
    }

    // GROUP BY: an output column's number or name, or an expression of the input.
    std::vector<BExprP> groups;
    for (const auto& g: q.group) {
        LOGOS_TRY_VOID(no_other_constant(*g, "GROUP BY"));
        if (is_int_literal(*g)) {
            const long n = std::strtol(g->text.c_str(), nullptr, 10);
            if (n < 1 || size_t(n) > items.size()) {
                return sql_error("42P10", std::format("GROUP BY position {} is not in select list", n));
            }
            if (contains_agg(*items[size_t(n - 1)])) {
                return sql_error("42803", "aggregate functions are not allowed in GROUP BY");
            }
            groups.push_back(items[size_t(n - 1)]);
            continue;
        }
        auto saved = s.aggs;
        s.aggs = nullptr;
        s.wins = nullptr;
        s.no_aggs = "GROUP BY";
        auto e = expr(*g, s);
        s.aggs = saved;
        s.wins = &wins;
        if (!e && g->kind == EK::column && g->qual.empty()) {
            // An output column's name.
            bool found = false;
            for (size_t i = 0; i < names.size(); i++) {
                if (names[i] == g->text && item_ast[i]) {
                    groups.push_back(items[i]);
                    found = true;
                    break;
                }
            }
            if (found) continue;
        }
        LOGOS_TRY(auto ge, std::move(e));
        groups.push_back(ge);
    }
    // F67: a table's columns depend on its primary key. With all of the key's
    // columns in a plain GROUP BY, the table's other columns are grouped by too
    // (the groups are the same), so the select list and HAVING may read them,
    // as PostgreSQL's check_functional_grouping allows.
    if (!groups.empty() && q.grouping_sets.empty()) {
        auto grouped_by = [&](int slot) {
            return std::ranges::any_of(groups, [&](const BExprP& g) { return g->kind == BK::column && g->index == slot; });
        };
        for (const auto& rel: s.rels) {
            if (rel.pk.empty()) continue;
            if (!std::ranges::all_of(rel.pk, [&](int c) { return grouped_by(rel.offset + c); })) continue;
            for (size_t c = 0; c < rel.cols.size(); c++) {
                const int slot = rel.offset + int(c);
                if (grouped_by(slot)) continue;
                // A column of a type without equality (json) stays out: read, it is the error it was.
                if (needs_equality(rel.types[c])) {
                    if (rel.used && c < rel.used->size()) (*rel.used)[c] = 1;
                    groups.push_back(colref(slot, rel.types[c], rel.cols[c]));
                }
            }
        }
    }

    BExprP having;
    if (q.having) {
        s.wins = nullptr;
        s.no_aggs = "HAVING";
        LOGOS_TRY(having, expr(*q.having, s));
        LOGOS_TRY(having, boolean(having, "HAVING"));
        s.wins = &wins;
        s.no_aggs = "WHERE";
    }

    // ORDER BY: an output column (number, name, or the same expression), or
    // an expression of the input carried as a hidden column.
    struct Key {
        int col{-1};
        BExprP e;
        bool desc{};
        bool nulls_first{};
    };
    std::vector<Key> keys;
    for (const auto& o: q.order) {
        Key k;
        k.desc = o.desc;
        k.nulls_first = o.nulls == 0 ? o.desc : o.nulls == 1;
        LOGOS_TRY_VOID(no_other_constant(*o.expr, "ORDER BY"));
        if (is_int_literal(*o.expr)) {
            const long n = std::strtol(o.expr->text.c_str(), nullptr, 10);
            if (n < 1 || size_t(n) > items.size()) {
                return sql_error("42P10", std::format("ORDER BY position {} is not in select list", n));
            }
            k.col = int(n - 1);
        }
        else if (o.expr->kind == EK::column && o.expr->qual.empty()) {
            int found = -1, count = 0;
            for (size_t i = 0; i < names.size(); i++) {
                if (names[i] == o.expr->text) {
                    if (found < 0) found = int(i);
                    else if (items[i]->key != items[size_t(found)]->key) count++;
                }
            }
            if (count > 0) {
                return Unexpected(with_position(std::move(sql_error("42702", std::format("ORDER BY \"{}\" is ambiguous", o.expr->text)).error()),
                                                o.expr->pos));
            }
            k.col = found;
        }
        if (k.col < 0) {
            LOGOS_TRY(k.e, expr(*o.expr, s));
            if (is_unknown(k.e)) {
                LOGOS_TRY(k.e, coerce(k.e, SqlType{TypeId::text}));
            }
        }
        LOGOS_TRY_VOID(key_collation_ok(k.e ? *k.e : *items[size_t(k.col)], o.expr->pos));
        keys.push_back(std::move(k));
    }

    // DISTINCT ON's expressions.
    std::vector<BExprP> don;
    for (const auto& d: q.distinct_on) {
        LOGOS_TRY_VOID(no_other_constant(*d, "DISTINCT ON"));
        if (is_int_literal(*d)) {
            const long n = std::strtol(d->text.c_str(), nullptr, 10);
            if (n < 1 || size_t(n) > items.size()) {
                return sql_error("42P10", std::format("SELECT DISTINCT ON position {} is not in select list", n));
            }
            don.push_back(items[size_t(n - 1)]);
            continue;
        }
        LOGOS_TRY(auto e, expr(*d, s));
        don.push_back(e);
    }

    // Grouping.
    const bool sets = !q.grouping_sets.empty();
    bool grouped = !groups.empty() || !aggs.empty() || sets;
    if (grouped) {
        for (const auto& g: groups) {
            LOGOS_TRY_VOID(needs_equality(g->type));
        }
        const int ng = int(groups.size());
        auto aggregate = [&](const std::vector<BExprP>& keys_) {
            auto a = std::make_shared<Plan>();
            a->kind = PK::aggregate;
            a->in = plan;
            a->exprs = keys_;
            a->aggs = aggs;
            for (const auto& g: keys_) {
                a->types.push_back(g->type);
                a->names.push_back("?group?");
            }
            for (const auto& ag: aggs) {
                a->types.push_back(ag.type);
                a->names.push_back("?agg?");
            }
            // count(*) of a whole table: its row count (Plan::count_rows).
            a->count_rows = keys_.empty() && !aggs.empty() && plan->kind == PK::scan && plan->table && !plan->index && !plan->gin && !plan->part
                            && std::ranges::all_of(aggs, [](const AggSpec& s) { return s.fn == AggFn::count_star && !s.filter; });
            return a;
        };
        int gid = -1;
        if (!sets) {
            plan = aggregate(groups);
        }
        else {
            // ROLLUP, CUBE, GROUPING SETS (V6): an aggregate per set, its rows laid out
            // as [the groups (a set's absent ones NULL), the set's gid, the aggregates],
            // all of them appended. gid has the bit g of each group g the set lacks.
            if (q.grouping_sets.size() > 4096) return sql_error("54001", "too many grouping sets present (maximum 4096)");
            // The same expression twice is one group.
            std::vector<int> canon(groups.size());
            for (size_t g = 0; g < groups.size(); g++) {
                canon[g] = int(g);
                for (size_t h = 0; h < g; h++) {
                    if (groups[h]->key == groups[g]->key) {
                        canon[g] = int(h);
                        break;
                    }
                }
            }
            if (ng > 62) return sql_error("54000", "too many grouping columns in grouping sets");
            PlanP all;
            for (const auto& set: q.grouping_sets) {
                std::vector<bool> in(groups.size());
                for (int g: set) in[size_t(canon[size_t(g)])] = true;
                std::vector<BExprP> ks;
                std::vector<int> at(groups.size(), -1);
                int64_t bits = 0;
                for (size_t g = 0; g < groups.size(); g++) {
                    if (in[size_t(canon[g])]) {
                        if (canon[g] == int(g)) {
                            at[g] = int(ks.size());
                            ks.push_back(groups[g]);
                        }
                    }
                    else {
                        bits |= int64_t(1) << g;
                    }
                }
                auto a = aggregate(ks);
                std::vector<BExprP> cols;
                std::vector<std::string> names;
                for (size_t g = 0; g < groups.size(); g++) {
                    const int src = at[size_t(canon[g])];
                    cols.push_back(src >= 0 ? colref(src, groups[g]->type) : constant(Value::null_of(groups[g]->type.id), groups[g]->type));
                    names.push_back("?group?");
                }
                cols.push_back(constant(Value::of_int(TypeId::int8, bits), SqlType{TypeId::int8}));
                names.push_back("?gid?");
                for (size_t i = 0; i < aggs.size(); i++) {
                    cols.push_back(colref(int(ks.size() + i), aggs[i].type));
                    names.push_back("?agg?");
                }
                auto pr = project(a, cols, names);
                if (!all) {
                    all = pr;
                    continue;
                }
                auto u = std::make_shared<Plan>();
                u->kind = PK::setop;
                u->setop = ast::SetOp::union_;
                u->all = true;
                u->in = all;
                u->in2 = pr;
                u->types = all->types;
                u->names = all->names;
                all = u;
            }
            plan = all;
            gid = ng;
        }
        const int na = sets ? ng + 1 : ng;   // the aggregates' first slot
        // 42803 at the column's reference, as PostgreSQL's: the column of the
        // message ("rel.col") found in the item's text.
        auto placed = [&](Error&& err, const Expr* ast_) -> Error {
            const std::string text = to_string(err);
            if (!ast_ || sqlstate(err) != "42803") return std::move(err);
            const size_t q1 = text.find('"'), q2 = q1 == std::string::npos ? q1 : text.find('"', q1 + 1);
            if (q2 == std::string::npos) return std::move(err);
            const std::string name = text.substr(q1 + 1, q2 - q1 - 1);
            const size_t dot = name.rfind('.');
            const std::string col = dot == std::string::npos ? name : name.substr(dot + 1);
            std::function<const Expr*(const Expr&)> find = [&](const Expr& x) -> const Expr* {
                if (x.kind == EK::column && x.text == col) return &x;
                for (const auto& a: x.args) {
                    if (a) {
                        if (auto r = find(*a)) return r;
                    }
                }
                if (x.else_) return find(*x.else_);
                return nullptr;
            };
            if (auto at = find(*ast_)) return with_position(std::move(err), uint32_t(at->pos));
            return std::move(err);
        };
        for (size_t i = 0; i < items.size(); i++) {
            auto r = regroup(items[i], groups, na, gid);
            if (!r) return Unexpected(placed(std::move(r.error()), i < item_ast.size() ? item_ast[i] : nullptr));
            items[i] = std::move(*r);
        }
        if (having) {
            auto r = regroup(having, groups, na, gid);
            if (!r) return Unexpected(placed(std::move(r.error()), q.having.get()));
            having = std::move(*r);
        }
        for (auto& k: keys) {
            if (k.e) {
                LOGOS_TRY(k.e, regroup(k.e, groups, na, gid));
            }
        }
        for (auto& d: don) {
            LOGOS_TRY(d, regroup(d, groups, na, gid));
        }
        for (auto& w: wins) {
            for (auto* v: {&w.args, &w.partition, &w.order}) {
                for (auto& x: *v) {
                    LOGOS_TRY(x, regroup(x, groups, na, gid));
                }
            }
            LOGOS_TRY(w.agg.arg, regroup(w.agg.arg, groups, na, gid));
        }
        for (auto& c: srfs) {
            for (auto& x: c.args) {
                LOGOS_TRY(x, regroup(x, groups, na, gid));
            }
        }
        if (having) {
            plan = filter(plan, having);
        }
    }
    else if (grouping_used) {
        return sql_error_at("42803", "arguments to GROUPING must be grouping expressions of the associated query level",
                            s.grouping_pos.value_or(0));
    }
    else if (having) {
        // HAVING without grouping: one group of all rows.
        return sql_error("0A000", "HAVING without GROUP BY or aggregates is not supported");
    }

    // Window functions: a column each after the input's (6.5).
    if (!wins.empty()) {
        const int base = int(plan->types.size());
        auto wp = std::make_shared<Plan>();
        wp->kind = PK::window;
        wp->in = plan;
        wp->types = plan->types;
        wp->names = plan->names;
        for (const auto& w: wins) {
            wp->types.push_back(w.type);
            wp->names.push_back("?window?");
        }
        wp->wins = std::move(wins);
        plan = wp;
        for (auto& it: items) it = rewin(it, base);
        for (auto& k: keys) {
            if (k.e) k.e = rewin(k.e, base);
        }
        for (auto& d: don) d = rewin(d, base);
        for (auto& c: srfs) {
            for (auto& x: c.args) x = rewin(x, base);
        }
    }

    // Set-returning functions: a column each after the input's, their rows side
    // by side (P3); ORDER BY, DISTINCT and LIMIT apply to the rows they make.
    if (!srfs.empty()) {
        const int base = int(plan->types.size());
        auto ps = std::make_shared<Plan>();
        ps->kind = PK::project_set;
        ps->in = plan;
        ps->types = plan->types;
        ps->names = plan->names;
        for (const auto& c: srfs) {
            ps->types.push_back(c.type);
            ps->names.push_back("?srf?");
        }
        ps->srfs = std::move(srfs);
        plan = ps;
        for (auto& it: items) it = resrf(it, base);
    }

    // An output column per ORDER BY expression that is not one.
    const size_t visible = items.size();
    std::vector<BExprP> all = items;
    std::vector<std::string> all_names = names;
    for (auto& k: keys) {
        if (k.col >= 0) continue;
        for (size_t i = 0; i < visible; i++) {
            if (items[i]->key == k.e->key) {
                k.col = int(i);
                break;
            }
        }
        if (k.col >= 0) continue;
        if (q.distinct && q.distinct_on.empty()) {
            return sql_error("42P10", "for SELECT DISTINCT, ORDER BY expressions must appear in select list");
        }
        k.col = int(all.size());
        all.push_back(k.e);
        all_names.push_back("?order?");
    }
    std::vector<int> don_cols;
    for (auto& d: don) {
        int col = -1;
        for (size_t i = 0; i < all.size(); i++) {
            if (all[i]->key == d->key) {
                col = int(i);
                break;
            }
        }
        if (col < 0) {
            col = int(all.size());
            all.push_back(d);
            all_names.push_back("?distinct?");
        }
        don_cols.push_back(col);
    }
    if (!don.empty()) {
        // PostgreSQL: the leading ORDER BY expressions are DISTINCT ON's.
        for (size_t i = 0; i < keys.size() && i < don_cols.size(); i++) {
            bool in = std::find(don_cols.begin(), don_cols.end(), keys[i].col) != don_cols.end();
            if (!in) {
                return sql_error("42P10", "SELECT DISTINCT ON expressions must match initial ORDER BY expressions");
            }
        }
    }

    plan = project(plan, all, all_names);

    auto sort_node = [&](PlanP in) {
        auto p = std::make_shared<Plan>();
        p->kind = PK::sort;
        p->in = in;
        p->types = in->types;
        p->names = in->names;
        for (const auto& k: keys) {
            p->exprs.push_back(colref(k.col, in->types[size_t(k.col)]));
            p->desc.push_back(k.desc);
            p->nulls_first.push_back(k.nulls_first);
        }
        return p;
    };

    for (const auto& k: keys) {
        LOGOS_TRY_VOID(needs_order(plan->types[size_t(k.col)]));
    }
    if (q.distinct && don.empty()) {
        for (const auto& t: plan->types) {
            LOGOS_TRY_VOID(needs_equality(t));
        }
        auto d = std::make_shared<Plan>();
        d->kind = PK::distinct;
        d->in = plan;
        d->types = plan->types;
        d->names = plan->names;
        plan = d;
        if (!keys.empty()) plan = sort_node(plan);
    }
    else if (!don.empty()) {
        if (!keys.empty()) plan = sort_node(plan);
        auto d = std::make_shared<Plan>();
        d->kind = PK::distinct;
        d->in = plan;
        d->types = plan->types;
        d->names = plan->names;
        for (int c: don_cols) {
            LOGOS_TRY_VOID(needs_equality(plan->types[size_t(c)]));
            d->exprs.push_back(colref(c, plan->types[size_t(c)]));
        }
        plan = d;
    }
    else if (!keys.empty()) {
        plan = sort_node(plan);
    }

    if (q.limit || q.offset) {
        auto l = std::make_shared<Plan>();
        l->kind = PK::limit;
        l->in = plan;
        l->types = plan->types;
        l->names = plan->names;
        if (q.with_ties) {
            if (keys.empty()) return sql_error("42601", "WITH TIES cannot be specified without ORDER BY clause");
            l->with_ties = true;
            for (const auto& k: keys) l->exprs.push_back(colref(k.col, plan->types[size_t(k.col)]));
        }
        Scope none;
        if (q.limit) {
            LOGOS_TRY(l->limit, expr(*q.limit, none));
            LOGOS_TRY(l->limit, coerce(l->limit, SqlType{TypeId::int8}));
        }
        if (q.offset) {
            LOGOS_TRY(l->offset, expr(*q.offset, none));
            LOGOS_TRY(l->offset, coerce(l->offset, SqlType{TypeId::int8}));
        }
        plan = l;
    }

    if (all.size() != visible) {
        std::vector<BExprP> cols;
        for (size_t i = 0; i < visible; i++) cols.push_back(colref(int(i), plan->types[i]));
        plan = project(plan, cols, names);
    }
    if (any_origin) plan->origins = std::move(origins);
    return plan;
}

// G15: whether a query's column has an explicit collation (a COLLATE in its
// select list, PostgreSQL's target entry's derivation).
bool coll_explicit_of(const Plan* p, size_t i)
{
    for (int depth = 0; p && depth < 64; depth++) {
        if (!p->coll_explicit.empty()) return i < p->coll_explicit.size() && p->coll_explicit[i];
        if (p->kind == PK::setop) return false;
        if (p->kind == PK::project) {
            if (i >= p->exprs.size()) return false;
            const auto& e = *p->exprs[i];
            if (e.coll_how == CollExplicit) return true;
            if (e.kind != BK::column || e.index < 0) return false;
            i = size_t(e.index);
            p = p->in.get();
            continue;
        }
        if (!p->in || p->in->types.size() < p->types.size()) return false;
        p = p->in.get();   // sort, limit, distinct, filter: the same columns
    }
    return false;
}

Expected<PlanP> Binder::set_query(const Query& q, Scope* parent, std::vector<BExprP>* corr)
{
    LOGOS_TRY(auto l, query(*q.left, parent, corr));
    LOGOS_TRY(auto r, query(*q.right, parent, corr));
    const char* opname = q.op == SetOp::union_ ? "UNION" : q.op == SetOp::intersect ? "INTERSECT" : "EXCEPT";
    if (l->types.size() != r->types.size()) {
        return sql_error("42601", std::format("each {} query must have the same number of columns", opname));
    }
    std::vector<SqlType> types;
    std::vector<bool> explicit_cols;
    bool cast_l = false, cast_r = false;
    for (size_t i = 0; i < l->types.size(); i++) {
        auto t = result_common_type(l->types[i], r->types[i]);
        if (!t) {
            return sql_error("42804", std::format("{} types {} and {} cannot be matched", opname, tname(l->types[i]),
                                                  tname(r->types[i])));
        }
        // An array's elements' type kept; H-R9: an unknown side takes the
        // other's mod (a range's or multirange's type is its mod: it was lost,
        // '[1,1]' not made canonical).
        // (A typmod is kept only when both sides have it: varchar(3) beside ''
        // is varchar.)
        const bool rng = t->id == TypeId::range || t->id == TypeId::multirange;
        const int32_t mod = l->types[i] == r->types[i] ? l->types[i].mod
                          : rng && l->types[i].id == TypeId::unknown ? r->types[i].mod
                          : rng && r->types[i].id == TypeId::unknown ? l->types[i].mod : -1;
        SqlType ct{t->id, mod, t->elem};
        if (collatable(ct)) {
            // G15: the columns' collations, both implicit (select_common_collation;
            // UNION ALL takes a conflict, the others fail).
            CollState st;
            const Plan* sides[2] = {l.get(), r.get()};
            for (const Plan* sp: sides) {
                const auto& side = sp->types[i];
                if (!collatable(side)) continue;
                const uint8_t how = coll_explicit_of(sp, i) ? uint8_t(CollExplicit) : uint8_t(CollImplicit);
                coll_merge(st, {side.coll == CollIndeterminate ? uint16_t(0) : side.coll, how, 0, 0, 0});
            }
            if (st.how == CollClash) {
                auto err = sql_error("42P21", std::format("collation mismatch between explicit collations \"{}\" and \"{}\"",
                                                          collation_desc(st.coll).name, collation_desc(st.coll2).name));
                // H-R10: at the right side's COLLATE (PostgreSQL's location of its column).
                if (r->kind == PK::project && i < r->exprs.size() && r->exprs[i]->coll_how == CollExplicit && r->exprs[i]->coll_pos
                    && !view_depth_) {
                    return Unexpected(with_position(std::move(err.error()), uint32_t(r->exprs[i]->coll_pos)));
                }
                return err;
            }
            explicit_cols.resize(i + 1);
            explicit_cols[i] = st.how == CollExplicit;
            if (st.how == CollConflict && !(q.op == SetOp::union_ && q.all)) {
                return sql_error_detail_hint("42P21", std::format("collation mismatch between implicit collations \"{}\" and \"{}\"",
                                                                  collation_desc(st.coll).name, collation_desc(st.coll2).name),
                                             "", "You can choose the collation by applying the COLLATE clause to one or both expressions.");
            }
            ct.coll = st.how == CollExplicit ? st.coll
                    : st.how == CollConflict || l->types[i].coll == CollIndeterminate || r->types[i].coll == CollIndeterminate
                    ? CollIndeterminate : st.coll;
        }
        types.push_back(ct);
        cast_l |= l->types[i] != ct;
        cast_r |= r->types[i] != ct;
    }
    auto conform = [&](PlanP p) -> Expected<PlanP> {
        std::vector<BExprP> cols;
        for (size_t i = 0; i < types.size(); i++) {
            LOGOS_TRY(auto c, coerce(colref(int(i), p->types[i]), types[i]));
            cols.push_back(c);
        }
        return project(p, cols, p->names);
    };
    if (cast_l) {
        LOGOS_TRY(l, conform(l));
    }
    if (cast_r) {
        LOGOS_TRY(r, conform(r));
    }
    if (!q.all) {
        for (const auto& t: types) {
            LOGOS_TRY_VOID(needs_equality(t));
        }
    }
    auto p = std::make_shared<Plan>();
    p->kind = PK::setop;
    p->setop = q.op;
    p->all = q.all;
    p->in = l;
    p->in2 = r;
    p->types = types;
    p->names = l->names;
    if (std::ranges::contains(explicit_cols, true)) {
        explicit_cols.resize(types.size());
        p->coll_explicit = std::move(explicit_cols);
    }
    return p;
}

Expected<PlanP> Binder::query(const Query& q, Scope* parent, std::vector<BExprP>* corr)
{
    // A query nests through CTEs and FROM items with large frames between
    // the expressions' checks (Q-R31: a chain of 2100 CTEs overflowed).
    if (stack_too_deep()) [[unlikely]] return stack_depth_error();
    // G16: FOR UPDATE | SHARE reads its tables by their UPDATE policies too.
    struct LockingGuard {
        bool& v;
        bool saved;
        ~LockingGuard() { v = saved; }
    } locking_guard{locking_, std::exchange(locking_, q.locking || std::exchange(view_locking_, false))};
    // WITH: its CTEs are visible in the query, each to the ones after it.
    const size_t env_size = cte_env_.size();
    std::vector<std::unique_ptr<CteDef>> defs;
    for (const auto& c: q.with) {
        if (c.dml) {
            cte_env_.resize(env_size);
            return sql_error_at("0A000", "WITH clause containing a data-modifying statement must be at the top level", uint32_t(c.pos));
        }
        for (const auto& d: defs) {
            if (d->name == c.name) {
                cte_env_.resize(env_size);
                return sql_error("42712", std::format("WITH query name \"{}\" specified more than once", c.name));
            }
        }
        auto d = std::make_unique<CteDef>();
        d->name = c.name;
        d->cols = c.cols;
        d->q = c.query.get();
        d->recursive = q.recursive;
        d->parent = parent;
        d->corr = corr;
        d->env = cte_env_;
        cte_env_.push_back(d.get());
        defs.push_back(std::move(d));
    }
    auto r = [&]() -> Expected<PlanP> {
        if (q.op != SetOp::none) {
            LOGOS_TRY(auto p, set_query(q, parent, corr));
            // ORDER BY and LIMIT of a set operation: its output columns.
            if (!q.order.empty()) {
                auto srt = std::make_shared<Plan>();
                srt->kind = PK::sort;
                srt->in = p;
                srt->types = p->types;
                srt->names = p->names;
                for (const auto& o: q.order) {
                    int col = -1;
                    LOGOS_TRY_VOID(no_other_constant(*o.expr, "ORDER BY"));
                    if (is_int_literal(*o.expr)) {
                        const long n = std::strtol(o.expr->text.c_str(), nullptr, 10);
                        if (n < 1 || size_t(n) > p->types.size()) {
                            return sql_error("42P10", std::format("ORDER BY position {} is not in select list", n));
                        }
                        col = int(n - 1);
                    }
                    else if (o.expr->kind == EK::column && o.expr->qual.empty()) {
                        for (size_t i = 0; i < p->names.size(); i++) {
                            if (p->names[i] == o.expr->text) {
                                col = int(i);
                                break;
                            }
                        }
                    }
                    if (col < 0) {
                        return sql_error("0A000", "invalid UNION/INTERSECT/EXCEPT ORDER BY clause");
                    }
                    LOGOS_TRY_VOID(key_collation_ok(*colref(col, p->types[size_t(col)]), 0));   // G15
                    srt->exprs.push_back(colref(col, p->types[size_t(col)]));
                    srt->desc.push_back(o.desc);
                    srt->nulls_first.push_back(o.nulls == 0 ? o.desc : o.nulls == 1);
                }
                p = srt;
            }
            if (q.limit || q.offset) {
                auto l = std::make_shared<Plan>();
                l->kind = PK::limit;
                l->in = p;
                l->types = p->types;
                l->names = p->names;
                if (q.with_ties) {
                    if (q.order.empty()) return sql_error("42601", "WITH TIES cannot be specified without ORDER BY clause");
                    l->with_ties = true;
                    l->exprs = p->exprs;   // the sort's: its columns
                }
                Scope none;
                if (q.limit) {
                    LOGOS_TRY(l->limit, expr(*q.limit, none));
                    LOGOS_TRY(l->limit, coerce(l->limit, SqlType{TypeId::int8}));
                }
                if (q.offset) {
                    LOGOS_TRY(l->offset, expr(*q.offset, none));
                    LOGOS_TRY(l->offset, coerce(l->offset, SqlType{TypeId::int8}));
                }
                p = l;
            }
            return p;
        }
        if (q.is_values) {
            const size_t width = q.values[0].size();
            std::vector<std::vector<BExprP>> rows;
            Scope s;
            s.parent = parent;
            s.corr = corr;
            s.no_aggs = "VALUES";
            for (const auto& row: q.values) {
                if (row.size() != width) {
                    return sql_error("42601", "VALUES lists must all be the same length");
                }
                std::vector<BExprP> r;
                for (const auto& e: row) {
                    LOGOS_TRY(auto b, expr(*e, s));
                    r.push_back(b);
                }
                rows.push_back(std::move(r));
            }
            auto p = std::make_shared<Plan>();
            p->kind = PK::values;
            for (size_t c = 0; c < width; c++) {
                std::vector<BExprP> col;
                for (auto& r: rows) col.push_back(r[c]);
                LOGOS_TRY(col, unify(std::move(col), "VALUES"));
                for (size_t i = 0; i < rows.size(); i++) rows[i][c] = col[i];
                SqlType ct = col[0]->type;
                if (collatable(ct)) {
                    // H-R10: the column's collation over its rows (select_common_collation:
                    // explicit ones that differ fail, implicit ones that differ leave none).
                    CollState st;
                    for (const auto& x: col) coll_merge(st, coll_state(*x));
                    if (st.how == CollClash) {
                        auto err = sql_error("42P21", std::format("collation mismatch between explicit collations \"{}\" and \"{}\"",
                                                                  collation_desc(st.coll).name, collation_desc(st.coll2).name));
                        if (st.pos2 && !view_depth_) return Unexpected(with_position(std::move(err.error()), uint32_t(st.pos2)));
                        return err;
                    }
                    ct.coll = st.how == CollConflict ? CollIndeterminate : st.coll;
                    if (st.how == CollExplicit) {
                        p->coll_explicit.resize(width);
                        p->coll_explicit[c] = true;
                    }
                }
                p->types.push_back(ct);
                p->names.push_back(std::format("column{}", c + 1));
            }
            p->rows = std::move(rows);
            if (!q.order.empty() || q.limit || q.offset) {
                return sql_error("0A000", "ORDER BY and LIMIT of VALUES are not supported");
            }
            return p;
        }
        return select(q, parent, corr);
    }();
    cte_env_.resize(env_size);
    return r;
}

Expected<PlanP> Binder::bind_query(const Query& q)
{
    return query(q, nullptr, nullptr);
}

Expected<BExprP> Binder::array_assignment(BExprP a, BExprP v, std::span<const ast::ExprP> subs, const std::string& col, Scope& s)
{
    if (a->type.id != TypeId::array) {
        return sql_error("42804", std::format("cannot subscript type {} because it does not support subscripting", tname(a->type)));
    }
    const bool slice = std::ranges::any_of(subs, [](const auto& x) { return x->star; });
    if (subs.size() > size_t(MaxArrayDims)) {
        return sql_error("54000", std::format("number of array dimensions ({}) exceeds the maximum allowed ({})", subs.size(), MaxArrayDims));
    }
    {
        const SqlType want = slice ? a->type : a->type.element();
        auto c = coerce_assign(v, want, col);
        if (!c && sqlstate(c.error()) == "42804") {   // transformAssignmentSubscripts' words
            auto err = sql_error_detail_hint("42804", std::format("subscripted assignment to \"{}\" requires type {} but expression is of type {}", col,
                                                                     tname(want), tname(v->type)),
                                                "", "You will need to rewrite or cast the expression.");
            if (subs.empty() || !subs[0]->pos) return err;
            return Unexpected(with_position(std::move(err.error()), uint32_t(subs[0]->pos)));
        }
        LOGOS_TRY(v, std::move(c));
    }
    std::vector<BExprP> args{a, v};
    auto bound = [&](const ast::ExprP& x) -> Expected<BExprP> {
        if (!x) return constant(Value::of_int(TypeId::int8, ArrayNoBound), SqlType{TypeId::int8});
        LOGOS_TRY(auto i, expr(*x, s));
        return subscript_int(i);
    };
    for (const auto& xp: subs) {
        const auto& x = *xp;
        if (slice && !x.star) {   // i as 1:i
            args.push_back(constant(Value::of_int(TypeId::int4, 1), SqlType{TypeId::int4}));
            LOGOS_TRY(auto i, bound(x.args[0]));
            args.push_back(i);
            continue;
        }
        LOGOS_TRY(auto lo, bound(x.args[0]));
        args.push_back(lo);
        if (slice) {
            LOGOS_TRY(auto hi, bound(x.args[1]));
            args.push_back(hi);
        }
    }
    return call(slice ? Fn::array_set_slice : Fn::array_set, a->type, std::move(args));
}

Expected<BExprP> Binder::bind_array_assignment(SqlType type, BExprP v, std::span<const ast::ExprP> subs, const std::string& col,
                                               BExprP base)
{
    Scope s;
    s.no_aggs = "VALUES";
    // H-R8: t(a[1], a[2]): the earlier item's array the later's base.
    if (!base) base = constant(Value::null_of(type.id), type);
    return array_assignment(std::move(base), std::move(v), subs, col, s);
}

// G12: generate_subscripts(a, d[, reverse]) as generate_series(lower, upper)
// (reverse, a constant: (upper, lower, -1)); false: not its arguments.
Expected<bool> Binder::subscripts_as_series(std::vector<BExprP>& args)
{
    if (args[0]->type.id != TypeId::array || !(is_unknown(args[1]) || is_integer(args[1]->type.id))) return false;
    LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::int4}));
    bool reverse = false;
    if (args.size() == 3) {
        if (!(is_unknown(args[2]) || args[2]->type.id == TypeId::boolean)) return false;
        LOGOS_TRY(args[2], coerce(args[2], SqlType{TypeId::boolean}));
        if (args[2]->kind != BK::constant) return sql_error("0A000", "generate_subscripts' reverse must be a constant here");
        reverse = !args[2]->val.null && args[2]->val.b;
    }
    const SqlType i4{TypeId::int4};
    auto lo = call(Fn::array_lower, i4, {args[0], args[1]});
    auto hi = call(Fn::array_upper, i4, {args[0], args[1]});
    if (reverse) args = {hi, lo, constant(Value::of_int(TypeId::int4, -1), i4)};
    else args = {lo, hi};
    return true;
}

Expected<BExprP> Binder::bind_scalar(const Expr& e, const char* what)
{
    Scope s;
    s.no_aggs = what;
    return expr(e, s);
}

Expected<BExprP> Binder::bind_over_tables(const Expr& e, const Table& t, const std::string& alias, const std::string& alias2)
{
    Scope s;
    s.no_aggs = "ON CONFLICT DO UPDATE";
    const int n = int((target_view ? *target_view->table : t).cols.size());
    // G7b2: `excluded`'s columns too (PostgreSQL's)
    LOGOS_TRY_VOID(push_target(s, t, alias, 0, target_read));
    LOGOS_TRY_VOID(push_target(s, t, alias2, n, target_read));
    s.width = 2 * n;
    return expr(e, s);
}

Expected<Binder::Returning> Binder::bind_returning(std::span<const SelectItem> items, const Table& t, const std::string& alias)
{
    Scope s;
    s.no_aggs = "RETURNING";
    LOGOS_TRY_VOID(push_target(s, t, alias, 0, target_read));   // G7b2
    const Rel& rel = s.rels[0];
    if (returning_extra) {
        Rel x;
        x.alias = returning_extra->alias;
        x.cols = returning_extra->cols;
        x.types = returning_extra->types;
        x.hidden.assign(x.cols.size(), false);
        x.offset = s.width;
        s.width += int(x.cols.size());
        for (size_t c = 0; c < x.cols.size(); c++) s.star.emplace_back(1, int(c));
        s.rels.push_back(std::move(x));
    }
    Returning r;
    for (const auto& it: items) {
        if (it.star) {
            if (!it.star_qual.empty() && !qual_matches(s.rels[0], it.star_qual)) {
                return it.pos && !view_depth_ ? Unexpected(with_position(std::move(missing_rte(it.star_qual, s).error()), uint32_t(it.pos)))
                                                  : missing_rte(it.star_qual, s);
            }
            const Rel& tr = s.rels[0];
            for (size_t c = 0; c < tr.cols.size(); c++) {
                BExprP e;
                if (!tr.exprs.empty()) {
                    tr.mark(c);
                    e = tr.exprs[c];
                }
                else {
                    e = mk(BK::column, tr.types[c]);
                    e->index = int(c);
                    set_key(*e);
                }
                r.exprs.push_back(e);
                r.names.push_back(tr.cols[c]);
                r.types.push_back(tr.types[c]);
            }
            continue;
        }
        LOGOS_TRY(auto e, expr(*it.expr, s));
        r.names.push_back(it.alias.empty() ? col_name(*e, *it.expr) : it.alias);
        r.types.push_back(e->type.id == TypeId::unknown ? SqlType{TypeId::text} : e->type);
        if (e->type.id == TypeId::unknown) {
            LOGOS_TRY(e, coerce(e, SqlType{TypeId::text}));
        }
        r.exprs.push_back(e);
    }
    (void)rel;
    return r;
}

namespace {

const Expr* first_subquery_of(const Expr& e)
{
    if (e.kind == EK::in_query || e.kind == EK::exists || e.kind == EK::subquery) return &e;
    for (const auto& a: e.args) {
        if (const Expr* q = a ? first_subquery_of(*a) : nullptr) return q;
    }
    if (const Expr* q = e.else_ ? first_subquery_of(*e.else_) : nullptr) return q;
    return e.filter ? first_subquery_of(*e.filter) : nullptr;
}

bool has_subquery(const Expr& e)
{
    return first_subquery_of(e) != nullptr;
}

}

const ast::Expr* first_subquery(const ast::Expr& e)
{
    return first_subquery_of(e);
}

bool expr_has_subquery(const ast::Expr& e)
{
    return has_subquery(e);
}

Expected<BExprP> Binder::domain_checked(BExprP v, const UserType& d, int mode)
{
    std::vector<const UserType*> chain{&d};
    std::vector<std::shared_ptr<const UserType>> keep;
    while (chain.front()->parent) {
        auto p = st_.user_type_by_rid(chain.front()->parent);
        if (!p) break;
        keep.push_back(p);
        chain.insert(chain.begin(), p.get());
    }
    Table pt;
    pt.name = d.name;
    Column vc;
    vc.name = "value";
    vc.type = mode ? v->type.element() : v->type;
    pt.cols.push_back(vc);
    auto c = mk(BK::call, mode == 2 ? SqlType{TypeId::boolean} : v->type);
    c->fn = Fn::domain_check;
    c->name = d.name;
    c->index = mode;
    if (collatable(c->type) && d.base.coll && d.base.coll != CollIndeterminate) {
        // G15: a domain's COLLATE the coercion's (CoerceToDomain's typcollation), implicit.
        c->type.coll = d.base.coll;
        c->coll = v->type.coll;
        c->coll_set = true;
    }
    c->args.push_back(std::move(v));
    for (const auto* x: chain) {
        c->flag = c->flag || x->not_null;
        for (const auto& k: x->checks) {
            LOGOS_TRY(auto ce, bind_check_over(*k.expr, pt));
            c->args.push_back(ce);
            c->items.push_back(constant(Value::of_text(TypeId::text, pool_.keep(k.name)), SqlType{TypeId::text}));
        }
    }
    set_key(*c);
    return c;
}

Expected<BExprP> Binder::bind_field_assignment(SqlType type, BExprP base, const std::vector<std::string>& path, size_t k, BExprP value,
                                               const std::string& col)
{
    if (!base) base = constant(Value::null_of(type.id), type);
    const auto* tn = type.id == TypeId::record ? record_shape_name(type.mod) : nullptr;
    if (!tn) {
        return sql_error("42804", std::format("cannot assign to field \"{}\" of column \"{}\" because its type {} is not a composite type",
                                              path[k], col, tname(type)));
    }
    const auto fields = record_shape_fields(type.mod);
    size_t i = 0;
    while (i < fields.size() && fields[i].name != path[k]) i++;
    if (i == fields.size()) {
        return sql_error("42703", std::format("cannot assign to field \"{}\" of column \"{}\" because there is no such column in data type {}",
                                              path[k], col, tn->name));
    }
    auto at = constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4});
    BExprP v;
    if (k + 1 < path.size()) {
        auto sub = call(Fn::record_field, fields[i].type, {base, at});
        LOGOS_TRY(v, bind_field_assignment(fields[i].type, sub, path, k + 1, std::move(value), col));
    }
    else {
        LOGOS_TRY(v, coerce_assign(std::move(value), fields[i].type, fields[i].name));
    }
    return call(Fn::record_set, type, {base, at, v});
}

Expected<void> Binder::literal_domain_check(const BExprP& v, uint64_t domain, bool elements, ast::Pos pos)
{
    if (!v || v->kind != BK::constant) return {};
    auto d = st_.user_type_by_rid(domain);
    if (!d) return {};
    LOGOS_TRY(auto c, domain_checked(v, *d, elements ? 1 : 0));
    std::vector<Value> none;
    Ctx ctx{&st_, pool_, none, {}, {}, {}};
    if (auto r = eval(*c, RowRef{}, ctx); !r) {
        if (pos && !view_depth_) return Unexpected(with_position(std::move(r.error()), uint32_t(pos)));
        return Unexpected(std::move(r.error()));
    }
    return {};
}

Expected<BExprP> Binder::bind_check_over(const ast::Expr& x, const Table& t)
{
    LOGOS_TRY(auto e, bind_over_base(x, t, "", nullptr, "check constraints"));
    return boolean(e, "CHECK");
}

namespace {

struct BuiltinProc {
    std::string_view name;
    int16_t nargs, ndefaults;
    bool variadic;
};
constexpr BuiltinProc BuiltinProcs[] = {
#include "pg_builtin_procs.inc"
};

}

Unexpected missing_function(std::string_view signature, std::string_view name, size_t nargs)
{
    // func_lookup_failure_details: no function of the name, none of the
    // number of arguments (defaults and VARIADIC's), none of the types.
    const auto [lo, hi] = std::ranges::equal_range(BuiltinProcs, name, {}, &BuiltinProc::name);
    std::string_view detail = "There is no function of that name.";
    // A name qualified by a schema other than pg_catalog: no function of it
    // there, and nothing to add (PostgreSQL 19's FGC_SCHEMA_GIVEN).
    const auto call = signature.substr(0, signature.find('('));
    if (const auto dot = call.rfind('.'); dot != std::string_view::npos && call.substr(0, dot) != "pg_catalog") {
        return sql_error("42883", std::format("function {} does not exist", signature));
    }
    if (lo != hi) {
        detail = "No function of that name accepts the given number of arguments.";
        for (auto it = lo; it != hi; ++it) {
            const auto n = int64_t(nargs);
            if (it->nargs == n || (it->variadic && it->nargs <= n) || (it->nargs > n && n + it->ndefaults >= it->nargs)) {
                detail = "No function of that name accepts the given argument types.";
                break;
            }
        }
    }
    return sql_error_detail_hint("42883", std::format("function {} does not exist", signature), detail,
                                 detail.starts_with("No function of that name accepts the given argument types")
                                     ? "You might need to add explicit type casts." : "");
}

namespace {

bool immutable_in(const BExpr& e, Storage* inline_st, int depth);

// inline_function's conditions (an SQL function of one SELECT of one item, no
// FROM; not SECURITY DEFINER, SETOF, of a record, of a SET clause), its body
// bound with its arguments as parameters and by their names.
bool inlined_immutable(Storage& st, const Function& f, int depth)
{
    if (depth > 16 || f.language != "sql" || f.definer || f.setof || f.ret_void || f.trigger || !f.cols.empty() || f.body_kind == 'a') {
        return false;
    }
    auto stmts = parse_sql(f.body_kind == 'r' ? "SELECT " + f.body : f.body);
    if (!stmts || stmts->size() != 1 || (*stmts)[0]->kind != SK::select || !(*stmts)[0]->query) return false;
    const ast::Query& q = *(*stmts)[0]->query;
    if (q.op != ast::SetOp::none || q.is_values || q.items.size() != 1 || !q.items[0].expr || !q.from.empty() || q.where || !q.group.empty()
        || q.having || !q.order.empty() || q.limit || q.offset || q.distinct || !q.with.empty()) {
        return false;
    }
    Table t;
    std::vector<SqlType> params;
    for (const auto& a: f.args) {
        if (a.mode == 'o') continue;
        params.push_back(a.type);
        Column c;
        c.name = a.name;
        c.type = a.type;
        t.cols.push_back(std::move(c));
    }
    TextPool pool;
    Binder b(st, pool, params);
    auto x = b.bind_over_table(*q.items[0].expr, t, "");
    return x && immutable_in(**x, &st, depth + 1);
}

}

bool immutable_after_planning(Storage& st, const BExpr& e, int depth)
{
    return immutable_in(e, &st, depth);
}

bool immutable_expr(const BExpr& e)
{
    return immutable_in(e, nullptr, 0);
}

namespace {

bool immutable_in(const BExpr& e, Storage* inline_st, int depth)
{
    if (e.kind == BK::call) {
        switch (e.fn) {
            case Fn::now_fn: case Fn::stmt_now: case Fn::random: case Fn::uuid_random: case Fn::uuidv7:
            case Fn::array_shuffle: case Fn::array_sample: case Fn::advisory:
            case Fn::nextval: case Fn::currval: case Fn::lastval:
            case Fn::setval: case Fn::seq_last_value: case Fn::current_setting: case Fn::set_config: case Fn::session_fact:
            case Fn::relation_size: case Fn::database_size: case Fn::reg_in: case Fn::to_reg: case Fn::format_type:
            case Fn::get_userbyid: case Fn::table_is_visible: case Fn::type_is_visible: case Fn::object_visible:
            case Fn::notify: case Fn::backend_pid: case Fn::export_snapshot: case Fn::trigger_depth: case Fn::sleep: case Fn::cancel_backend: case Fn::reload_conf:
            case Fn::terminate_backend: case Fn::to_timestamp_fmt: case Fn::to_date_fmt: case Fn::age: case Fn::xid_age:
                return false;
            case Fn::user:
                if (!e.ufn) return false;
                if (e.ufn->volatility != 'i' && !(inline_st && inlined_immutable(*inline_st, *e.ufn, depth))) return false;
                break;
            case Fn::ts_fn:   // FTS4: the forms of the session's configuration are stable
                if (e.args.empty() || e.args[0]->kind != BK::constant || !tsearch::immutable(int(e.args[0]->val.i))) return false;
                break;
            default: break;
        }
    }
    if (e.kind == BK::cast && !e.args.empty()) {
        // A date's or a time's text in or out (the session's DateStyle, TimeZone): stable.
        const TypeId from = e.args[0]->type.id, to = e.type.id;
        const auto dt = [](TypeId t) { return is_datetime(t) || t == TypeId::interval; };
        if ((dt(to) && is_string(from)) || (dt(from) && is_string(to)) || (from == TypeId::timestamptz) != (to == TypeId::timestamptz)) {
            if (dt(from) || dt(to)) return false;
        }
    }
    if (e.kind == BK::exists || e.kind == BK::scalar_sub || e.kind == BK::in_sub || e.kind == BK::array_sub || e.kind == BK::srf) return false;
    for (const auto& a: e.args) {
        if (a && !immutable_in(*a, inline_st, depth)) return false;
    }
    if (e.else_ && !immutable_in(*e.else_, inline_st, depth)) return false;
    for (const auto& a: e.items) {
        if (a && !immutable_in(*a, inline_st, depth)) return false;
    }
    return true;
}

}

Expected<BExprP> Binder::bind_generated(const Table& t, size_t col, bool validate)
{
    const Column& c = t.cols[col];
    if (validate) {
        if (const ast::Expr* q = first_subquery(*c.generated)) {
            return sql_error_at("0A000", "cannot use subquery in column generation expression", uint32_t(q->pos));
        }
        // A generated column read: PostgreSQL's 42P17, at the reference.
        // H-R4: a system column other than tableoid too (cookDefault's).
        std::string bad, sys;
        ast::Pos bad_pos{}, sys_pos{};
        auto walk = [&](this auto& self, const ast::Expr& x) -> void {
            if (x.kind == ast::EK::column && bad.empty()) {
                const int i = t.find(x.text);
                if (i >= 0 && t.cols[size_t(i)].generated) {
                    bad = x.text;
                    bad_pos = x.pos;
                }
                if (i < 0 && sys.empty() && (x.text == "ctid" || x.text == "xmin" || x.text == "xmax" || x.text == "cmin" || x.text == "cmax")) {
                    sys = x.text;
                    sys_pos = x.pos;
                }
            }
            for (const auto& a: x.args) {
                if (a) self(*a);
            }
            if (x.else_) self(*x.else_);
        };
        walk(*c.generated);
        if (!sys.empty()) {
            return sql_error_at("42P17", std::format("cannot use system column \"{}\" in column generation expression", sys), uint32_t(sys_pos));
        }
        if (!bad.empty()) {
            auto err = sql_error_detail("42P17", std::format("cannot use generated column \"{}\" in column generation expression", bad),
                                        "A generated column cannot reference another generated column.");
            if (bad_pos) return Unexpected(with_position(std::move(err.error()), uint32_t(bad_pos)));
            return err;
        }
    }
    if (validate && c.gen_kind == 'v') {
        // H-R4: CheckAttributeType's for a virtual one.
        if (c.domain) return sql_error("0A000", std::format("virtual generated column \"{}\" cannot have a domain type", c.name));
        const SqlType et = c.type.id == TypeId::array ? c.type.element() : c.type;
        if (et.id == TypeId::enum_ || (et.id == TypeId::record && record_shape_name(et.mod)) || et.id == TypeId::range) {
            // A range's: the user's (an OID past FirstNormalObjectId), not a built-in one.
            const bool user = et.id != TypeId::range || range_desc(et.mod).oid >= 16384;
            if (user) {
                return sql_error_detail("0A000", std::format("virtual generated column \"{}\" cannot have a user-defined type", c.name),
                                        "Virtual generated columns that make use of user-defined types are not yet supported.");
            }
        }
    }
    LOGOS_TRY(auto e, bind_over_base(*c.generated, t, "", nullptr, "column generation expressions"));
    if (validate && c.gen_kind == 'v') {
        // H-R4: check_virtual_generated_security's: no user-defined function.
        const BExpr* user = nullptr;
        auto find = [&](this auto& self, const BExpr& x) -> void {
            if (user) return;
            if (x.kind == BK::call && x.fn == Fn::user) {
                user = &x;
                return;
            }
            for (const auto& a: x.args) {
                if (a) self(*a);
            }
            if (x.lhs) self(*x.lhs);
            if (x.else_) self(*x.else_);
            for (const auto& a: x.items) {
                if (a) self(*a);
            }
        };
        find(*e);
        if (user) {
            ast::Pos at{};
            auto where = [&](this auto& self, const ast::Expr& x) -> void {
                if (at) return;
                if (x.kind == ast::EK::func && user->ufn && x.op == user->ufn->name) {
                    at = x.pos;
                    return;
                }
                for (const auto& a: x.args) {
                    if (a) self(*a);
                }
                if (x.else_) self(*x.else_);
            };
            where(*c.generated);
            auto err = sql_error_detail("0A000", "generation expression uses user-defined function",
                                        "Virtual generated columns that make use of user-defined functions are not yet supported.");
            if (at) return Unexpected(with_position(std::move(err.error()), uint32_t(at)));
            return err;
        }
    }
    if (validate && !immutable_expr(*e)) return sql_error("42P17", "generation expression is not immutable");
    return coerce_assign(e, c.type, c.name);
}

Expected<BExprP> Binder::bind_index_part(const ast::Expr& e, const Table& t, bool predicate, bool validate, ast::Pos at)
{
    const char* what = predicate ? "index predicate" : "index expression";
    if (validate) {
        if (const ast::Expr* q = first_subquery(e)) {
            return sql_error_at("0A000", std::format("cannot use subquery in {}", what), uint32_t(q->pos));
        }
    }
    LOGOS_TRY(auto b, bind_over_base(e, t, "", nullptr, predicate ? "index predicates" : "index expressions"));
    if (predicate) {
        LOGOS_TRY(b, boolean(b, "WHERE", e.pos));
    }
    if (validate && !immutable_expr(*b)) {
        auto err = sql_error("42P17", std::format("functions in {} must be marked IMMUTABLE", what));
        if (at) return Unexpected(with_position(std::move(err.error()), uint32_t(at)));
        return err;
    }
    return b;
}

Expected<Binder::Checks> Binder::bind_checks(const Table& t)
{
    Checks r;
    // G4: the generated columns' values first, named "\x02<column>" (check_row
    // writes them into the row; the checks then see them).
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (!t.cols[i].generated) continue;
        LOGOS_TRY(auto e, bind_generated(t, i, false));
        r.emplace_back(std::format("\x02{}", i), e);
    }
    // G3b: the columns' domains' constraints first (a domain's base domain's
    // before its own), named "\x01<domain>\x01<constraint>" (empty: NOT NULL).
    for (size_t i = 0; i < t.cols.size(); i++) {
        const auto& col = t.cols[i];
        if (!col.domain_elem) continue;
        auto d = st_.user_type_by_rid(col.domain_elem);
        if (!d) continue;
        auto v = mk(BK::column, col.type);
        v->index = int(i);
        set_key(*v);
        LOGOS_TRY(auto e, domain_checked(v, *d, 2));
        r.emplace_back(std::format("\x01{}\x01", d->name), e);
    }
    for (const auto& col: t.cols) {
        if (!col.domain) continue;
        std::vector<std::shared_ptr<const UserType>> chain;
        for (auto d = st_.user_type_by_rid(col.domain); d; d = d->parent ? st_.user_type_by_rid(d->parent) : nullptr) {
            chain.insert(chain.begin(), d);
        }
        // (H-R3: an array's elements: their domain's checks, by domain_check.)
        for (const auto& d: chain) {
            auto one = [&](const ast::ExprP& check, const std::string& name) -> Expected<void> {
                LOGOS_TRY(auto e, bind_check_over(*domain_check_over(check, col.name), t));
                // PostgreSQL's messages name the column's domain (a base domain's checks too).
                r.emplace_back(std::format("\x01{}\x01{}", chain.back()->name, name), e);
                return {};
            };
            if (d->not_null) { LOGOS_TRY_VOID(one(nullptr, "")); }
            for (const auto& c: d->checks) { LOGOS_TRY_VOID(one(c.expr, c.name)); }
        }
    }
    for (const auto& c: t.checks) {
        if (has_subquery(*c.expr)) {
            return sql_error("0A000", "cannot use subquery in check constraint");
        }
        Scope s;
        s.no_aggs = "check constraints";
        Rel rel;
        rel.alias = t.name;
        rel.schema = st_.schema_name(t.schema);
        for (const auto& col: t.cols) {
            rel.cols.push_back(col.name);
            rel.types.push_back(col.type);
        }
        rel.hidden.assign(rel.cols.size(), false);
        s.width = int(rel.cols.size());
        s.rels.push_back(std::move(rel));
        LOGOS_TRY(auto e, expr(*c.expr, s));
        LOGOS_TRY(e, boolean(e, "CHECK"));
        r.emplace_back(c.name, e);
    }
    return r;
}

// G7b2: a relation the statement reads, as the current user (a view's: as its owner).
void Binder::need_relation(uint64_t rid, char kind, std::string_view what, std::string_view name, std::shared_ptr<const Table> t,
                           std::shared_ptr<std::vector<uint8_t>> read)
{
    if (!st_.has_roles() && !collect_relations) return;   // the bootstrap superuser alone (a role made: plans bound again)
    PermNeed n;
    n.rid = rid;
    n.kind = kind;
    n.what = what;
    n.name = name;
    n.privs = priv::select;
    // FOR UPDATE | SHARE: UPDATE of a column too (ACL_SELECT_FOR_UPDATE).
    if (locking_ && kind == 'r') n.privs |= priv::update;
    n.read = std::move(read);
    n.table = std::move(t);
    if (auto as = perm_as()) n.as = *as;
    perms.push_back(std::move(n));
}

// CL8: a relation named through its schema needs the schema's USAGE
// (PostgreSQL's LookupExplicitNamespace); a view's own names were looked up
// at its creation. pg_catalog and information_schema: PUBLIC's.
void Binder::need_schema(uint64_t schema, uint32_t pos)
{
    if (!st_.has_roles() || !perm_as_.empty()) return;
    const std::string name = st_.schema_name(schema);
    if (name == "pg_catalog" || name == "information_schema" || Storage::is_temp_schema(name)) return;
    if (std::ranges::any_of(perms, [&](const PermNeed& x) { return x.kind == 'n' && x.rid == schema; })) return;
    PermNeed n;
    n.rid = schema;
    n.kind = 'n';
    n.what = "schema";
    n.name = name;
    n.privs = priv::usage;
    n.pos = pos ? pos : 1;
    perms.push_back(std::move(n));
}

void Binder::need_literal_schema(const BExpr& lit)
{
    if (!st_.has_roles() || !perm_as_.empty() || lit.val.null) return;
    const auto parts = name_parts(lit.val.s);
    if (parts.size() != 2) return;
    auto o = st_.schema_oid(parts[0]);
    if (!o) return;
    const auto it = literal_pos_.find(&lit);
    need_schema(*o, it != literal_pos_.end() ? uint32_t(it->second.second) : 0);
}

void Binder::need_function(const Function& f)
{
    if (!temp_function && Storage::is_temp_id(f.oid)) temp_function = &f;
    if (!st_.has_roles()) return;
    PermNeed n;
    n.rid = f.oid;
    n.kind = 'f';
    n.what = f.kind == 'p' ? "procedure" : "function";
    n.name = f.name;
    n.privs = priv::execute;
    if (auto as = perm_as()) n.as = *as;
    perms.push_back(std::move(n));
}

Expected<BExprP> Binder::bind_over_table(const Expr& e, const Table& t, const std::string& alias,
                                         std::shared_ptr<std::vector<uint8_t>> used, const char* clause)
{
    Scope s;
    s.no_aggs = clause;
    LOGOS_TRY_VOID(push_target(s, t, alias, 0, used ? std::move(used) : target_read));   // G7b2: the target's columns read
    return expr(e, s);
}

// N-R5: an expression of the table itself (a generation expression, a check,
// an index's, a policy's): over its own columns, whatever view the statement
// writes through (bind_over_table names them as the view does).
Expected<BExprP> Binder::bind_over_base(const Expr& e, const Table& t, const std::string& alias,
                                        std::shared_ptr<std::vector<uint8_t>> used, const char* clause)
{
    auto tv = std::exchange(target_view, nullptr);
    auto r = bind_over_table(e, t, alias, std::move(used), clause);
    target_view = std::move(tv);
    return r;
}

Expected<void> Binder::push_target(Scope& s, const Table& t, const std::string& alias, int offset, std::shared_ptr<std::vector<uint8_t>> used,
                                   std::vector<BExprP>* quals)
{
    const TargetView* tv = target_view.get();
    const Table& bt = tv ? *tv->table : t;
    Rel rel;
    rel.alias = alias.empty() ? bt.name : alias;
    if (alias.empty()) rel.schema = st_.schema_name(bt.schema);
    for (const auto& c: bt.cols) {
        rel.cols.push_back(c.name);
        rel.types.push_back(c.type);
    }
    rel.hidden.assign(rel.cols.size(), false);
    rel.offset = offset;
    // H-R4: its tableoid (a generation expression's, a check's); a table not
    // yet made has none (its 1 a placeholder: the definition's check only).
    rel.table_oid = bt.oid ? st_.pg_oid(bt.oid) : 0;
    if (!rel.table_oid) rel.table_oid = 1;
    const int width = offset + int(bt.cols.size());
    s.width = std::max(s.width, width);
    if (!tv) {
        rel.used = std::move(used);
        s.rels.push_back(std::move(rel));
        return {};
    }
    // P1a: the table's row named as the innermost view names it, then each
    // level's columns over it (PostgreSQL's ReplaceVarsFromTargetList), the
    // view's relations and functions as its owner's.
    rel.alias = tv->levels.back().ref;
    rel.schema = tv->levels.back().ref_schema;
    std::vector<BExprP> qs(tv->levels.size());
    for (size_t l = tv->levels.size(); l-- > 0;) {
        const ViewLevel& lv = tv->levels[l];
        const ast::Query& q = *lv.view->query;
        if (level_used_) {
            rel.used = std::make_shared<std::vector<uint8_t>>(rel.cols.size(), uint8_t(0));
            (*level_used_)[l] = rel.used;
        }
        Scope ls;
        ls.no_aggs = "a view's select list";
        ls.width = width;
        ls.rels.push_back(std::move(rel));
        Rel next;
        auto saved = cte_env_;
        cte_env_.clear();
        view_depth_++;
        perm_as_.push_back(lv.view->security_invoker() ? AsInvoker : st_.owner_of(lv.view->oid));
        auto bound = [&]() -> Expected<void> {
            for (const auto& it: q.items) {
                if (!it.expr) {   // '*': the relation's columns
                    const Rel& in = ls.rels[0];
                    for (size_t c = 0; c < in.cols.size(); c++) {
                        in.mark(c);
                        next.types.push_back(in.types[c]);
                        next.exprs.push_back(in.exprs.empty() ? colref(in.offset + int(c), in.types[c], in.alias + "." + in.cols[c]) : in.exprs[c]);
                    }
                    continue;
                }
                LOGOS_TRY(auto e, expr(*it.expr, ls));
                if (e->type.id == TypeId::unknown) { LOGOS_TRY(e, coerce(e, SqlType{TypeId::text})); }
                next.types.push_back(e->type);
                next.exprs.push_back(std::move(e));
            }
            if (q.where && quals) { LOGOS_TRY(qs[l], expr(*q.where, ls)); }
            return {};
        }();
        perm_as_.pop_back();
        view_depth_--;
        cte_env_ = std::move(saved);
        LOGOS_TRY_VOID(std::move(bound));
        next.cols = lv.cols;
        next.cols.resize(next.exprs.size());
        next.hidden.assign(next.cols.size(), false);
        next.offset = offset;
        if (l) {
            next.alias = tv->levels[l - 1].ref;
            next.schema = tv->levels[l - 1].ref_schema;
        }
        else {
            next.alias = alias.empty() ? lv.view->name : alias;
            if (alias.empty()) next.schema = st_.schema_name(lv.view->schema);
        }
        rel = std::move(next);
    }
    rel.used = std::move(used);
    s.rels.push_back(std::move(rel));
    if (quals) *quals = std::move(qs);
    return {};
}

Expected<std::vector<BExprP>> Binder::target_view_quals()
{
    Scope s;
    std::vector<BExprP> qs;
    LOGOS_TRY_VOID(push_target(s, *target_view->table, "", 0, nullptr, &qs));
    return qs;
}

Expected<std::vector<std::shared_ptr<std::vector<uint8_t>>>> Binder::target_view_reads()
{
    std::vector<std::shared_ptr<std::vector<uint8_t>>> r(target_view->levels.size());
    level_used_ = &r;
    Scope s;
    std::vector<BExprP> qs;
    auto ok = push_target(s, *target_view->table, "", 0, nullptr, &qs);
    level_used_ = nullptr;
    LOGOS_TRY_VOID(std::move(ok));
    return r;
}

// P1a: one level of an automatically updatable view (PostgreSQL's
// view_query_is_auto_updatable, view_col_is_auto_updatable).
const char* Binder::view_level(const View& v, bool check_cols, ViewLevel& out)
{
    const ast::Query& q = *v.query;
    out.view = &v;
    if (q.distinct || !q.distinct_on.empty()) return "Views containing DISTINCT are not automatically updatable.";
    if (!q.group.empty() || !q.grouping_sets.empty()) return "Views containing GROUP BY are not automatically updatable.";
    if (q.having) return "Views containing HAVING are not automatically updatable.";
    if (q.op != SetOp::none) return "Views containing UNION, INTERSECT, or EXCEPT are not automatically updatable.";
    if (!q.with.empty()) return "Views containing WITH are not automatically updatable.";
    if (q.limit || q.offset) return "Views containing LIMIT or OFFSET are not automatically updatable.";
    constexpr const char* not_single = "Views that do not select from a single table or view are not automatically updatable.";
    // The relation it reads.
    std::shared_ptr<const Table> rt;
    if (!q.is_values && q.from.size() == 1 && q.from[0]->kind == ast::TableRef::K::table) {
        const auto& f = *q.from[0];
        out.key = st_.resolve(f.schema, f.name);
        if (auto t = st_.table(out.key); t && !t->matview()) rt = t;
        else if (st_.view(out.key)) {
            auto vt = view_table(st_, out.key);
            if (vt) rt = *vt;
        }
        out.ref = f.alias.empty() ? f.name : f.alias;
        if (f.alias.empty() && rt) out.ref_schema = st_.schema_name(rt->schema);
    }
    // Its aggregates, window functions, set-returning functions: its items
    // bound over the relation (over none, read from the text).
    std::vector<AggSpec> aggs;
    std::vector<WinSpec> wins;
    std::vector<SrfCall> srfs;
    bool grouping = false;
    if (rt) {
        Scope ls;
        ls.aggs = &aggs;
        ls.wins = &wins;
        ls.srfs = &srfs;
        ls.has_grouping = &grouping;
        ls.named_windows = &q.windows;
        Rel r;
        r.alias = out.ref;
        r.schema = out.ref_schema;
        for (const auto& c: rt->cols) {
            r.cols.push_back(c.name);
            r.types.push_back(c.type);
        }
        r.hidden.assign(r.cols.size(), false);
        ls.width = int(r.cols.size());
        ls.rels.push_back(std::move(r));
        for (const auto& it: q.items) {
            if (it.expr) (void)expr(*it.expr, ls);
        }
    }
    else {
        auto walk = [&](auto& self, const Expr& e) -> void {
            if (e.over) wins.emplace_back();
            else if (e.kind == EK::func && sql_agg_of(e.op)) aggs.emplace_back();
            for (const auto& a: e.args) {
                if (a) self(self, *a);
            }
            if (e.else_) self(self, *e.else_);
        };
        for (const auto& it: q.items) {
            if (it.expr) walk(walk, *it.expr);
        }
    }
    if (!aggs.empty()) return "Views that return aggregate functions are not automatically updatable.";
    if (!wins.empty()) return "Views that return window functions are not automatically updatable.";
    if (!srfs.empty()) return "Views that return set-returning functions are not automatically updatable.";
    if (!rt) return not_single;
    // Its columns: a bare column of the relation each, or why not.
    // (A view being made, CREATE VIEW's: its names from its text.)
    auto shape = st_.view(rel_key(v.schema, v.name)) == &v ? view_table(st_, rel_key(v.schema, v.name)) : Expected<std::shared_ptr<Table>>{};
    bool any = false;
    auto add = [&](std::string name, int src, const char* why) {
        const size_t k = out.cols.size();
        if (shape && *shape && k < (*shape)->cols.size()) name = (*shape)->cols[k].name;
        else if (k < v.cols.size()) name = v.cols[k];
        out.cols.push_back(std::move(name));
        out.src.push_back(src);
        out.why.push_back(src >= 0 ? nullptr : why);
        any = any || src >= 0;
    };
    for (size_t i = 0; i < q.items.size(); i++) {
        const Expr* e = q.items[i].expr.get();
        if (!e) {   // '*' (a view's text keeps it): the relation's columns
            for (size_t c = 0; c < rt->cols.size(); c++) add(rt->cols[c].name, int(c), nullptr);
            continue;
        }
        std::string name = !q.items[i].alias.empty() ? q.items[i].alias : e->kind == EK::column ? e->text : std::string("?column?");
        int src = -1;
        const char* why = "View columns that are not columns of their base relation are not updatable.";
        if (e && e->kind == EK::column) {
            const bool ours = e->qual.empty() || e->qual == out.ref || (!out.ref_schema.empty() && e->qual == out.ref_schema + "." + out.ref);
            if (ours) {
                if (const int c = rt->find(e->text); c >= 0) src = c;
                else if (e->text == "ctid" || e->text == "xmin" || e->text == "xmax" || e->text == "cmin" || e->text == "cmax"
                         || e->text == "tableoid") {
                    why = "View columns that refer to system columns are not updatable.";
                }
                else if (e->qual.empty() && e->text == out.ref) {
                    why = "View columns that return whole-row references are not updatable.";
                }
            }
        }
        add(std::move(name), src, why);
    }
    if (check_cols && !any) return "Views that have no updatable columns are not automatically updatable.";
    return nullptr;
}

namespace {

Unexpected view_not_updatable_error(const View& v, char cmd, const char* why)
{
    switch (cmd) {
        case 'i':
            return sql_error_detail_hint("55000", std::format("cannot insert into view \"{}\"", v.name), why,
                                         "To enable inserting into the view, provide an INSTEAD OF INSERT trigger or an unconditional ON INSERT DO INSTEAD rule.");
        case 'u':
            return sql_error_detail_hint("55000", std::format("cannot update view \"{}\"", v.name), why,
                                         "To enable updating the view, provide an INSTEAD OF UPDATE trigger or an unconditional ON UPDATE DO INSTEAD rule.");
        default:
            return sql_error_detail_hint("55000", std::format("cannot delete from view \"{}\"", v.name), why,
                                         "To enable deleting from the view, provide an INSTEAD OF DELETE trigger or an unconditional ON DELETE DO INSTEAD rule.");
    }
}

}

const char* view_not_updatable(Storage& st, const View& v, bool check_cols)
{
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    ViewLevel lv;
    return b.view_level(v, check_cols, lv);
}

namespace {

int updatable_events(Storage& st, std::string_view key, bool include_triggers, const std::vector<int>* cols, int depth)
{
    constexpr int all = 8 | 4 | 16;
    if (auto t = st.table(key)) return t->matview() ? 0 : all;
    const View* v = st.view(key);
    if (!v || depth > 100) return 0;
    int events = 0;
    if (include_triggers) {
        for (const auto& tr: v->triggers) {
            if (tr.timing != 'i') continue;
            if (tr.events & ast::TrigInsert) events |= 8;
            if (tr.events & ast::TrigUpdate) events |= 4;
            if (tr.events & ast::TrigDelete) events |= 16;
        }
        if (events == all) return events;
    }
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    ViewLevel lv;
    if (b.view_level(*v, false, lv)) return events;
    std::vector<int> updatable;   // the relation's columns of the view's updatable ones asked
    for (size_t c = 0; c < lv.src.size(); c++) {
        if (lv.src[c] >= 0 && (!cols || std::ranges::find(*cols, int(c)) != cols->end())) updatable.push_back(lv.src[c]);
    }
    int auto_events = updatable.empty() ? 16 : all;   // DELETE needs no column
    if (!st.table(lv.key)) auto_events &= updatable_events(st, lv.key, include_triggers, &updatable, depth + 1);
    return events | auto_events;
}

}

int relation_updatable_events(Storage& st, std::string_view key, bool include_triggers, const std::vector<int>* cols)
{
    return updatable_events(st, key, include_triggers, cols, 0);
}

Expected<std::shared_ptr<TargetView>> target_view_of(Storage& st, std::string_view key, char cmd)
{
    const View* v = key.empty() ? nullptr : st.view(key);
    if (!v) return std::shared_ptr<TargetView>();
    auto tv = std::make_shared<TargetView>();
    tv->cmd = cmd;
    LOGOS_TRY(auto shape, view_table(st, key));
    tv->shape = std::move(shape);
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    for (const View* cur = v;;) {
        if (tv->levels.size() > 100) {
            return sql_error("42P17", std::format("infinite recursion detected in rules for relation \"{}\"", cur->name));
        }
        ViewLevel lv;
        if (const char* why = b.view_level(*cur, cmd != 'd', lv)) return view_not_updatable_error(*cur, cmd, why);
        const std::string next = lv.key;
        tv->levels.push_back(std::move(lv));
        if (auto t = st.table(next)) {
            tv->table = std::move(t);
            break;
        }
        cur = st.view(next);
        // A view below with INSTEAD OF triggers of the event: they write
        // (PostgreSQL's rewriter stops at it).
        const uint8_t ev = cmd == 'i' ? ast::TrigInsert : cmd == 'u' ? ast::TrigUpdate : ast::TrigDelete;
        if (std::ranges::any_of(cur->triggers, [&](const Trigger& tr) { return tr.timing == 'i' && (tr.events & ev); })) {
            LOGOS_TRY(auto vt, view_table(st, next));
            tv->table = std::move(vt);
            tv->instead = true;
            break;
        }
    }
    for (size_t c = 0; c < tv->levels[0].src.size(); c++) {
        int i = int(c);
        for (const auto& lv: tv->levels) {
            i = lv.src[size_t(i)];
            if (i < 0) break;
        }
        tv->base.push_back(i);
    }
    return tv;
}

Expected<std::vector<int>> TargetView::written(const std::vector<int>& cols) const
{
    std::vector<int> req = cols;
    for (const auto& lv: levels) {
        for (size_t c = 0; c < lv.src.size(); c++) {
            if (lv.src[c] >= 0 || std::ranges::find(req, int(c)) == req.end()) continue;
            return sql_error_detail("0A000",
                                    std::format("cannot {} column \"{}\" of view \"{}\"", cmd == 'i' ? "insert into" : "update", lv.cols[c], lv.view->name),
                                    lv.why[c]);
        }
        for (auto& r: req) r = lv.src[size_t(r)];
    }
    return req;
}


// ---- G16: row security (docs/sql-pg-gaps-design.md)

namespace {

BExprP int8_const(int64_t v)
{
    return constant(Value::of_int(TypeId::int8, v), SqlType{TypeId::int8});
}

BExprP fact_call(SessionFact f, std::vector<BExprP> args)
{
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(f)), SqlType{TypeId::int4}));
    return call(Fn::session_fact, SqlType{TypeId::boolean}, std::move(args));
}

BExprP bool_call(Fn f, std::vector<BExprP> args)
{
    return call(f, SqlType{TypeId::boolean}, std::move(args));
}

}

BExprP bool_and(BExprP a, BExprP b)
{
    return bool_call(Fn::and_, {std::move(a), std::move(b)});
}

BExprP Binder::rls_applies_expr(const Table& t)
{
    const int64_t as = perm_as() ? int64_t(*perm_as()) : -1;
    // check_perms asks first (row_security off: the statement's error, whatever its rows).
    if (st_.has_roles()) {
        const bool seen = std::ranges::any_of(perms, [&](const PermNeed& n) {
            return n.kind == 'R' && n.rid == t.oid && n.as == (as < 0 ? std::nullopt : std::optional<uint64_t>(uint64_t(as)));
        });
        if (!seen) {
            PermNeed n;
            n.rid = t.oid;
            n.kind = 'R';
            n.name = t.name;
            if (as >= 0) n.as = uint64_t(as);
            perms.push_back(std::move(n));
        }
    }
    return fact_call(SessionFact::rls_applies, {int8_const(int64_t(t.oid)), int8_const(as)});
}

BExprP Binder::rls_member_expr(const Policy& pol)
{
    if (pol.roles.empty() || std::ranges::find(pol.roles, uint64_t(0)) != pol.roles.end()) return nullptr;   // PUBLIC
    std::vector<BExprP> args{int8_const(perm_as() ? int64_t(*perm_as()) : -1)};
    for (uint64_t r: pol.roles) args.push_back(int8_const(int64_t(r)));
    return fact_call(SessionFact::rls_member, std::move(args));
}

Expected<BExprP> Binder::rls_qual(const Table& t, const Policy& pol, bool check, const std::string& alias)
{
    const auto& e = check && pol.check_expr ? pol.check_expr : pol.using_expr;
    if (!e) return BExprP{};
    if (std::ranges::find(rls_tables_, t.oid) != rls_tables_.end()) {
        return Unexpected(unplaced(sql_error("42P17", std::format("infinite recursion detected in policy for relation \"{}\"", t.name)).error()));
    }
    rls_tables_.push_back(t.oid);
    auto r = bind_over_base(*e, t, alias, std::make_shared<std::vector<uint8_t>>(t.cols.size(), uint8_t(0)), "policy expressions");
    rls_tables_.pop_back();
    if (!r) return Unexpected(unplaced(std::move(r).error()));
    return policy_boolean(*r);
}

Expected<BExprP> Binder::bind_policy_expr(const Expr& e, const Table& t)
{
    LOGOS_TRY(auto b, bind_over_base(e, t, "", std::make_shared<std::vector<uint8_t>>(t.cols.size(), uint8_t(0)), "policy expressions"));
    return policy_boolean(b);
}

Expected<BExprP> Binder::policy_boolean(BExprP b)
{
    if (is_unknown(b)) { LOGOS_TRY(b, coerce(b, SqlType{TypeId::boolean})); }
    if (b->type.id != TypeId::boolean) {
        return sql_error("42804", std::format("argument of POLICY must be type boolean, not type {}", type_name(b->type)));
    }
    return b;
}

Expected<BExprP> Binder::rls_filter(const Table& t, std::string_view cmds, const std::string& alias)
{
    if (!t.rls) return BExprP{};
    BExprP all;
    for (char c: cmds) {
        BExprP perm;
        std::vector<BExprP> parts;
        for (const auto& pol: t.policies) {
            if (!pol.applies_to(c)) continue;
            LOGOS_TRY(auto q, rls_qual(t, pol, false, alias));
            if (!q) continue;
            auto m = rls_member_expr(pol);
            if (pol.permissive) {
                auto x = m ? bool_call(Fn::and_, {m, q}) : q;
                perm = perm ? bool_call(Fn::or_, {perm, x}) : x;
            }
            else {
                parts.push_back(m ? bool_call(Fn::or_, {bool_call(Fn::not_, {m}), q}) : q);
            }
        }
        if (!perm) parts = {constant(Value::of_bool(false), SqlType{TypeId::boolean})};
        else parts.insert(parts.begin(), perm);
        auto cp = and_all(parts);
        all = all ? bool_call(Fn::and_, {all, cp}) : cp;
    }
    if (!all) return BExprP{};
    return bool_call(Fn::or_, {bool_call(Fn::not_, {rls_applies_expr(t)}), all});
}

Expected<void> Binder::rls_checks(const Table& t, char cmd, bool select, Checks& out, char using_mark)
{
    if (!t.rls) return {};
    auto gate = [&](BExprP x) { return bool_call(Fn::or_, {bool_call(Fn::not_, {rls_applies_expr(t)}), x}); };
    auto add = [&](char c, bool force_using) -> Expected<void> {
        BExprP perm;
        std::vector<std::pair<std::string, BExprP>> restr;
        for (const auto& pol: t.policies) {
            if (!pol.applies_to(c)) continue;
            LOGOS_TRY(auto q, rls_qual(t, pol, !force_using, ""));
            if (!q) continue;
            auto m = rls_member_expr(pol);
            if (pol.permissive) {
                auto x = m ? bool_call(Fn::and_, {m, q}) : q;
                perm = perm ? bool_call(Fn::or_, {perm, x}) : x;
            }
            else {
                restr.emplace_back(pol.name, m ? bool_call(Fn::or_, {bool_call(Fn::not_, {m}), q}) : q);
            }
        }
        const std::string mark = using_mark ? std::string{'\x03', using_mark} : std::string("\x03");
        out.emplace_back(mark, gate(perm ? perm : constant(Value::of_bool(false), SqlType{TypeId::boolean})));
        if (!perm) return {};
        for (auto& [n, x]: restr) out.emplace_back(mark + n, gate(x));
        return {};
    };
    LOGOS_TRY_VOID(add(cmd, using_mark != 0));
    if (select) { LOGOS_TRY_VOID(add('r', true)); }
    return {};
}


// ---- arrays (docs/sql-pg-compat-design.md, P1)

namespace {

// An array's element type for an element of type `t`: its own (unknown: text).
SqlType elem_type_of(SqlType t)
{
    return t.id == TypeId::unknown ? SqlType{TypeId::text} : SqlType{t.id, t.mod};
}

}

Expected<BExprP> Binder::array_expr(const Expr& e, Scope& s)
{
    if (e.kind == EK::array) {
        std::vector<BExprP> xs;
        bool subarrays = false;
        for (const auto& a: e.args) {
            LOGOS_TRY(auto x, expr(*a, s));
            subarrays |= x->type.id == TypeId::array;
            xs.push_back(std::move(x));
        }
        if (subarrays) {
            // G12: ARRAY[ARRAY[...], ...]: one dimension more, of the subarrays' type.
            for (auto& x: xs) {
                if (x->type.id == TypeId::array && x->type.elem == TypeId::unknown) {
                    // ARRAY[] inside: of its siblings' type (set below).
                    continue;
                }
                if (x->type.id != TypeId::array && !is_unknown(x)) {
                    return sql_error("42804", std::format("ARRAY types {} and {} cannot be matched", tname(x->type),
                                                          tname(std::ranges::find_if(xs, [](const auto& y) { return y->type.id == TypeId::array; })->get()->type)));
                }
            }
            std::vector<BExprP> typed;
            for (auto& x: xs) {
                if (!(x->type.id == TypeId::array && x->type.elem == TypeId::unknown)) typed.push_back(x);
            }
            if (typed.empty()) return sql_error("42P18", "cannot determine type of empty array");
            LOGOS_TRY(typed, unify(std::move(typed), "ARRAY"));
            const SqlType at = typed[0]->type;
            for (auto& x: xs) {
                LOGOS_TRY(x, coerce(x, at));
            }
            return call(Fn::array_ctor, at, std::move(xs));
        }
        SqlType t{TypeId::unknown};
        if (!xs.empty()) {
            LOGOS_TRY(xs, unify(std::move(xs), "ARRAY"));
            t = elem_type_of(xs[0]->type);
        }
        // ARRAY[] has no element type until a cast gives it one (PostgreSQL:
        // "cannot determine type of empty array" without the cast).
        return call(Fn::array_ctor, SqlType::array_of(t), std::move(xs));
    }
    if (e.kind == EK::subscript) {
        // G12: a chain a[i][j]... is one subscript of an array (PostgreSQL's
        // A_Indirection); a jsonb's are applied one by one.
        std::vector<const ast::Expr*> chain;
        const ast::Expr* base = &e;
        while (base->kind == EK::subscript && (chain.empty() || !base->parens)) {
            chain.push_back(base);
            base = base->args[0].get();
        }
        std::ranges::reverse(chain);
        LOGOS_TRY(auto a, expr(*base, s));
        if (a->type.id == TypeId::array) {
            if (chain.size() > size_t(MaxArrayDims)) {   // H-R8: transformContainerSubscripts' (no position)
                return Unexpected(unplaced(sql_error("54000", std::format("number of array dimensions ({}) exceeds the maximum allowed ({})",
                                                                          chain.size(), MaxArrayDims)).error()));
            }
            auto index = [&](const ast::ExprP& x, int32_t open) -> Expected<BExprP> {
                if (!x) return constant(Value::of_int(TypeId::int4, open), SqlType{TypeId::int4});
                LOGOS_TRY(auto i, expr(*x, s));
                return subscript_int(i);
            };
            const bool slice = std::ranges::any_of(chain, [](const ast::Expr* x) { return x->star; });
            std::vector<BExprP> args{a};
            for (const auto* x: chain) {
                if (!slice) {
                    LOGOS_TRY(auto i, index(x->args[1], 1));
                    args.push_back(i);
                }
                else if (!x->star) {   // i as 1:i
                    LOGOS_TRY(auto i, index(x->args[1], 1));
                    args.push_back(constant(Value::of_int(TypeId::int4, 1), SqlType{TypeId::int4}));
                    args.push_back(i);
                }
                else {
                    LOGOS_TRY(auto lo, index(x->args[1], std::numeric_limits<int32_t>::min()));
                    LOGOS_TRY(auto hi, index(x->args[2], std::numeric_limits<int32_t>::max()));
                    args.push_back(lo);
                    args.push_back(hi);
                }
            }
            if (!slice) return call(Fn::subscript, a->type.element(), std::move(args));
            return call(Fn::array_slice, a->type, std::move(args));
        }
        for (const auto* x: chain) {
            LOGOS_TRY(a, subscript_one(a, *x, s));
        }
        return a;
    }
    // x op ANY | ALL (array)
    LOGOS_TRY(auto x, expr(*e.args[0], s));
    LOGOS_TRY(auto a, expr(*e.args[1], s));
    // The matches' operators (Q-R22): ~ ~* !~ !~* and LIKE's ~~ ~~* !~~ !~~*,
    // text against each element as text.
    LOGOS_TRY(auto ret, any_all_rest(e, x, a, s));
    return ret;
}

// A jsonb's subscript (and the errors of another type's).
Expected<BExprP> Binder::subscript_one(BExprP a, const ast::Expr& e, Scope& s)
{
    {
        if (a->type.id == TypeId::jsonb) {
            // PostgreSQL's jsonb subscript: #> of a path of one, an integer's as its text.
            if (e.star) return sql_error("42804", "jsonb subscript does not support slices");
            LOGOS_TRY(auto i, expr(*e.args[1], s));
            if (is_unknown(i) || is_string(i->type.id)) {
                LOGOS_TRY(i, coerce(i, SqlType{TypeId::text}));
            }
            else if (i->type.id == TypeId::int2 || i->type.id == TypeId::int4) {
                auto c = mk(BK::cast, SqlType{TypeId::text});
                c->args.push_back(i);
                set_key(*c);
                i = c;
            }
            else {
                return sql_error_detail_hint("42804", std::format("subscript type {} is not supported", tname(i->type)), "",
                                             "jsonb subscript must be coercible to either integer or text.");
            }
            auto path = call(Fn::array_ctor, SqlType::array_of(SqlType{TypeId::text}), {i});
            return json_call_expr(JsonFn::path, SqlType{TypeId::jsonb}, {a, path});
        }
        if (a->type.id == TypeId::name && !e.star && e.args.size() == 2) {
            // name is PostgreSQL's char[64] (pg_dump's typname[0] = '_').
            LOGOS_TRY(auto i, expr(*e.args[1], s));
            LOGOS_TRY(i, coerce(i, SqlType{TypeId::int4}));
            return call(Fn::name_byte, SqlType{TypeId::char_}, {a, i});
        }
        return sql_error("42804", std::format("cannot subscript type {} because it does not support subscripting", tname(a->type)));
    }
}

Expected<BExprP> Binder::any_all_rest(const ast::Expr& e, BExprP x, BExprP a, Scope& s)
{
    static const std::pair<std::string_view, int> matches[] = {
        {"~", AnyMatchRegex}, {"~*", AnyMatchRegex | AnyMatchFold}, {"!~", AnyMatchRegex | AnyMatchNot},
        {"!~*", AnyMatchRegex | AnyMatchFold | AnyMatchNot}, {"~~", AnyMatchLike}, {"~~*", AnyMatchLike | AnyMatchFold},
        {"!~~", AnyMatchLike | AnyMatchNot}, {"!~~*", AnyMatchLike | AnyMatchFold | AnyMatchNot}};
    for (auto [o, m]: matches) {
        if (o != e.op) continue;
        if (is_unknown(a)) {
            LOGOS_TRY(a, coerce(a, SqlType::array_of(SqlType{TypeId::text})));
        }
        if (a->type.id != TypeId::array) return sql_error("42809", "op ANY/ALL (array) requires array on right side");
        const SqlType elem = a->type.element();
        if (!(is_string(x->type.id) || is_unknown(x)) || !(is_string(elem.id) || elem.id == TypeId::unknown)) {
            return no_operator(e.op, x->type, elem);
        }
        const auto width = x->type.id == TypeId::bpchar ? x->type.mod : -1;
        LOGOS_TRY(x, coerce(x, SqlType{TypeId::text}));
        if (width >= 0) x = call(Fn::rpad, SqlType{TypeId::text}, {x, constant(Value::of_int(TypeId::int4, width), SqlType{TypeId::int4})});
        if (elem.id != TypeId::text) {
            LOGOS_TRY(a, coerce(a, SqlType::array_of(SqlType{TypeId::text})));
        }
        auto r = mk(BK::any_array, SqlType{TypeId::boolean});
        r->fn = Fn::regex;
        r->index = m;
        r->negated = e.text == "all";
        r->args = {x, a};
        set_key(*r);
        return r;
    }
    if (is_ts(x->type.id) && (e.op == "@@" || e.op == "@@@" || e.op == "@>" || e.op == "<@")) {
        // FTS2: tsvector @@ ANY (tsquery[]) and the tsqueries' boolean
        // operators: an element's call (an unknown array: the operator's
        // other side).
        const TypeId other = x->type.id == TypeId::tsvector || e.op == "@>" || e.op == "<@" ? TypeId::tsquery : TypeId::tsvector;
        if (is_unknown(a)) {
            LOGOS_TRY(a, coerce(a, SqlType::array_of(SqlType{other})));
        }
        if (a->type.id != TypeId::array) return sql_error("42809", "op ANY/ALL (array) requires array on right side");
        const int sig = tsearch::operator_signature(e.op, x->type.id, a->type.element().id);
        if (sig < 0) return no_operator(e.op, x->type, a->type.element());
        auto r = mk(BK::any_array, SqlType{TypeId::boolean});
        r->fn = Fn::ts_fn;
        r->negated = e.text == "all";
        r->args = {x, a, constant(Value::of_int(TypeId::int4, sig), SqlType{TypeId::int4})};
        set_key(*r);
        return r;
    }
    if (is_unknown(a)) {
        LOGOS_TRY(a, coerce(a, SqlType::array_of(elem_type_of(x->type))));
    }
    if (a->type.id != TypeId::array) {
        return sql_error("42809", std::format("op ANY/ALL (array) requires array on right side"));
    }
    SqlType elem = a->type.element();
    if (elem.id == TypeId::unknown) elem = elem_type_of(x->type);
    if (is_unknown(x)) {
        LOGOS_TRY(x, coerce(x, elem));
    }
    auto ct = compare_type(x->type.id, elem.id);
    if (!ct) return no_operator(e.op, x->type, elem);
    LOGOS_TRY(x, coerce(x, SqlType{*ct}));
    LOGOS_TRY(a, coerce(a, SqlType::array_of(SqlType{*ct})));
    static const std::pair<std::string_view, Fn> ops[] = {
        {"=", Fn::eq}, {"<>", Fn::ne}, {"<", Fn::lt}, {"<=", Fn::le}, {">", Fn::gt}, {">=", Fn::ge}};
    auto r = mk(BK::any_array, SqlType{TypeId::boolean});
    bool found = false;
    for (auto [o, f]: ops) {
        if (o == e.op) {
            r->fn = f;
            found = true;
        }
    }
    static constexpr std::string_view valued[] = {"||", "+", "-", "*", "/", "%", "^", "&", "|", "#", "<<", ">>"};
    if (!found && std::ranges::find(valued, std::string_view(e.op)) != std::end(valued)) {
        return sql_error("42809", "op ANY/ALL (array) requires operator to yield boolean");
    }
    if (!found) return sql_error_detail_hint("42883", std::format("operator does not exist: {} {} {}", tname(x->type), e.op, tname(elem)), NoOperatorDetail, NoOperatorHint);
    r->negated = e.text == "all";
    r->args = {x, a};
    set_key(*r);
    return r;
}

Expected<bool> Binder::range_srf(std::string& name, std::vector<BExprP>& args)
{
    if (name == "unnest" && args.size() == 1 && args[0]->type.id == TypeId::multirange) {
        const SqlType t = args[0]->type;
        args = {range_call_expr(int32_t(RangeFn::to_array), SqlType{TypeId::array, t.mod, TypeId::range}, std::move(args))};
        return true;
    }
    if ((name == "range_minus_multi" || name == "multirange_minus_multi") && args.size() == 2) {
        const TypeId want = name == "range_minus_multi" ? TypeId::range : TypeId::multirange;
        const SqlType t = args[0]->type.id == want ? args[0]->type : args[1]->type;
        if (t.id != want) return no_function_for(name, args);
        for (auto& a: args) {
            if (is_unknown(a)) { LOGOS_TRY(a, coerce(a, t)); }
            if (a->type != t) return no_function_for(name, args);
        }
        args = {range_call_expr(int32_t(RangeFn::minus_multi), SqlType{TypeId::array, t.mod, want}, std::move(args))};
        name = "unnest";
        return true;
    }
    return false;
}

// G14: a range's or multirange's operators (range_ops.c, multirangetypes.c).
Expected<BExprP> Binder::range_binop(std::string_view op, BExprP a, BExprP b)
{
    if (!ranged(a->type) && !ranged(b->type)) return no_operator(op, a->type, b->type);
    const SqlType rt = ranged(a->type) ? a->type : b->type;
    const SqlType sub = range_desc(rt.mod).subtype;
    const SqlType boolean{TypeId::boolean};
    // An unknown literal: the other side's type.
    if (is_unknown(a) && ranged(b->type)) { LOGOS_TRY(a, coerce(a, b->type)); }
    if (is_unknown(b) && ranged(a->type)) { LOGOS_TRY(b, coerce(b, a->type)); }
    const bool same = a->type == b->type;
    const bool one_type = ranged(a->type) && ranged(b->type) && a->type.mod == b->type.mod;
    auto pred = [&](RangePred p, BExprP x, BExprP y) {
        return range_call_expr(int32_t(RangeFn::range_pred) + int32_t(p), boolean, {std::move(x), std::move(y)});
    };
    static const std::pair<std::string_view, Fn> cmps[] = {
        {"=", Fn::eq}, {"<>", Fn::ne}, {"<", Fn::lt}, {"<=", Fn::le}, {">", Fn::gt}, {">=", Fn::ge}};
    for (auto [name, fn]: cmps) {
        if (op == name) {
            if (!same) return no_operator(op, a->type, b->type);
            return call(fn, boolean, {a, b});
        }
    }
    if (op == "@>" || op == "<@") {
        BExprP whole = op == "@>" ? a : b, part = op == "@>" ? b : a;
        if (!ranged(whole->type)) return no_operator(op, a->type, b->type);
        if (ranged(part->type)) {
            if (whole->type.mod != part->type.mod) return no_operator(op, a->type, b->type);
        }
        else {
            // H-R9: anyrange @> anyelement: the element of the subtype itself
            // (polymorphic matching casts nothing; an unknown literal is read).
            if (!is_unknown(part) && part->type.id != sub.id) return no_operator(op, a->type, b->type);
            auto c = coerce(part, sub);
            if (!c) return no_operator(op, a->type, b->type);
            part = *c;
        }
        return pred(RangePred::contains, whole, part);
    }
    static const std::pair<std::string_view, RangePred> preds[] = {
        {"&&", RangePred::overlaps}, {"<<", RangePred::before}, {">>", RangePred::after},
        {"&<", RangePred::overleft}, {"&>", RangePred::overright}, {"-|-", RangePred::adjacent}};
    for (auto [name, p]: preds) {
        if (op == name) {
            if (!one_type) return no_operator(op, a->type, b->type);
            return pred(p, a, b);
        }
    }
    static const std::pair<std::string_view, RangeFn> sets[] = {
        {"+", RangeFn::union_}, {"*", RangeFn::intersect}, {"-", RangeFn::minus}};
    for (auto [name, f]: sets) {
        if (op == name) {
            if (!same) return no_operator(op, a->type, b->type);
            return range_call_expr(int32_t(f), a->type, {a, b});
        }
    }
    return no_operator(op, a->type, b->type);
}

Expected<BExprP> Binder::array_binop(std::string_view op, BExprP a, BExprP b)
{
    // An unknown literal beside an array is an array of its type (PostgreSQL's
    // anyarray resolution).
    if (is_unknown(a) && b->type.id == TypeId::array) {
        LOGOS_TRY(a, coerce(a, b->type.elem == TypeId::unknown ? SqlType::array_of(SqlType{TypeId::text}) : SqlType::array_of(b->type.element())));
    }
    if (is_unknown(b) && a->type.id == TypeId::array) {
        LOGOS_TRY(b, coerce(b, a->type.elem == TypeId::unknown ? SqlType::array_of(SqlType{TypeId::text}) : SqlType::array_of(a->type.element())));
    }
    const bool aa = a->type.id == TypeId::array, ba = b->type.id == TypeId::array;
    // Both arrays in their elements' common type.
    auto both = [&]() -> Expected<SqlType> {
        if (!aa || !ba) return no_operator(op, a->type, b->type);
        auto t = common_type(a->type, b->type);
        if (!t) return no_operator(op, a->type, b->type);
        if (t->elem == TypeId::unknown) t = SqlType::array_of(SqlType{TypeId::text});
        LOGOS_TRY(a, coerce(a, *t));
        LOGOS_TRY(b, coerce(b, *t));
        return *t;
    };
    static const std::pair<std::string_view, Fn> cmps[] = {
        {"=", Fn::eq}, {"<>", Fn::ne}, {"<", Fn::lt}, {"<=", Fn::le}, {">", Fn::gt}, {">=", Fn::ge}};
    for (auto [name, fn]: cmps) {
        if (op == name) {
            LOGOS_TRY(auto t, both());
            (void)t;
            return call(fn, SqlType{TypeId::boolean}, {a, b});
        }
    }
    if (op == "@>" || op == "<@" || op == "&&") {
        LOGOS_TRY(auto t, both());
        (void)t;
        if (op == "<@") return call(Fn::array_contains, SqlType{TypeId::boolean}, {b, a});
        return call(op == "@>" ? Fn::array_contains : Fn::array_overlap, SqlType{TypeId::boolean}, {a, b});
    }
    if (op == "||") {
        if (aa && ba) {
            LOGOS_TRY(auto t, both());
            return call(Fn::array_cat, t, {a, b});
        }
        // array || element, element || array: the element in the array's type.
        BExprP arr = aa ? a : b;
        BExprP el = aa ? b : a;
        SqlType et = arr->type.element();
        if (et.id == TypeId::unknown) et = elem_type_of(el->type);
        if (is_unknown(el)) {
            LOGOS_TRY(el, coerce(el, et));
        }
        auto ct = common_type(et, el->type);
        if (!ct) return no_operator(op, a->type, b->type);
        LOGOS_TRY(el, coerce(el, *ct));
        LOGOS_TRY(arr, coerce(arr, SqlType::array_of(*ct)));
        if (aa) return call(Fn::array_append, arr->type, {arr, el});
        return call(Fn::array_prepend, arr->type, {el, arr});
    }
    return no_operator(op, a->type, b->type);
}

Expected<BExprP> Binder::array_func(const std::string& name, std::vector<BExprP>& args, bool& found)
{
    found = true;
    auto nofn = [&] {
        std::string r = name + "(";
        for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->type);
        return missing_function(r + ")", name, args.size());
    };
    auto array_arg = [&](size_t i) -> Expected<void> {
        if (i >= args.size()) return nofn();
        if (is_unknown(args[i])) return nofn();   // PostgreSQL: could not determine polymorphic type
        if (args[i]->type.id != TypeId::array) return nofn();
        return {};
    };
    auto int_arg = [&](size_t i) -> Expected<void> {
        if (i >= args.size() || !(is_unknown(args[i]) || is_integer(args[i]->type.id))) return nofn();
        LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::int4}));
        return {};
    };
    auto text_arg = [&](size_t i) -> Expected<void> {
        if (i >= args.size() || !(is_unknown(args[i]) || is_string(args[i]->type.id) || args[i]->type.id == TypeId::char_)) return nofn();
        LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::text}));
        return {};
    };
    const SqlType i4{TypeId::int4};
    if ((name == "array_length" || name == "array_lower" || name == "array_upper") && args.size() == 2) {
        LOGOS_TRY_VOID(array_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        const Fn fn = name == "array_length" ? Fn::array_length : name == "array_lower" ? Fn::array_lower : Fn::array_upper;
        return call(fn, i4, args);
    }
    if ((name == "cardinality" || name == "array_ndims") && args.size() == 1) {
        LOGOS_TRY_VOID(array_arg(0));
        return call(name == "cardinality" ? Fn::cardinality : Fn::array_ndims, i4, args);
    }
    if ((name == "array_append" || name == "array_prepend" || name == "array_cat") && args.size() == 2) {
        if (name == "array_cat") {
            // H-R8: anycompatiblearray twice: an unknown one the other's type.
            if (is_unknown(args[0]) && !is_unknown(args[1]) && args[1]->type.id == TypeId::array) {
                LOGOS_TRY(args[0], coerce(args[0], args[1]->type));
            }
            if (is_unknown(args[1]) && !is_unknown(args[0]) && args[0]->type.id == TypeId::array) {
                LOGOS_TRY(args[1], coerce(args[1], args[0]->type));
            }
            LOGOS_TRY_VOID(array_arg(0));
            LOGOS_TRY_VOID(array_arg(1));
        }
        else {
            LOGOS_TRY_VOID(array_arg(name == "array_append" ? 0 : 1));
        }
        return array_binop("||", args[0], args[1]);
    }
    // An array and an element of it: the common type (array_position's, G12's others).
    auto array_and_elem = [&](size_t ai, size_t ei) -> Expected<void> {
        // anycompatiblearray, anycompatible: an unknown array of the element's type.
        if (is_unknown(args[ai]) && !is_unknown(args[ei])) {
            LOGOS_TRY(args[ai], coerce(args[ai], SqlType::array_of(SqlType{args[ei]->type.id, args[ei]->type.mod})));
        }
        LOGOS_TRY_VOID(array_arg(ai));
        SqlType et = args[ai]->type.element();
        if (is_unknown(args[ei])) {
            LOGOS_TRY(args[ei], coerce(args[ei], et));
        }
        auto ct = compare_type(et.id, args[ei]->type.id);
        if (!ct) return nofn();
        LOGOS_TRY(args[ai], coerce(args[ai], SqlType::array_of(SqlType{*ct})));
        LOGOS_TRY(args[ei], coerce(args[ei], SqlType{*ct}));
        return {};
    };
    if ((name == "array_position" && (args.size() == 2 || args.size() == 3)) || (name == "array_positions" && args.size() == 2)) {
        LOGOS_TRY_VOID(array_and_elem(0, 1));
        if (args.size() == 3) {
            LOGOS_TRY_VOID(int_arg(2));
        }
        if (name == "array_positions") return call(Fn::array_positions, SqlType::array_of(i4), args);
        return call(Fn::array_position, i4, args);
    }
    if ((name == "array_remove" && args.size() == 2) || (name == "array_replace" && args.size() == 3)) {
        LOGOS_TRY_VOID(array_and_elem(0, 1));
        if (args.size() == 3) {
            LOGOS_TRY(args[2], coerce(args[2], args[0]->type.element()));
        }
        return call(name == "array_remove" ? Fn::array_remove : Fn::array_replace, args[0]->type, args);
    }
    if (name == "array_dims" && args.size() == 1) {
        LOGOS_TRY_VOID(array_arg(0));
        return call(Fn::array_dims, SqlType{TypeId::text}, args);
    }
    if (name == "array_sort" && args.size() >= 1 && args.size() <= 3) {
        // array_sort(anyarray [, descending [, nulls_first]]) (PostgreSQL 19's).
        LOGOS_TRY_VOID(array_arg(0));
        for (size_t i = 1; i < args.size(); i++) {
            if (!is_unknown(args[i]) && args[i]->type.id != TypeId::boolean) return nofn();
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::boolean}));
        }
        return call(Fn::array_sort, args[0]->type, args);
    }
    if ((name == "array_shuffle" && args.size() == 1) || (name == "array_sample" && args.size() == 2)) {
        LOGOS_TRY_VOID(array_arg(0));
        if (args.size() == 2) {
            LOGOS_TRY_VOID(int_arg(1));
        }
        // Volatile: each call its own (random()'s).
        auto r = call(name == "array_shuffle" ? Fn::array_shuffle : Fn::array_sample, args[0]->type, args);
        auto c = std::make_shared<BExpr>(*r);
        c->key += std::format("#{}", reinterpret_cast<uintptr_t>(c.get()));
        return c;
    }
    if (name == "width_bucket" && args.size() == 2 && (args[1]->type.id == TypeId::array || is_unknown(args[1]))) {
        // width_bucket(anycompatible, anycompatiblearray): thresholds' bucket.
        LOGOS_TRY_VOID(array_and_elem(1, 0));
        return call(Fn::width_bucket_array, SqlType{TypeId::int4}, args);
    }
    if ((name == "trim_array" && args.size() == 2) || (name == "array_reverse" && args.size() == 1)) {
        LOGOS_TRY_VOID(array_arg(0));
        if (args.size() == 2) {
            LOGOS_TRY_VOID(int_arg(1));
        }
        return call(name == "trim_array" ? Fn::trim_array : Fn::array_reverse, args[0]->type, args);
    }
    if (name == "array_fill" && (args.size() == 2 || args.size() == 3)) {
        if (is_unknown(args[0])) {
            return sql_error("42804", "could not determine polymorphic type because input has type unknown");
        }
        if (args[0]->type.id == TypeId::array) return nofn();
        for (size_t i = 1; i < args.size(); i++) {
            if (is_unknown(args[i])) {
                LOGOS_TRY(args[i], coerce(args[i], SqlType::array_of(i4)));
            }
            if (args[i]->type.id != TypeId::array || !(is_integer(args[i]->type.elem))) return nofn();
            LOGOS_TRY(args[i], coerce(args[i], SqlType::array_of(i4)));
        }
        return call(Fn::array_fill, SqlType::array_of(elem_type_of(args[0]->type)), args);
    }
    if (name == "array_to_string" && (args.size() == 2 || args.size() == 3)) {
        LOGOS_TRY_VOID(array_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        if (args.size() == 3) {
            LOGOS_TRY_VOID(text_arg(2));
        }
        return call(Fn::array_to_string, SqlType{TypeId::text}, args);
    }
    if (name == "string_to_array" && (args.size() == 2 || args.size() == 3)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        if (args.size() == 3) {
            LOGOS_TRY_VOID(text_arg(2));
        }
        return call(Fn::string_to_array, SqlType::array_of(SqlType{TypeId::text}), args);
    }
    found = false;
    return BExprP{};
}


// ---- json and jsonb (docs/sql-json-design.md, J2)

namespace {

bool is_json_type(TypeId t) noexcept
{
    return t == TypeId::json || t == TypeId::jsonb;
}

// A JsonFn's result for its json or jsonb argument.
SqlType json_result(JsonFn f, SqlType jt)
{
    switch (f) {
        case JsonFn::field: case JsonFn::element: case JsonFn::path: return jt;
        case JsonFn::field_text: case JsonFn::element_text: case JsonFn::path_text: case JsonFn::typeof_:
            return SqlType{TypeId::text};
        case JsonFn::array_length: return SqlType{TypeId::int4};
        case JsonFn::strip_nulls: return jt;
        case JsonFn::pretty: return SqlType{TypeId::text};
        case JsonFn::contains: case JsonFn::contained: case JsonFn::exists: case JsonFn::exists_any:
        case JsonFn::exists_all:
            return SqlType{TypeId::boolean};
        default: return SqlType{TypeId::jsonb};
    }
}

}

Expected<BExprP> Binder::ts_binop(std::string_view op, BExprP a, BExprP b)
{
    // FTS1: @@ (@@@) of a tsvector and a tsquery either way, tsvector || tsvector,
    // tsquery's ||, &&, <->, @>, <@; comparisons are the generic ones.
    static constexpr std::string_view ops[] = {"@@", "@@@", "||", "&&", "<->", "@>", "<@"};
    if (std::ranges::find(ops, op) == std::end(ops)) return BExprP{};
    const bool match = op == "@@" || op == "@@@";
    // FTS2: text @@ tsquery and text @@ text (to_tsvector's, the default
    // configuration's). An unknown left side of a tsquery or of a string is
    // text (the string category's preference), as an unknown right side of
    // a string.
    auto stringish = [](const BExprP& e) { return is_string(e->type.id) || is_unknown(e); };
    if (match && stringish(a) && (b->type.id == TypeId::tsquery || stringish(b))) {
        LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
        const bool tt = b->type.id != TypeId::tsquery;
        if (tt) {
            LOGOS_TRY(b, coerce(b, SqlType{TypeId::text}));
        }
        return ts_call_expr(tt ? tsearch::match_text_signature(true) : tsearch::match_text_signature(false), {a, b});
    }
    // An unknown side: the other side's candidates' type.
    auto other = [&](TypeId known) { return !match ? known : known == TypeId::tsvector ? TypeId::tsquery : TypeId::tsvector; };
    if (is_unknown(a) && is_ts(b->type.id)) {
        LOGOS_TRY(a, coerce(a, SqlType{other(b->type.id)}));
    }
    else if (is_unknown(b) && is_ts(a->type.id)) {
        LOGOS_TRY(b, coerce(b, SqlType{other(a->type.id)}));
    }
    const int sig = tsearch::operator_signature(op, a->type.id, b->type.id);
    if (sig < 0) {
        if (op == "||" && (is_string(a->type.id) || is_string(b->type.id))) return BExprP{};   // anynonarray || text
        return no_operator(op, a->type, b->type);
    }
    return ts_call_expr(sig, {a, b});
}

// PB3: varbit.c's operators (pg_operator's: =, <>, <, <=, >, >= of bit and of
// varbit, the order bitcmp's; &, |, #, ~, <<, >> of bit; || of varbit). An
// unknown side is the other's type of any length.
Expected<BExprP> Binder::bit_binop(std::string_view op, BExprP a, BExprP b)
{
    const bool cmp = op == "=" || op == "<>" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
    const bool logic = op == "&" || op == "|" || op == "#";
    const bool shift = op == "<<" || op == ">>";
    if (!(cmp || logic || shift || op == "||")) return BExprP{};
    if (shift) {
        if (!is_bitstring(a->type.id)) return BExprP{};
        if (is_unknown(b)) {
            LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
        }
        if (!is_integer(b->type.id)) return no_operator(op, a->type, b->type);
        LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
        return bit_call_expr(op == "<<" ? varbit::Op::shl : varbit::Op::shr, {a, b});
    }
    // The other side: a bit string, or unknown (its input of the known side's type).
    auto side = [&](BExprP& x, const BExprP& other) -> Expected<bool> {
        if (is_bitstring(x->type.id)) return true;
        if (!is_unknown(x)) return false;
        LOGOS_TRY(x, coerce(x, SqlType{op == "||" ? TypeId::varbit : logic ? TypeId::bit : other->type.id}));
        return true;
    };
    LOGOS_TRY(bool ok_a, side(a, b));
    LOGOS_TRY(bool ok_b, side(b, a));
    if (!ok_a || !ok_b) {
        if (op == "||") return BExprP{};   // anynonarray || text
        return no_operator(op, a->type, b->type);
    }
    if (op == "||") return bit_call_expr(varbit::Op::cat, {a, b});
    if (cmp && a->type.id != b->type.id) {
        // varbit's operator, the bit side by the implicit cast.
        LOGOS_TRY(a, coerce(a, SqlType{TypeId::varbit}));
        LOGOS_TRY(b, coerce(b, SqlType{TypeId::varbit}));
        return binop(op, a, b);
    }
    if (logic) return bit_call_expr(op == "&" ? varbit::Op::and_ : op == "|" ? varbit::Op::or_ : varbit::Op::xor_, {a, b});
    return BExprP{};   // a comparison: the values' (varbit::compare)
}

// PB3: the bit string functions of pg_proc (varbit.c's), an argument a bit
// string; none: not one of them.
Expected<BExprP> Binder::bit_func(const std::string& name, std::vector<BExprP>& args)
{
    using varbit::Op;
    auto bits = [&](size_t i) -> Expected<bool> {
        if (is_unknown(args[i])) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::bit}));
        }
        return is_bitstring(args[i]->type.id);
    };
    auto int4 = [&](size_t i) -> Expected<bool> {
        if (is_unknown(args[i]) || is_integer(args[i]->type.id)) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::int4}));
            return true;
        }
        return false;
    };
    auto made = [&](Op op, std::initializer_list<char> kinds) -> Expected<BExprP> {
        if (args.size() != kinds.size()) return BExprP{};
        size_t i = 0;
        for (char k: kinds) {
            LOGOS_TRY(bool ok, k == 'b' ? bits(i) : int4(i));
            if (!ok) return BExprP{};
            i++;
        }
        return bit_call_expr(op, args);
    };
    if (name == "length" || name == "bit_length") return made(Op::length, {'b'});
    if (name == "octet_length") return made(Op::octet_length, {'b'});
    if (name == "bit_count") return made(Op::bit_count, {'b'});
    if (name == "get_bit") return made(Op::get_bit, {'b', 'i'});
    if (name == "set_bit") return made(Op::set_bit, {'b', 'i', 'i'});
    if (name == "substring") return args.size() == 2 ? made(Op::substr_no_len, {'b', 'i'}) : made(Op::substr, {'b', 'i', 'i'});
    if (name == "position") return made(Op::position, {'b', 'b'});
    if (name == "bitcmp") return made(Op::cmp, {'b', 'b'});
    if (name == "overlay") return args.size() == 3 ? made(Op::overlay_no_len, {'b', 'b', 'i'}) : made(Op::overlay, {'b', 'b', 'i', 'i'});
    return BExprP{};
}

Expected<void> Binder::ts_srf_args(uint8_t f, std::string_view name, std::vector<BExprP>& args)
{
    std::vector<SqlType> given;
    for (const auto& a: args) given.push_back(is_unknown(a) ? SqlType{TypeId::unknown} : a->type);
    const auto want = tsearch::srf_args(tsearch::Srf(f), given);
    if (!want) {
        std::string r = std::string(name) + "(";
        for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->type);
        return missing_function(r + ")", name, args.size());
    }
    for (size_t i = 0; i < args.size(); i++) {
        LOGOS_TRY(args[i], coerce(args[i], (*want)[i]));
    }
    return {};
}

Expected<BExprP> Binder::ts_func(const std::string& name, std::vector<BExprP>& args)
{
    const auto sigs = tsearch::signatures_of(name);
    if (sigs.empty()) return BExprP{};
    // length is text's too: a tsvector's when its argument is one.
    const bool shared = name == "length";
    auto fits = [](char kind, SqlType t) {
        switch (kind) {
            case 't': case 's': return is_string(t.id);
            // regconfig, regdictionary: an OID's types (a name: a literal, unknown)
            case 'g': case 'd': return t.id == TypeId::oid || t.id == TypeId::int2 || t.id == TypeId::int4 || t.id == TypeId::int8;
            case 'j': return t.id == TypeId::json;
            case 'J': return t.id == TypeId::jsonb;
            case 'i': return t.id == TypeId::int2 || t.id == TypeId::int4;
            case 'T': return t.id == TypeId::array && (is_string(t.elem) || t.elem == TypeId::unknown);
            case 'f': return t.id == TypeId::array && (is_numeric_category(t.elem) || t.elem == TypeId::unknown);
            case 'C': return t.id == TypeId::array && t.elem == TypeId::unknown;
            default: return false;
        }
    };
    int best = -1, best_exact = -1;
    for (int sg: sigs) {
        const auto& sig = tsearch::signatures()[size_t(sg)];
        if (sig.args.size() != args.size()) continue;
        int exact = 0;
        bool ok = true;
        for (size_t i = 0; i < args.size() && ok; i++) {
            if (is_unknown(args[i])) continue;
            const SqlType kt = tsearch::kind_type(sig.args[i]);
            const SqlType at = args[i]->type;
            if (at.id == kt.id && (kt.id != TypeId::array || at.elem == kt.elem)) {
                exact++;
                continue;
            }
            ok = fits(sig.args[i], at);
        }
        if (!ok || (shared && exact == 0)) continue;
        if (exact > best_exact) best = sg, best_exact = exact;
    }
    if (best < 0) {
        if (shared) return BExprP{};
        std::string r = name + "(";
        for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->type);
        return missing_function(r + ")", name, args.size());
    }
    const auto& sig = tsearch::signatures()[size_t(best)];
    for (size_t i = 0; i < args.size(); i++) {
        LOGOS_TRY(args[i], coerce(args[i], tsearch::kind_type(sig.args[i])));
    }
    return ts_call_expr(best, std::move(args));
}

Expected<BExprP> Binder::json_binop(std::string_view op, BExprP a, BExprP b)
{
    const TypeId ta = a->type.id, tb = b->type.id;
    const SqlType text{TypeId::text}, jsonb{TypeId::jsonb};
    const SqlType texts = SqlType::array_of(text);
    auto text_like = [](const BExprP& e) { return is_string(e->type.id) || is_unknown(e); };
    auto int_like = [](const BExprP& e) { return e->type.id == TypeId::int2 || e->type.id == TypeId::int4; };
    auto text_array = [](const BExprP& e) {
        return is_unknown(e) || (e->type.id == TypeId::array && (is_string(e->type.elem) || e->type.elem == TypeId::unknown));
    };
    auto jsonb_like = [](const BExprP& e) { return e->type.id == TypeId::jsonb || is_unknown(e); };
    if (is_json_type(ta) && (op == "->" || op == "->>")) {
        const bool t = op == "->>";
        if (int_like(b)) {
            LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
            const JsonFn f = t ? JsonFn::element_text : JsonFn::element;
            return json_call_expr(f, json_result(f, a->type), {a, b});
        }
        if (text_like(b)) {
            LOGOS_TRY(b, coerce(b, text));
            const JsonFn f = t ? JsonFn::field_text : JsonFn::field;
            return json_call_expr(f, json_result(f, a->type), {a, b});
        }
        return BExprP{};
    }
    if (is_json_type(ta) && (op == "#>" || op == "#>>")) {
        if (!text_array(b)) return BExprP{};
        LOGOS_TRY(b, coerce(b, texts));
        const JsonFn f = op == "#>>" ? JsonFn::path_text : JsonFn::path;
        return json_call_expr(f, json_result(f, a->type), {a, b});
    }
    // unknown @? (unknown | jsonpath) and unknown @@ jsonpath: jsonb's, the
    // only candidates (Q-R24; unknown @@ unknown is PostgreSQL's text search).
    if (is_unknown(a) && ((op == "@?" && (is_unknown(b) || tb == TypeId::jsonpath)) || (op == "@@" && tb == TypeId::jsonpath))) {
        LOGOS_TRY(a, coerce(a, jsonb));
        LOGOS_TRY(b, coerce(b, SqlType{TypeId::jsonpath}));
        return json_call_expr(op == "@?" ? JsonFn::path_exists : JsonFn::path_match, SqlType{TypeId::boolean}, {a, b});
    }
    // jsonb's own operators have no json form: an unknown operand is not cast
    // to json (Q-R23: "invalid input syntax for type json" of the literal).
    static constexpr std::string_view jsonb_only[] = {"?", "?|", "?&", "@>", "<@", "-", "#-", "@?", "@@"};
    if ((ta == TypeId::json || tb == TypeId::json) && std::ranges::find(jsonb_only, op) != std::end(jsonb_only)) {
        return no_operator(op, a->type, b->type);
    }
    if (ta != TypeId::jsonb && tb != TypeId::jsonb) return BExprP{};
    if (op == "@>" || op == "<@") {
        if (!jsonb_like(a) || !jsonb_like(b)) return BExprP{};
        LOGOS_TRY(a, coerce(a, jsonb));
        LOGOS_TRY(b, coerce(b, jsonb));
        return json_call_expr(op == "@>" ? JsonFn::contains : JsonFn::contained, SqlType{TypeId::boolean}, {a, b});
    }
    if (op == "||") {
        if (!jsonb_like(a) || !jsonb_like(b)) return BExprP{};   // jsonb || text: text's
        LOGOS_TRY(a, coerce(a, jsonb));
        LOGOS_TRY(b, coerce(b, jsonb));
        return json_call_expr(JsonFn::concat, jsonb, {a, b});
    }
    if (ta != TypeId::jsonb) return BExprP{};
    if (op == "?") {
        if (!text_like(b)) return BExprP{};
        LOGOS_TRY(b, coerce(b, text));
        return json_call_expr(JsonFn::exists, SqlType{TypeId::boolean}, {a, b});
    }
    if (op == "@?" || op == "@@") {
        // jsonb_path_exists_opr, jsonb_path_match_opr: no vars, silent.
        if (!(is_unknown(b) || b->type.id == TypeId::jsonpath)) return BExprP{};
        LOGOS_TRY(b, coerce(b, SqlType{TypeId::jsonpath}));
        return json_call_expr(op == "@?" ? JsonFn::path_exists : JsonFn::path_match, SqlType{TypeId::boolean}, {a, b});
    }
    if (op == "?|" || op == "?&") {
        if (!text_array(b)) return BExprP{};
        LOGOS_TRY(b, coerce(b, texts));
        return json_call_expr(op == "?|" ? JsonFn::exists_any : JsonFn::exists_all, SqlType{TypeId::boolean}, {a, b});
    }
    if (op == "-") {
        if (int_like(b)) {
            LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
            return json_call_expr(JsonFn::delete_index, jsonb, {a, b});
        }
        if (tb == TypeId::array && text_array(b)) {
            LOGOS_TRY(b, coerce(b, texts));
            return json_call_expr(JsonFn::delete_keys, jsonb, {a, b});
        }
        if (text_like(b)) {
            LOGOS_TRY(b, coerce(b, text));
            return json_call_expr(JsonFn::delete_key, jsonb, {a, b});
        }
        return BExprP{};
    }
    if (op == "#-") {
        if (!text_array(b)) return BExprP{};
        LOGOS_TRY(b, coerce(b, texts));
        return json_call_expr(JsonFn::delete_path, jsonb, {a, b});
    }
    return BExprP{};
}

Expected<BExprP> Binder::json_value_arg(BExprP e)
{
    if (is_unknown(e)) {
        LOGOS_TRY(e, coerce(e, SqlType{TypeId::text}));
    }
    const int32_t mod = e->type.mod;
    return json_call_expr(JsonFn::to_json, SqlType{TypeId::json},
                          {e, constant(Value::of_int(TypeId::int4, mod), SqlType{TypeId::int4})});
}

Expected<BExprP> Binder::json_key_arg(BExprP e)
{
    const TypeId t = e->type.id;
    if (t == TypeId::array || t == TypeId::record || t == TypeId::json || t == TypeId::jsonb) {
        return sql_error("22023", "key value must be scalar, not array, composite, or json");
    }
    if (is_unknown(e) || t == TypeId::text) return coerce(e, SqlType{TypeId::text});
    auto c = mk(BK::cast, SqlType{TypeId::text});
    c->args.push_back(e);
    set_key(*c);
    return c;
}

namespace {

// An input's ENCODING: PostgreSQL converts the bytea from it (pg_convert_from);
// UTF16 and UTF32 are no server encodings (Q-R24: they were taken as UTF8).
Expected<void> json_source_encoding(const ast::JsonFormat& f)
{
    if (f.encoding.size() == 5 && (strcasecmp(f.encoding.c_str(), "utf16") == 0 || strcasecmp(f.encoding.c_str(), "utf32") == 0)) {
        return Unexpected(unplaced(sql_error("22023", std::format("invalid source encoding name \"UTF{}\"", f.encoding.substr(3))).error()));
    }
    return {};
}

// PostgreSQL's json_encoding: utf8, utf16, utf32 (gram.y's check).
Expected<void> json_encoding_check(const ast::JsonFormat& f)
{
    if (!f.encoding.empty() && f.encoding != "utf8" && f.encoding != "utf16" && f.encoding != "utf32") {
        return sql_error_at("22023", std::format("unrecognized JSON encoding: {}", f.encoding), f.enc_pos);
    }
    return {};
}

BExprP bool_const(bool b)
{
    return constant(Value::of_bool(b), SqlType{TypeId::boolean});
}

}

Expected<BExprP> Binder::json_formatted(BExprP v, const ast::JsonFormat& f, bool implicit, uint32_t pos)
{
    if (is_unknown(v)) {
        LOGOS_TRY(v, coerce(v, SqlType{TypeId::text}));
    }
    const TypeId t = v->type.id;
    if (f.json) {
        LOGOS_TRY_VOID(json_encoding_check(f));
        if (!f.encoding.empty() && t != TypeId::bytea) {
            return sql_error_at("42804", "JSON ENCODING clause is only allowed for bytea input type", f.pos);
        }
        LOGOS_TRY_VOID(json_source_encoding(f));
    }
    else if (!implicit) {
        return v;
    }
    if (t == TypeId::json || t == TypeId::jsonb) return v;
    if (t != TypeId::bytea && !is_string(t)) {
        return sql_error_at("42804", f.json ? "cannot use non-string types with explicit FORMAT JSON clause"
                                            : "cannot use non-string types with implicit FORMAT JSON clause",
                            f.json ? f.pos : pos);
    }
    if (t == TypeId::bytea) v = json_call_expr(JsonFn::from_bytes, SqlType{TypeId::text}, {v});
    return json_call_expr(JsonFn::parse, SqlType{TypeId::json}, {v, bool_const(false)});
}

Expected<BExprP> Binder::json_returning(BExprP v, const ast::JsonClause& j)
{
    if (!j.returning) return v;
    LOGOS_TRY(auto t, type_named(j.ret, &st_));
    if (t.id == v->type.id && (t.mod < 0 || t.mod == v->type.mod)) return v;
    if (t.id == TypeId::bytea) {
        // convert_to(text, 'UTF8')
        auto c = mk(BK::cast, SqlType{TypeId::text});
        c->args.push_back(v);
        set_key(*c);
        return json_call_expr(JsonFn::to_bytes, t, {c});
    }
    if (t.id == TypeId::json || t.id == TypeId::jsonb || is_string(t.id)) {
        auto c = mk(BK::cast, t);
        c->flag = is_string(t.id);   // an assignment's: a length past varchar(n)'s an error
        c->args.push_back(v);
        set_key(*c);
        return c;
    }
    return sql_error_at("42846", std::format("cannot cast type {} to {}", tname(v->type), type_name(SqlType{t.id})), j.ret_pos);
}

Expected<BExprP> Binder::json_ctor(const Expr& e, Scope& s)
{
    const auto& j = *e.json;
    const std::string& form = j.form;
    if (form == "json_exists" || form == "json_value" || form == "json_query") return json_func(e, s);
    if (form == "format_json") {
        LOGOS_TRY(auto v, expr(*e.args[0], s));
        return json_formatted(v, j.formats[0], false, e.args[0]->pos);
    }
    // RETURNING's type and format (transformJsonOutput, checkJsonOutputFormat).
    std::optional<SqlType> ret;
    if (j.returning) {
        LOGOS_TRY(auto t, type_named(j.ret, &st_));
        ret = t;
        const auto& f = j.ret_format;
        if (f.json) {
            LOGOS_TRY_VOID(json_encoding_check(f));
            if (form == "json_serialize" || form == "json_object" || form == "json_array" || form == "json_objectagg"
                || form == "json_arrayagg") {
                if (!f.encoding.empty() && t.id != TypeId::bytea) {
                    return sql_error_at("0A000", "cannot set JSON encoding for non-bytea output types", f.pos);
                }
                if (!f.encoding.empty() && f.encoding != "utf8") {
                    return Unexpected(with_position(
                        sql_error_detail_hint("0A000", "unsupported JSON encoding", "", "Only UTF8 JSON encoding is supported.").error(),
                        f.pos));
                }
            }
        }
    }
    for (const auto& f: j.formats) {
        LOGOS_TRY_VOID(json_encoding_check(f));
    }
    const bool pairs = form == "json_object" || form == "json_objectagg";
    // The values' formats; a constructor's type jsonb when RETURNING says or,
    // without RETURNING, an argument is jsonb (transformJsonConstructorOutput).
    auto out_type = [&](const std::vector<BExprP>& xs) {
        if (ret) return ret->id == TypeId::jsonb ? TypeId::jsonb : TypeId::json;
        for (const auto& x: xs) {
            if (x->type.id == TypeId::jsonb) return TypeId::jsonb;
        }
        return TypeId::json;
    };

    if (form == "json") {
        LOGOS_TRY(auto v, expr(*e.args[0], s));
        if (is_unknown(v)) {
            LOGOS_TRY(v, coerce(v, SqlType{TypeId::text}));
        }
        const TypeId t = v->type.id;
        const auto& f = j.format;
        LOGOS_TRY_VOID(json_encoding_check(f));
        if (j.unique == 1) {
            if (t == TypeId::bytea) v = json_call_expr(JsonFn::from_bytes, SqlType{TypeId::text}, {v});
            else if (!f.encoding.empty()) {
                return sql_error_at("0A000", "cannot use JSON FORMAT ENCODING clause for non-bytea input types", f.pos);
            }
            if (!is_string(v->type.id) && v->type.id != TypeId::text) {
                return sql_error_at("42804", "cannot use non-string types with WITH UNIQUE KEYS clause", e.pos);
            }
            return json_call_expr(JsonFn::parse, SqlType{TypeId::json}, {v, bool_const(true)});
        }
        if (!f.encoding.empty() && t != TypeId::bytea) {
            return sql_error_at("42804", "JSON ENCODING clause is only allowed for bytea input type", f.pos);
        }
        LOGOS_TRY_VOID(json_source_encoding(f));
        if (t == TypeId::json) return v;
        if (t == TypeId::jsonb) {
            auto c = mk(BK::cast, SqlType{TypeId::json});
            c->args.push_back(v);
            set_key(*c);
            return c;
        }
        if (t == TypeId::bytea) v = json_call_expr(JsonFn::from_bytes, SqlType{TypeId::text}, {v});
        else if (!is_string(t)) {
            return sql_error_at("42846", std::format("cannot cast type {} to json", tname(v->type)), e.args[0]->pos);
        }
        return json_call_expr(JsonFn::parse, SqlType{TypeId::json}, {v, bool_const(false)});
    }
    if (form == "json_scalar") {
        LOGOS_TRY(auto v, expr(*e.args[0], s));
        return json_value_arg(v);
    }
    if (form == "json_serialize") {
        if (ret && ret->id != TypeId::bytea && !is_string(ret->id)) {
            return Unexpected(unplaced(
                sql_error_detail_hint("42804",
                                      std::format("cannot use type {} in RETURNING clause of JSON_SERIALIZE()", type_name(SqlType{ret->id})),
                                      "", "Try returning a string type or bytea.")
                    .error()));
        }
        LOGOS_TRY(auto v, expr(*e.args[0], s));
        LOGOS_TRY(v, json_formatted(v, j.format, true, e.args[0]->pos));
        auto c = mk(BK::cast, SqlType{TypeId::text});
        c->args.push_back(v);
        set_key(*c);
        BExprP r = c;
        if (!ret) return r;
        return json_returning(r, j);
    }
    if (form == "json_object" || (form == "json_array" && !e.query)) {
        std::vector<BExprP> xs;
        for (size_t i = 0; i < e.args.size(); i++) {
            LOGOS_TRY(auto v, expr(*e.args[i], s));
            if (pairs && i % 2 == 0) {
                xs.push_back(std::move(v));
                continue;
            }
            LOGOS_TRY(v, json_formatted(v, j.formats[i], false, e.args[i]->pos));
            xs.push_back(std::move(v));
        }
        const SqlType rt{out_type(xs)};
        std::vector<BExprP> args;
        const bool absent = j.absent < 0 ? form == "json_array" : j.absent == 1;
        args.push_back(bool_const(absent));
        if (pairs) args.push_back(bool_const(j.unique == 1));
        for (size_t i = 0; i < xs.size(); i++) {
            if (pairs && i % 2 == 0) {
                // PostgreSQL's is the constructor's, at run time: no position.
                auto k = json_key_arg(xs[i]);
                if (!k) return Unexpected(unplaced(std::move(k.error())));
                args.push_back(std::move(*k));
            }
            else {
                LOGOS_TRY(auto v, json_value_arg(xs[i]));
                args.push_back(std::move(v));
            }
        }
        auto r = json_call_expr(pairs ? JsonFn::sql_object : JsonFn::sql_array, rt, std::move(args));
        return json_returning(r, j);
    }
    if (form == "json_arrayagg" || form == "json_objectagg") {
        // The aggregate of PostgreSQL's transformJsonArrayAgg, transformJsonObjectAgg:
        // its value as FORMAT JSON makes it (format_json), its kind by the type.
        const size_t vi = pairs ? 1 : 0;
        auto call_ast = std::make_shared<Expr>();
        call_ast->kind = EK::func;
        call_ast->pos = e.pos;
        if (pairs) call_ast->args.push_back(e.args[0]);
        auto fv = std::make_shared<Expr>();
        fv->kind = EK::json_ctor;
        fv->pos = e.args[vi]->pos;
        fv->args.push_back(e.args[vi]);
        fv->json = std::make_shared<ast::JsonClause>();
        fv->json->form = "format_json";
        fv->json->formats.push_back(j.formats[vi]);
        call_ast->args.push_back(fv);
        TypeId kind = TypeId::json;
        if (ret) kind = ret->id == TypeId::jsonb ? TypeId::jsonb : TypeId::json;
        else {
            // The arguments' types (a jsonb one: jsonb), bound apart.
            std::vector<BExprP> xs;
            for (const auto& a: call_ast->args) {
                LOGOS_TRY(auto v, expr(*a, s));
                xs.push_back(std::move(v));
            }
            kind = out_type(xs);
        }
        const bool absent = j.absent < 0 ? form == "json_arrayagg" : j.absent == 1;
        std::string name = kind == TypeId::jsonb ? "jsonb" : "json";
        if (pairs) name += j.unique == 1 ? "_object_agg_unique" : "_object_agg";
        else name += "_agg";
        if (absent) name += "_strict";
        call_ast->op = name;
        call_ast->agg_order = e.agg_order;
        call_ast->filter = e.filter;
        call_ast->over = e.over;
        if (e.over && !e.agg_order.empty()) {
            return sql_error_at("0A000", "aggregate ORDER BY is not implemented for window functions", e.pos);
        }
        LOGOS_TRY(auto r, expr(*call_ast, s));
        return json_returning(r, j);
    }
    if (form == "json_array" && e.query) {
        // transformJsonArrayQueryConstructor: COALESCE((SELECT JSON_ARRAYAGG(q.a ...)
        // FROM (query) q(a)), '[]'); the query of one column.
        {
            std::vector<BExprP> corr;
            LOGOS_TRY(auto p, query(*e.query, &s, &corr));
            if (p->types.size() != 1) return sql_error_at("42601", "subquery must return only one column", e.pos);
        }
        auto col = std::make_shared<Expr>();
        col->kind = EK::column;
        col->pos = e.pos;
        col->qual = "q";
        col->text = "a";
        auto agg = std::make_shared<Expr>();
        agg->kind = EK::json_ctor;
        agg->pos = e.pos;
        agg->args.push_back(col);
        agg->json = std::make_shared<ast::JsonClause>(j);
        agg->json->form = "json_arrayagg";
        agg->json->formats = {j.format};
        auto from = std::make_shared<ast::TableRef>();
        from->kind = ast::TableRef::K::subquery;
        from->pos = e.pos;
        from->query = e.query;
        from->alias = "q";
        from->col_aliases = {"a"};
        auto sel = std::make_shared<ast::Query>();
        sel->pos = e.pos;
        sel->items.push_back(ast::SelectItem{agg, "", false, ""});
        sel->from.push_back(from);
        auto sub = std::make_shared<Expr>();
        sub->kind = EK::subquery;
        sub->pos = e.pos;
        sub->query = sel;
        auto empty = std::make_shared<Expr>();
        empty->kind = EK::literal;
        empty->lit = ast::Lit::string;
        empty->text = "[]";
        auto co = std::make_shared<Expr>();
        co->kind = EK::func;
        co->pos = e.pos;
        co->op = "coalesce";
        co->args = {sub, empty};
        return expr(*co, s);
    }
    return sql_error("0A000", std::format("{} is not supported", form));
}

// An expression's leftmost position (PostgreSQL's exprLocation of an operator's).
ast::Pos leftmost_pos(const Expr& x)
{
    ast::Pos p = x.pos;
    for (const auto& a: x.args) {
        if (a && a->pos && a->pos < p) p = std::min(p, leftmost_pos(*a));
    }
    return p;
}

namespace {

bool has_subplan_or_agg(const BExpr& e)
{
    switch (e.kind) {
        case BK::exists: case BK::scalar_sub: case BK::in_sub: case BK::array_sub: case BK::agg: case BK::window: case BK::srf:
            return true;
        default: break;
    }
    for (const auto& a: e.args) {
        if (a && has_subplan_or_agg(*a)) return true;
    }
    if (e.lhs && has_subplan_or_agg(*e.lhs)) return true;
    if (e.else_ && has_subplan_or_agg(*e.else_)) return true;
    for (const auto& a: e.items) {
        if (a && has_subplan_or_agg(*a)) return true;
    }
    return false;
}

bool has_column_ref(const BExpr& e)
{
    if (e.kind == BK::column || e.kind == BK::outer) return true;
    for (size_t i = 0; i < row_args(e); i++) {
        if (e.args[i] && has_column_ref(*e.args[i])) return true;
    }
    if (e.lhs && has_column_ref(*e.lhs)) return true;
    if (e.else_ && has_column_ref(*e.else_)) return true;
    for (const auto& a: e.items) {
        if (a && has_column_ref(*a)) return true;
    }
    return false;
}

}

// A SQL/JSON function's context item: jsonb (a string's text parsed, json's cast;
// transformJsonValueExpr's).
Expected<BExprP> Binder::json_context(const Expr& x, const ast::JsonFormat& f, Scope& s)
{
    LOGOS_TRY(auto v, expr(x, s));
    if (is_unknown(v)) {
        LOGOS_TRY(v, coerce(v, SqlType{TypeId::text}));
    }
    if (f.json) {
        LOGOS_TRY_VOID(json_encoding_check(f));
        if (!f.encoding.empty() && v->type.id != TypeId::bytea) {
            return sql_error_at("42804", "JSON ENCODING clause is only allowed for bytea input type", f.pos);
        }
        LOGOS_TRY_VOID(json_source_encoding(f));
    }
    if (v->type.id == TypeId::bytea && f.json) v = json_call_expr(JsonFn::from_bytes, SqlType{TypeId::text}, {v});
    if (v->type.id != TypeId::jsonb) {
        if (v->type.id != TypeId::json && !is_string(v->type.id)) {
            return sql_error_at("42846", std::format("cannot cast type {} to jsonb", tname(v->type)), x.pos);
        }
        auto c = mk(BK::cast, SqlType{TypeId::jsonb});
        c->args.push_back(v);
        set_key(*c);
        v = c;
    }
    return v;
}

// JSON_TABLE (J4.3): transformJsonTable's. A project_set over one row, a SrfCall a
// column sharing the rows.
// PB1: a cast's type: a type, else a table's or a view's row type (its
// pg_type row's OIDs and name: null::t, ROW(...)::t; a column of one is not
// had: its table's changes are not followed).
Expected<SqlType> Binder::cast_type_named(const ast::TypeName& tn)
{
    auto t = type_named(tn, &st_);
    if (t || sqlstate(t.error()) != "42704" || !tn.collation.empty() || tn.name.ends_with("[]")) return t;
    std::string_view n = tn.name, schema;
    if (const auto dot = n.find('.'); dot != std::string_view::npos) {
        schema = n.substr(0, dot);
        n = n.substr(dot + 1);
    }
    const std::string key = st_.resolve(schema, n);
    if (key.empty()) return t;
    auto tab = st_.table(key);
    if (!tab) return t;
    std::vector<RecordField> fields;
    for (const auto& c: tab->cols) fields.push_back(RecordField{c.name, c.type});
    const std::string sn = st_.schema_name(tab->schema);
    RecordName name{st_.key_pg_oid(tab->oid, 't'), st_.key_pg_oid(tab->oid, 'a'),
                    sn == "public" || sn.empty() ? sql_ident(tab->name) : std::format("{}.{}", sql_ident(sn), sql_ident(tab->name))};
    return SqlType{TypeId::record, record_shape(fields, name)};
}

Expected<std::vector<RecordField>> Binder::col_def_fields(const ast::TableRef& t)
{
    std::vector<RecordField> r;
    // N-R8: transformRangeFunction's, then CheckAttributeNamesTypes' (the types first).
    if (t.has_col_defs && t.ordinality) {
        return Unexpected(with_position(sql_error_detail_hint("42601", "WITH ORDINALITY cannot be used with a column definition list", "",
                                                              "Put the column definition list inside ROWS FROM().").error(),
                                        uint32_t(t.col_defs_pos)));
    }
    for (const auto& d: t.col_defs) {
        LOGOS_TRY(auto ty, type_named(d.type, &st_));
        r.push_back(RecordField{d.name, ty});
    }
    for (size_t i = 0; i < r.size(); i++) {
        for (size_t j = 0; j < i; j++) {
            if (r[j].name == r[i].name) return Unexpected(unplaced(sql_error("42701", std::format("column name \"{}\" specified more than once", r[i].name)).error()));
        }
    }
    return r;
}

// PB1: a function returning record without OUT parameters takes a column
// definition list (its copy's cols, as a function of OUT parameters: its
// body's result checked against them, PostgreSQL's expectedDesc); another
// function none.
Expected<FunctionP> Binder::col_defs_applied(const ast::TableRef& t, const FunctionP& f, std::span<const RecordField> defs)
{
    if (!anonymous_record(*f)) {
        if (!t.has_col_defs) return f;
        const bool outs = std::ranges::any_of(f->args, [](const auto& a) { return a.mode == 'o' || a.mode == 'b' || a.mode == 't'; });
        return sql_error_at("42601", outs ? "a column definition list is redundant for a function with OUT parameters"
                                          : "a column definition list is only allowed for functions returning \"record\"",
                            t.col_defs_pos);
    }
    if (!t.has_col_defs) return sql_error_at("42601", "a column definition list is required for functions returning \"record\"", t.pos);
    auto g = std::make_shared<Function>(*f);
    for (const auto& d: defs) g->cols.emplace_back(d.name, d.type);
    g->ret = SqlType{TypeId::record, record_shape(defs)};
    g->col_defs = true;
    g->poly_key += std::format("|d{}", g->ret.mod);
    g->pl_key = nullptr;
    return g;
}

Expected<PlanP> Binder::json_table(const TableRef& t, Scope& fs)
{
    const auto& jt = *t.jtable;
    if (!jt.on_error.kind.empty() && jt.on_error.kind != "error" && jt.on_error.kind != "empty_array") {
        return Unexpected(with_position(sql_error_detail_hint("42601", "invalid ON ERROR behavior",
                                                              "Only EMPTY [ ARRAY ] or ERROR is allowed in the top-level ON ERROR clause.", "")
                                            .error(),
                                        jt.on_error.pos));
    }
    if (jt.path->kind != EK::literal || jt.path->lit != ast::Lit::string) {
        return sql_error_at("0A000", "only string constants are supported in JSON_TABLE path specification", leftmost_pos(*jt.path));
    }
    // The names of the columns and the paths: distinct (CheckDuplicateColumnOrPathNames).
    std::vector<std::string> seen{jt.path_name.empty() ? std::string("json_table_path_0") : jt.path_name};
    std::function<Expected<void>(const std::vector<ast::JsonTableCol>&)> check = [&](const std::vector<ast::JsonTableCol>& cols) -> Expected<void> {
        for (const auto& c: cols) {
            if (c.kind == ast::JsonTableCol::K::nested && c.name.empty()) {
                LOGOS_TRY_VOID(check(c.cols));
                continue;
            }
            if (std::ranges::find(seen, c.name) != seen.end()) {
                return sql_error_at("42712", std::format("duplicate JSON_TABLE column or path name: {}", c.name), c.pos);
            }
            seen.push_back(c.name);
            if (c.kind == ast::JsonTableCol::K::nested) {
                LOGOS_TRY_VOID(check(c.cols));
            }
        }
        return {};
    };
    LOGOS_TRY_VOID(check(jt.cols));
    std::vector<BExprP> args;
    LOGOS_TRY(auto item, json_context(*jt.context, jt.format, fs));
    args.push_back(item);
    JsonColumnCtx cctx;
    {
        auto c0 = mk(BK::column, SqlType{TypeId::jsonb});
        c0->index = 0;
        set_key(*c0);
        cctx.item = c0;
    }
    for (size_t i = 0; i < jt.passing.size(); i++) {
        LOGOS_TRY(auto v, expr(*jt.passing[i], fs));
        if (is_unknown(v)) {
            LOGOS_TRY(v, coerce(v, SqlType{TypeId::text}));
        }
        if (jt.formats[i].json) {
            LOGOS_TRY(v, json_formatted(v, jt.formats[i], false, jt.passing[i]->pos));
        }
        args.push_back(v);
        auto ci = mk(BK::column, v->type);
        ci->index = int(i + 1);
        set_key(*ci);
        cctx.passing.push_back(ci);
    }
    auto spec = std::make_shared<JsonTableSpec>();
    spec->names = jt.names;
    spec->error_on_error = jt.on_error.kind == "error";
    std::vector<std::string> names;
    std::vector<SqlType> types;
    auto path_of = [&](const std::string& text, ast::Pos pos) -> Expected<Value> {
        auto v = cast(Value::of_text(TypeId::text, pool_.keep(text)), SqlType{TypeId::jsonpath}, pool_);
        if (!v) return Unexpected(with_position(std::move(v.error()), pos));
        return *v;
    };
    std::function<Expected<std::shared_ptr<const JsonTablePlan>>(const std::vector<ast::JsonTableCol>&, const std::string&, ast::Pos)> level =
        [&](const std::vector<ast::JsonTableCol>& cols, const std::string& path, ast::Pos ppos) -> Expected<std::shared_ptr<const JsonTablePlan>> {
        auto scan = std::make_shared<JsonTablePlan>();
        LOGOS_TRY(scan->path, path_of(path, ppos));
        bool ordinality = false;
        for (const auto& c: cols) {
            if (c.kind == ast::JsonTableCol::K::nested) continue;
            scan->cols.push_back(spec->cols.size());
            names.push_back(c.name);
            if (c.kind == ast::JsonTableCol::K::ordinality) {
                if (ordinality) return sql_error_at("42601", "only one FOR ORDINALITY column is allowed", c.pos);
                ordinality = true;
                spec->cols.push_back(nullptr);
                types.push_back(SqlType{TypeId::int4});
                continue;
            }
            LOGOS_TRY(auto x, json_func(*c.fn, fs, &cctx));
            types.push_back(x->type);
            spec->cols.push_back(std::move(x));
        }
        std::shared_ptr<const JsonTablePlan> child;
        for (const auto& c: cols) {
            if (c.kind != ast::JsonTableCol::K::nested) continue;
            LOGOS_TRY(auto n, level(c.cols, c.path, c.path_pos));
            if (!child) child = n;
            else {
                auto j = std::make_shared<JsonTablePlan>();
                j->scan = false;
                j->left = child;
                j->right = n;
                child = j;
            }
        }
        scan->child = child;
        return std::shared_ptr<const JsonTablePlan>(scan);
    };
    LOGOS_TRY(spec->root, level(jt.cols, jt.path->text, jt.path->pos));
    auto one = std::make_shared<Plan>();
    one->kind = PK::one;
    auto plan = std::make_shared<Plan>();
    plan->kind = PK::project_set;
    plan->in = one;
    for (size_t i = 0; i < spec->cols.size(); i++) {
        SrfCall c;
        c.kind = SrfCall::Kind::json;
        c.col = int(i);
        c.type = types[i];
        c.args = args;
        c.jtable = spec;
        plan->srfs.push_back(std::move(c));
        plan->types.push_back(types[i]);
        plan->names.push_back(names[i]);
    }
    return plan;
}

Expected<BExprP> Binder::json_func(const Expr& e, Scope& s, const JsonColumnCtx* col)
{
    using B = JsonExprSpec::B;
    const auto& j = *e.json;
    const std::string& form = j.form;
    auto op = form == "json_exists" ? JsonExprSpec::Op::exists
              : form == "json_value" ? JsonExprSpec::Op::value
                                     : JsonExprSpec::Op::query;
    if (col && op == JsonExprSpec::Op::value) {
        // transformJsonTableColumns: a column of a composite type, a wrapper's or
        // quotes' JSON_QUERY's.
        bool composite = j.wrapper >= 0 || j.quotes >= 0;
        if (!composite) {
            LOGOS_TRY(auto t, type_named(j.ret, &st_));
            composite = t.id == TypeId::json || t.id == TypeId::jsonb || t.id == TypeId::record || t.id == TypeId::array;
        }
        if (composite) op = JsonExprSpec::Op::query;
    }
    const bool column = !j.column.empty();
    const std::string fname = form == "json_exists" ? "JSON_EXISTS" : form == "json_value" ? "JSON_VALUE" : "JSON_QUERY";
    // The behaviors each function allows (transformJsonFuncExpr's checks).
    auto check = [&](const ast::JsonClause::Behavior& b, std::string_view clause) -> Expected<void> {
        if (b.kind.empty()) return {};
        std::string_view allowed;
        bool ok = true;
        if (op == JsonExprSpec::Op::exists) {
            ok = b.kind == "error" || b.kind == "true" || b.kind == "false" || b.kind == "unknown";
            allowed = "Only ERROR, TRUE, FALSE, or UNKNOWN is allowed in {} for {}.";
        }
        else if (op == JsonExprSpec::Op::query) {
            ok = b.kind == "error" || b.kind == "null" || b.kind == "empty_array" || b.kind == "empty_object" || b.kind == "default";
            allowed = "Only ERROR, NULL, EMPTY ARRAY, EMPTY OBJECT, or DEFAULT expression is allowed in {} for {}.";
        }
        else {
            ok = b.kind == "error" || b.kind == "null" || b.kind == "default";
            allowed = "Only ERROR, NULL, or DEFAULT expression is allowed in {} for {}.";
        }
        if (ok) return {};
        const std::string fn = column ? (op == JsonExprSpec::Op::exists ? "EXISTS columns"
                                         : op == JsonExprSpec::Op::query ? "formatted columns"
                                                                         : "scalar columns")
                                      : fname + "()";
        return Unexpected(with_position(
            sql_error_detail_hint("42601",
                                  column ? std::format("invalid {} behavior for column \"{}\"", clause, j.column)
                                         : std::format("invalid {} behavior", clause),
                                  std::vformat(allowed, std::make_format_args(clause, fn)), "")
                .error(),
            b.pos));
    };
    if (op == JsonExprSpec::Op::exists && !j.on_empty.kind.empty()) {
        return sql_error_at("42601", "syntax error at or near \"ON\"", j.on_empty.pos);
    }
    LOGOS_TRY_VOID(check(j.on_empty, "ON EMPTY"));
    LOGOS_TRY_VOID(check(j.on_error, "ON ERROR"));
    if (j.returning && op != JsonExprSpec::Op::query && j.ret_format.json) {
        return sql_error_at("42601", std::format("cannot specify FORMAT JSON in RETURNING clause of {}()", fname), j.ret_format.pos);
    }
    if (op == JsonExprSpec::Op::query && j.quotes == 1 && j.wrapper >= 1) {
        return sql_error_at("42601", "SQL/JSON QUOTES behavior must not be specified when WITH WRAPPER is used", e.pos);
    }
    if (j.returning) {
        static constexpr std::string_view pseudo[] = {"record", "any", "anyelement", "anyarray", "anynonarray", "anyenum",
                                                      "anyrange", "anymultirange", "anycompatible", "anycompatiblearray",
                                                      "void", "trigger", "cstring", "internal", "unknown"};
        for (auto p: pseudo) {
            if (j.ret.name == p) return sql_error("0A000", "returning pseudo-types is not supported in SQL/JSON functions");
        }
    }
    // RETURNING: exists bool, value text, query jsonb by default.
    SqlType ret{op == JsonExprSpec::Op::exists ? TypeId::boolean : op == JsonExprSpec::Op::value ? TypeId::text : TypeId::jsonb};
    if (j.returning) {
        LOGOS_TRY(ret, type_named(j.ret, &st_));
        if (op == JsonExprSpec::Op::query && j.ret_format.json) {
            LOGOS_TRY_VOID(json_encoding_check(j.ret_format));
            if (!j.ret_format.encoding.empty() && ret.id != TypeId::bytea) {
                return sql_error_at("0A000", "cannot set JSON encoding for non-bytea output types", j.ret_format.pos);
            }
            // JSON_QUERY's too (Q-R24: utf16 output was utf8).
            if (!j.ret_format.encoding.empty() && strcasecmp(j.ret_format.encoding.c_str(), "utf8") != 0) {
                return Unexpected(with_position(
                    sql_error_detail_hint("0A000", "unsupported JSON encoding", "", "Only UTF8 JSON encoding is supported.").error(),
                    j.ret_format.pos));
            }
            if (ret.id != TypeId::bytea && ret.id != TypeId::json && ret.id != TypeId::jsonb && !is_string(ret.id)) {
                return sql_error_at("0A000", "cannot use JSON format with non-string output types", j.ret_format.pos);
            }
        }
    }
    // The context item: jsonb (a string's text parsed; json's cast).
    std::vector<BExprP> args;
    if (col) args.push_back(col->item);
    else {
        LOGOS_TRY(auto v, json_context(*e.args[0], j.formats[0], s));
        args.push_back(v);
    }
    // The path: jsonpath (an explicit cast's).
    {
        LOGOS_TRY(auto p, expr(*e.args[1], s));
        if (is_unknown(p)) {
            LOGOS_TRY(p, coerce(p, SqlType{TypeId::jsonpath}));
        }
        else if (p->type.id != TypeId::jsonpath) {
            if (!is_string(p->type.id)) {
                return sql_error_at("42804", std::format("JSON path expression must be of type jsonpath, not of type {}", tname(p->type)),
                                    e.args[1]->pos);
            }
            auto c = mk(BK::cast, SqlType{TypeId::jsonpath});
            c->args.push_back(p);
            set_key(*c);
            p = c;
        }
        args.push_back(p);
    }
    // PASSING: values as they are (JsonItemFromDatum makes them items); FORMAT JSON's
    // strings parsed.
    if (col) args.insert(args.end(), col->passing.begin(), col->passing.end());
    else for (size_t i = 0; i < j.names.size(); i++) {
        LOGOS_TRY(auto v, expr(*e.args[2 + i], s));
        if (is_unknown(v)) {
            LOGOS_TRY(v, coerce(v, SqlType{TypeId::text}));
        }
        if (j.formats[2 + i].json) {
            LOGOS_TRY(v, json_formatted(v, j.formats[2 + i], false, e.args[2 + i]->pos));
        }
        args.push_back(v);
    }
    auto spec = std::make_shared<JsonExprSpec>();
    spec->op = op;
    spec->wrapper = uint8_t(j.wrapper < 0 ? 0 : j.wrapper);
    spec->omit_quotes = op == JsonExprSpec::Op::value || j.quotes == 1;
    spec->names = j.names;
    spec->column = j.column;
    auto kind_of_b = [](const std::string& k, B dflt) {
        if (k.empty()) return dflt;
        if (k == "error") return B::error;
        if (k == "null") return B::null_;
        if (k == "true") return B::true_;
        if (k == "false") return B::false_;
        if (k == "unknown") return B::unknown;
        if (k == "empty_array") return B::empty_array;
        if (k == "empty_object") return B::empty_object;
        return B::default_;
    };
    spec->on_empty = kind_of_b(j.on_empty.kind, B::null_);
    spec->on_error = kind_of_b(j.on_error.kind, op == JsonExprSpec::Op::exists ? B::false_ : B::null_);
    // A DEFAULT: of no column, coerced to RETURNING's type (jsonb's when taken).
    auto deflt = [&](const ast::JsonClause::Behavior& b, bool& as_json) -> Expected<BExprP> {
        if (b.def < 0) return BExprP{};
        const auto& ae = *e.args[size_t(b.def)];
        const auto leftmost = [](const Expr& x) { return leftmost_pos(x); };
        if (ae.kind == EK::subquery || ae.kind == EK::exists || (ae.kind == EK::array && ae.query) || ae.over) {
            return sql_error_at("42804", "can only specify a constant, non-aggregate function, or operator expression for DEFAULT",
                                leftmost(ae));
        }
        LOGOS_TRY(auto d, expr(ae, s));
        if (d->kind == BK::srf) return sql_error_at("42804", "DEFAULT expression must not return a set", leftmost(ae));
        if (has_subplan_or_agg(*d)) {
            return sql_error_at("42804", "can only specify a constant, non-aggregate function, or operator expression for DEFAULT",
                                leftmost(ae));
        }
        // PostgreSQL's: a Const, a FuncExpr or an OpExpr; a column, a parameter
        // or an ARRAY[...] alone is none (Q-R24).
        // (a cast of a non-constant is PostgreSQL's CoerceViaIO or RelabelType: neither)
        if (d->kind == BK::column || d->kind == BK::outer || d->kind == BK::param || ae.kind == EK::array
            || (d->kind == BK::cast && has_column_ref(*d))) {
            return sql_error_at("42804", "can only specify a constant, non-aggregate function, or operator expression for DEFAULT",
                                leftmost(ae));
        }
        if (has_column_ref(*d)) return sql_error_at("42804", "DEFAULT expression must not contain column references", leftmost(ae));
        if (d->type.id == TypeId::jsonb && ret.id != TypeId::jsonb) {
            as_json = true;
            return d;
        }
        if (is_unknown(d)) return coerce_assign(d, ret, "");
        if (d->type.id == ret.id && (ret.mod < 0 || d->type.mod == ret.mod)) return d;
        const bool castable = is_string(ret.id) || is_string(d->type.id) || (is_numeric_category(d->type.id) && is_numeric_category(ret.id))
                              || datetime_castable(d->type.id, ret.id)
                              // json, jsonb: from each other and from strings (no cast from a number; Q-R24)
                              || ((ret.id == TypeId::json || ret.id == TypeId::jsonb) && (d->type.id == TypeId::json || d->type.id == TypeId::jsonb))
                              // int4 and boolean: explicit casts, as the behavior's (Q-R24)
                              || (d->type.id == TypeId::int4 && ret.id == TypeId::boolean)
                              || (d->type.id == TypeId::boolean && ret.id == TypeId::int4);
        if (!castable) {
            return Unexpected(with_position(
                sql_error_detail_hint("42846", std::format("cannot cast behavior expression of type {} to {}", tname(d->type), type_name(SqlType{ret.id})),
                                      "", std::format("You will need to explicitly cast the expression to type {}.", type_name(SqlType{ret.id})))
                    .error(),
                ae.pos));
        }
        if (d->kind == BK::constant) {
            auto v = cast(d->val, ret, pool_, is_string(ret.id));
            if (!v) return Unexpected(unplaced(std::move(v.error())));
            return constant(*v, ret);
        }
        auto c = mk(BK::cast, ret);
        c->flag = is_string(ret.id);
        c->args.push_back(d);
        set_key(*c);
        return c;
    };
    LOGOS_TRY(auto on_empty_def, deflt(j.on_empty, spec->empty_json));
    LOGOS_TRY(auto on_error_def, deflt(j.on_error, spec->error_json));
    spec->key = std::format("{}:{}:{}:{}:{}:{}:{}", int(spec->op), spec->wrapper, spec->omit_quotes, int(spec->on_empty), int(spec->on_error),
                            spec->empty_json, spec->error_json);
    for (const auto& n: spec->names) spec->key += ":" + n;
    spec->key += ":" + spec->column;
    auto r = mk(BK::json_expr, ret);
    r->args = std::move(args);
    r->lhs = on_empty_def;
    r->else_ = on_error_def;
    r->jspec = spec;
    set_key(*r);
    return r;
}

Expected<BExprP> Binder::is_json(const Expr& e, Scope& s)
{
    // transformJsonIsPredicate: text (a string's, bytea's as UTF8), json, jsonb.
    LOGOS_TRY(auto v, expr(*e.args[0], s));
    if (is_unknown(v) || (is_string(v->type.id) && v->type.id != TypeId::text)) {
        LOGOS_TRY(v, coerce(v, SqlType{TypeId::text}));
        if (v->type.id != TypeId::text) {
            auto c = mk(BK::cast, SqlType{TypeId::text});
            c->args.push_back(v);
            set_key(*c);
            v = c;
        }
    }
    else if (v->type.id == TypeId::bytea) {
        v = json_call_expr(JsonFn::from_bytes, SqlType{TypeId::text}, {v});
    }
    const TypeId t = v->type.id;
    if (t != TypeId::text && t != TypeId::json && t != TypeId::jsonb) {
        return sql_error_at("42804", std::format("cannot use type {} in IS JSON predicate", tname(v->type)), e.args[0]->pos);
    }
    const auto& k = e.json->form;
    const int64_t kind = k == "scalar" ? 1 : k == "array" ? 2 : k == "object" ? 3 : 0;
    auto r = json_call_expr(JsonFn::is_json, SqlType{TypeId::boolean},
                            {v, constant(Value::of_int(TypeId::int4, kind), SqlType{TypeId::int4}), bool_const(e.json->unique == 1)});
    if (e.negated) return call(Fn::not_, SqlType{TypeId::boolean}, {r});
    return r;
}

Expected<std::vector<BExprP>> Binder::json_path_args(const std::string& name, std::vector<BExprP> args)
{
    auto nofn = [&](bool count) {
        std::string r = name + "(";
        for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->type);
        if (count) {
            return sql_error_detail_hint("42883", std::format("function {}) does not exist", r),
                                         "No function of that name accepts the given number of arguments.", "");
        }
        return sql_error_detail_hint("42883", std::format("function {}) does not exist", r),
                                     "No function of that name accepts the given argument types.",
                                     "You might need to add explicit type casts.");
    };
    if (args.size() < 2 || args.size() > 4) return nofn(true);
    const TypeId want[] = {TypeId::jsonb, TypeId::jsonpath, TypeId::jsonb, TypeId::boolean};
    for (size_t i = 0; i < args.size(); i++) {
        if (!is_unknown(args[i]) && args[i]->type.id != want[i]) return nofn(false);
    }
    for (size_t i = 0; i < args.size(); i++) {
        LOGOS_TRY(args[i], coerce(args[i], SqlType{want[i]}));
    }
    if (args.size() < 3) {
        LOGOS_TRY(auto vars, coerce(constant(Value::of_text(TypeId::unknown, "{}"), SqlType{TypeId::unknown}), SqlType{TypeId::jsonb}));
        args.push_back(std::move(vars));
    }
    if (args.size() < 4) args.push_back(constant(Value::of_bool(false), SqlType{TypeId::boolean}));
    // The _tz functions' time zone usage (J3.3), not an argument of PostgreSQL's.
    args.push_back(constant(Value::of_bool(name.ends_with("_tz")), SqlType{TypeId::boolean}));
    return args;
}

Expected<BExprP> Binder::json_func(const std::string& name, std::vector<BExprP>& args, bool& found)
{
    // J2.3's constructors: any types.
    {
        const bool b = name.starts_with("jsonb") || name == "to_jsonb";
        const SqlType rt{b ? TypeId::jsonb : TypeId::json};
        const bool json_name = name.starts_with("json");
        const std::string_view base = json_name ? std::string_view(name).substr(b ? 5 : 4) : std::string_view();
        auto none = [&](bool count) {
            std::string r = name + "(";
            for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->type);
            if (count) {
                return sql_error_detail_hint("42883", std::format("function {}) does not exist", r),
                                             "No function of that name accepts the given number of arguments.", "");
            }
            return sql_error_detail_hint("42883", std::format("function {}) does not exist", r),
                                         "No function of that name accepts the given argument types.",
                                         "You might need to add explicit type casts.");
        };
        auto mod_of = [&](const BExprP& e) { return constant(Value::of_int(TypeId::int4, e->type.mod), SqlType{TypeId::int4}); };
        if (name == "to_json" || name == "to_jsonb") {
            found = true;
            if (args.size() != 1) return none(true);
            LOGOS_TRY(auto v, json_value_arg(args[0]));
            return json_call_expr(JsonFn::to_json, rt, {v->args[1], v->args[2]});
        }
        if (name == "json_populate_record" || name == "jsonb_populate_record") {
            // PB1: a record of the base's type (its fields' keys).
            found = true;
            if (args.size() != 2) return none(true);
            if (is_unknown(args[0])) return sql_error("42804", "could not determine polymorphic type because input has type unknown");
            if (args[0]->type.id != TypeId::record) return sql_error("22023", std::format("first argument of {} must be a row type", name));
            if (record_shape_fields(args[0]->type.mod).empty()) return no_row_type(name);
            const SqlType jt{b ? TypeId::jsonb : TypeId::json};
            if (!(is_unknown(args[1]) || args[1]->type.id == jt.id)) return none(false);
            LOGOS_TRY(args[1], coerce(args[1], jt));
            return json_call_expr(JsonFn::populate_record, args[0]->type, {args[0], args[1]});
        }
        if (name == "json_to_record" || name == "jsonb_to_record" || name == "json_to_recordset" || name == "jsonb_to_recordset") {
            // PB1: a record of no known shape (a FROM's column definition list says it).
            found = true;
            return sql_error("0A000", "function returning record called in context that cannot accept type record");
        }
        if (name == "row_to_json" || name == "array_to_json") {
            found = true;
            if (args.empty() || args.size() > 2) return none(true);
            const TypeId want = name == "row_to_json" ? TypeId::record : TypeId::array;
            if (args[0]->type.id != want) return none(false);
            BExprP pretty = constant(Value::of_bool(false), SqlType{TypeId::boolean});
            if (args.size() == 2) {
                if (!(is_unknown(args[1]) || args[1]->type.id == TypeId::boolean)) return none(false);
                LOGOS_TRY(pretty, coerce(args[1], SqlType{TypeId::boolean}));
            }
            return json_call_expr(JsonFn::row_to_json, SqlType{TypeId::json}, {args[0], mod_of(args[0]), pretty});
        }
        if (json_name && (base == "_build_object" || base == "_build_array")) {
            found = true;
            const bool obj = base == "_build_object";
            if (obj && args.size() % 2) {
                return sql_error_detail_hint("22023", "argument list must have even number of elements", "",
                                             std::format("The arguments of {}() must consist of alternating keys and values.", name));
            }
            std::vector<BExprP> xs;
            for (size_t i = 0; i < args.size(); i++) {
                if (obj && i % 2 == 0) {
                    LOGOS_TRY(auto k, json_key_arg(args[i]));
                    xs.push_back(std::move(k));
                }
                else {
                    LOGOS_TRY(auto v, json_value_arg(args[i]));
                    xs.push_back(std::move(v));
                }
            }
            return json_call_expr(obj ? JsonFn::build_object : JsonFn::build_array, rt, std::move(xs));
        }
        if (json_name && base == "_object") {
            found = true;
            if (args.empty() || args.size() > 2) return none(true);
            for (auto& a: args) {
                if (!(is_unknown(a) || (a->type.id == TypeId::array && is_string(a->type.elem)))) return none(false);
                LOGOS_TRY(a, coerce(a, SqlType::array_of(SqlType{TypeId::text})));
            }
            return json_call_expr(JsonFn::object, rt, args);
        }
    }
    // The arguments after the first: `req` then `opt` (defaults: def()); a letter
    // each: 't' text, 'i' int4, 'a' text[], 'j' jsonb, 'b' boolean, 'v' VARIADIC
    // text (a text[] of the rest).
    struct F {
        std::string_view name;
        JsonFn fn;
        std::string_view req, opt;
        bool jsonb;
    };
    static const F fs[] = {
        {"json_typeof", JsonFn::typeof_, "", "", false}, {"jsonb_typeof", JsonFn::typeof_, "", "", true},
        {"json_array_length", JsonFn::array_length, "", "", false}, {"jsonb_array_length", JsonFn::array_length, "", "", true},
        {"json_extract_path", JsonFn::path, "v", "", false}, {"jsonb_extract_path", JsonFn::path, "v", "", true},
        {"json_extract_path_text", JsonFn::path_text, "v", "", false}, {"jsonb_extract_path_text", JsonFn::path_text, "v", "", true},
        {"json_object_field", JsonFn::field, "t", "", false}, {"jsonb_object_field", JsonFn::field, "t", "", true},
        {"json_object_field_text", JsonFn::field_text, "t", "", false}, {"jsonb_object_field_text", JsonFn::field_text, "t", "", true},
        {"json_array_element", JsonFn::element, "i", "", false}, {"jsonb_array_element", JsonFn::element, "i", "", true},
        {"json_array_element_text", JsonFn::element_text, "i", "", false},
        {"jsonb_array_element_text", JsonFn::element_text, "i", "", true},
        {"jsonb_contains", JsonFn::contains, "j", "", true}, {"jsonb_contained", JsonFn::contained, "j", "", true},
        {"jsonb_exists", JsonFn::exists, "t", "", true}, {"jsonb_exists_any", JsonFn::exists_any, "a", "", true},
        {"jsonb_exists_all", JsonFn::exists_all, "a", "", true}, {"jsonb_concat", JsonFn::concat, "j", "", true},
        {"jsonb_delete_path", JsonFn::delete_path, "a", "", true},
        {"jsonb_set", JsonFn::set, "aj", "b", true}, {"jsonb_set_lax", JsonFn::set_lax, "aj", "bt", true},
        {"jsonb_insert", JsonFn::insert, "aj", "b", true},
        {"json_strip_nulls", JsonFn::strip_nulls, "", "b", false}, {"jsonb_strip_nulls", JsonFn::strip_nulls, "", "b", true},
        {"jsonb_pretty", JsonFn::pretty, "", "", true},
        // jsonb_delete(jsonb, text | int | VARIADIC text[]): resolved below
        {"jsonb_delete", JsonFn::delete_key, "t", "", true},
    };
    {
        // jsonb_path_exists, _match, _query_array, _query_first and their _tz (no
        // datetime methods yet: the same).
        std::string_view base = name;
        if (base.ends_with("_tz")) base.remove_suffix(3);
        const std::pair<std::string_view, JsonFn> paths[] = {{"jsonb_path_exists", JsonFn::path_exists},
                                                             {"jsonb_path_match", JsonFn::path_match},
                                                             {"jsonb_path_query_array", JsonFn::path_query_array},
                                                             {"jsonb_path_query_first", JsonFn::path_query_first}};
        for (const auto& [n, pf]: paths) {
            if (n != base) continue;
            found = true;
            LOGOS_TRY(auto xs, json_path_args(name, args));
            const SqlType rt{pf == JsonFn::path_exists || pf == JsonFn::path_match ? TypeId::boolean : TypeId::jsonb};
            return json_call_expr(pf, rt, std::move(xs));
        }
    }
    const F* f = nullptr;
    for (const auto& x: fs) {
        if (x.name == name) f = &x;
    }
    found = f != nullptr;
    if (!f) return BExprP{};
    // PostgreSQL 19's: DETAIL tells a wrong count from wrong types.
    auto nofn_of = [&](bool count) {
        std::string r = name + "(";
        for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->type);
        if (count) {
            return sql_error_detail_hint("42883", std::format("function {}) does not exist", r),
                                         "No function of that name accepts the given number of arguments.", "");
        }
        return sql_error_detail_hint("42883", std::format("function {}) does not exist", r),
                                     "No function of that name accepts the given argument types.",
                                     "You might need to add explicit type casts.");
    };
    auto nofn = [&] { return nofn_of(false); };
    const SqlType jt{f->jsonb ? TypeId::jsonb : TypeId::json};
    const SqlType text{TypeId::text};
    if (args.empty()) return nofn_of(true);
    JsonFn fn = f->fn;
    std::string_view req = f->req;
    if (fn == JsonFn::delete_key) {
        // PostgreSQL's overloads: an integer an index, a text[] keys, texts VARIADIC.
        if (args.size() == 2 && (args[1]->type.id == TypeId::int2 || args[1]->type.id == TypeId::int4)) {
            fn = JsonFn::delete_index;
            req = "i";
        }
        else if (args.size() > 2) {
            fn = JsonFn::delete_keys;
            req = "v";
        }
    }
    const bool variadic = req == "v";
    if (variadic ? args.size() < 2 : (args.size() < 1 + req.size() || args.size() > 1 + req.size() + f->opt.size())) {
        return nofn_of(true);
    }
    if (!is_unknown(args[0]) && args[0]->type.id != jt.id) return nofn();
    LOGOS_TRY(args[0], coerce(args[0], jt));
    std::vector<BExprP> xs{args[0]};
    auto arg = [&](char k, BExprP e) -> Expected<BExprP> {
        const TypeId t = e->type.id;
        const bool u = is_unknown(e);
        switch (k) {
            case 't':
                if (!(is_string(t) || u)) return nofn();
                return coerce(e, text);
            case 'i':
                if (!(t == TypeId::int2 || t == TypeId::int4 || u)) return nofn();
                return coerce(e, SqlType{TypeId::int4});
            case 'a':
                if (!(u || (t == TypeId::array && is_string(e->type.elem)))) return nofn();
                return coerce(e, SqlType::array_of(text));
            case 'j':
                if (!(u || t == TypeId::jsonb)) return nofn();
                return coerce(e, SqlType{TypeId::jsonb});
            case 'b':
                if (!(u || t == TypeId::boolean)) return nofn();
                return coerce(e, SqlType{TypeId::boolean});
        }
        return nofn();
    };
    if (variadic) {
        std::vector<BExprP> rest;
        for (size_t i = 1; i < args.size(); i++) {
            LOGOS_TRY(auto e, arg('t', args[i]));
            rest.push_back(std::move(e));
        }
        xs.push_back(call(Fn::array_ctor, SqlType::array_of(text), std::move(rest)));
    }
    else {
        for (size_t i = 1; i < args.size(); i++) {
            const char k = i - 1 < req.size() ? req[i - 1] : f->opt[i - 1 - req.size()];
            LOGOS_TRY(auto e, arg(k, args[i]));
            xs.push_back(std::move(e));
        }
        // The optional arguments' defaults, PostgreSQL's.
        for (size_t i = args.size() - 1 - req.size(); i < f->opt.size(); i++) {
            if (f->opt[i] == 'b') {
                const bool d = fn == JsonFn::set || fn == JsonFn::set_lax;   // create_if_missing
                xs.push_back(constant(Value::of_bool(d), SqlType{TypeId::boolean}));
            }
            else {
                xs.push_back(constant(Value::of_text(TypeId::text, "use_json_null"), text));
            }
        }
    }
    return json_call_expr(fn, json_result(fn, jt), std::move(xs));
}

}
