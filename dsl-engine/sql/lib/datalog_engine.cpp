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

// Datalog on the core (docs/sql-engine-design.md, 5.5): a rule compiled per
// variant into a left-deep plan of the core's operators, its literals in Q2's
// greedy order; strata in order, a recursive one in rounds over windows of
// append-only relations.

#include "dl_state.hpp"
#include "engine.hpp"
#include "relation.hpp"

#include <memoria/sql/datalog_engine.hpp>

#include <algorithm>
#include <deque>
#include <bit>
#include <cctype>
#include <unordered_set>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <ostream>
#include <set>

namespace memoria::sql {

using namespace memoria::ee;

SqlType type_of(Kind k) noexcept
{
    switch (k) {
        case Kind::number: return SqlType{TypeId::int8};
        case Kind::unsigned_: return SqlType{TypeId::ubigint};
        case Kind::float_: return SqlType{TypeId::float8};
        case Kind::symbol: return SqlType{TypeId::text};
        case Kind::boolean: return SqlType{TypeId::boolean};
    }
    return SqlType{TypeId::int8};
}

namespace {

// The variables an expression needs bound: an aggregate's outer ones.
void needed(const ExprPtr& e, std::set<int>& r);

void needed_body(const std::vector<Literal>& body, std::set<int>& r)
{
    for (const auto& l: body) {
        if (l.kind == LitKind::constraint) {
            needed(l.cond, r);
        }
        else {
            for (const auto& a: l.atom.args) {
                needed(a, r);
            }
        }
    }
}

void needed(const ExprPtr& e, std::set<int>& r)
{
    if (!e) {
        return;
    }
    switch (e->op) {
        case ExprOp::var:
            r.insert(e->var);
            break;
        case ExprOp::aggregate: {
            std::set<int> inner;
            for (const auto& a: e->args) {
                needed(a, inner);
            }
            needed_body(e->body, inner);
            for (int l: e->locals) {
                inner.erase(l);
            }
            r.insert(inner.begin(), inner.end());
            break;
        }
        default:
            for (const auto& a: e->args) {
                needed(a, r);
            }
    }
}

bool all_bound(const ExprPtr& e, const std::vector<bool>& bound)
{
    std::set<int> n;
    needed(e, n);
    return std::all_of(n.begin(), n.end(), [&](int v) { return bound[size_t(v)]; });
}

const std::map<std::string, DlFn, std::less<>>& dl_functors()
{
    static const std::map<std::string, DlFn, std::less<>> m{
        {"=", DlFn::eq}, {"!=", DlFn::ne}, {"<", DlFn::lt}, {"<=", DlFn::le}, {">", DlFn::gt}, {">=", DlFn::ge},
        {"+", DlFn::add}, {"-", DlFn::sub}, {"*", DlFn::mul}, {"/", DlFn::div}, {"%", DlFn::mod}, {"^", DlFn::pow},
        {"min", DlFn::min}, {"max", DlFn::max}, {"neg", DlFn::neg},
        {"band", DlFn::band}, {"bor", DlFn::bor}, {"bxor", DlFn::bxor}, {"bshl", DlFn::bshl}, {"bshr", DlFn::bshr},
        {"bshru", DlFn::bshru}, {"bnot", DlFn::bnot},
        {"land", DlFn::land}, {"lor", DlFn::lor}, {"lxor", DlFn::lxor}, {"lnot", DlFn::lnot},
        {"cat", DlFn::cat}, {"strlen", DlFn::strlen}, {"substr", DlFn::substr}, {"ord", DlFn::ord},
        {"to_number", DlFn::to_number}, {"to_string", DlFn::to_string}, {"to_unsigned", DlFn::to_unsigned},
        {"to_float", DlFn::to_float}, {"match", DlFn::match}, {"contains", DlFn::contains},
        {"true", DlFn::true_}, {"false", DlFn::false_}, {"not", DlFn::not_}, {"autoinc", DlFn::autoinc},
        {"@pack", DlFn::pack}, {"@rf", DlFn::rec_field},
    };
    return m;
}

// The plan being built: its row's columns, a variable's column (-1 unbound),
// the hoisted aggregates' columns.
struct Pipe {
    PlanP plan;
    std::vector<SqlType> types;
    std::vector<int> col;
    std::map<const Expr*, int> agg_col;
};

PlanP node(PK kind, const Pipe& p)
{
    auto n = std::make_shared<Plan>();
    n->kind = kind;
    n->in = p.plan;
    n->types = p.types;
    return n;
}

BExprP mk(BK kind, SqlType t)
{
    auto e = std::make_shared<BExpr>();
    e->kind = kind;
    e->type = t;
    return e;
}

BExprP column(const Pipe& p, int col)
{
    auto e = mk(BK::column, p.types[size_t(col)]);
    e->index = col;
    return e;
}

}

struct DatalogEngine::Impl {
    Analysed a;
    std::vector<std::unique_ptr<Relation>> rels;
    TextPool consts;      // the program's constants' strings
    TextPool run_pool;    // a rule's run's strings
    DlState dl;
    DatalogStats stats;
    std::string compile_error;
    std::vector<Value> no_params;
    Row fact_row;
    JitMode jit = jit_mode_from_env();

    // A counting term's compilation (8.2, I3): the literal read from the
    // step's changes (-1: none), the others before it from the new state
    // and after it from the old; `all_old`: every literal from the old state
    // (the counts' first pass). No semi-joins: they hide derivations.
    bool term{};
    bool all_old{};
    int term_delta{-1};
    // A semi-naive continuation's variant (I3): the delta literal from the
    // step's changes, the others from the new state.
    bool cont{};

    LookupView view_of(int li) const noexcept
    {
        if (all_old) return LookupView::old;
        if (cont) return LookupView::cur;
        if (!term || term_delta < 0) return LookupView::cur;
        return li < term_delta ? LookupView::cur : LookupView::old;
    }

    explicit Impl(Analysed an): a(std::move(an))
    {
        for (const auto& r: a.program.rels) {
            std::vector<SqlType> types;
            for (const auto& at: r.attrs) types.push_back(type_of(at.kind));
            rels.push_back(std::make_unique<Relation>(types));
        }
    }

    const Program& p() const noexcept { return a.program; }

    std::string err(Loc l, const std::string& what) const
    {
        return std::format("{}:{}:{}: {}", a.program.file, l.line, l.column, what);
    }

    void error(Loc l, const std::string& what)
    {
        if (compile_error.empty()) compile_error = err(l, what);
    }

    // ---- expressions

    // The aggregates of an expression (not those inside another's body) as
    // `apply`s on the pipe, before the expression reads their columns.
    void hoist(const ExprPtr& e, Pipe& pipe, int vars)
    {
        if (!e) return;
        if (e->op == ExprOp::aggregate) {
            if (!pipe.agg_col.contains(e.get())) aggregate(e, pipe, vars);
            return;
        }
        for (const auto& x: e->args) hoist(x, pipe, vars);
    }

    BExprP expr(const ExprPtr& e, const Pipe& pipe)
    {
        switch (e->op) {
            case ExprOp::var: {
                const int c = pipe.col[size_t(e->var)];
                if (c < 0) {
                    error(e->loc, std::format("variable {} is not bound here", e->name));
                    auto z = mk(BK::constant, type_of(e->kind));
                    z->val = Value::null_of(z->type.id);
                    return z;
                }
                return column(pipe, c);
            }
            case ExprOp::unnamed: {
                auto z = mk(BK::constant, SqlType{TypeId::int8});
                z->val = Value::of_int(TypeId::int8, 0);
                return z;
            }
            case ExprOp::constant: {
                const SqlType t = type_of(e->kind);
                auto c = mk(BK::constant, t);
                if (t.id == TypeId::text) {
                    c->val = Value::of_text(TypeId::text, consts.keep(e->text));
                    dl.ordinal(e->text);
                }
                else if (auto v = dl_parse(t.id, e->text)) {
                    c->val = *v;
                }
                else {
                    error(e->loc, std::format("'{}' is not a {}", e->text, to_string(e->kind)));
                    c->val = Value::null_of(t.id);
                }
                return c;
            }
            case ExprOp::aggregate: {
                auto it = pipe.agg_col.find(e.get());
                if (it == pipe.agg_col.end()) {
                    error(e->loc, "an aggregate where it cannot be evaluated");
                    return mk(BK::constant, type_of(e->kind));
                }
                return column(pipe, it->second);
            }
            case ExprOp::functor: {
                if (e->name == "range") {
                    error(e->loc, "range(...) gives several values: it is allowed only as `X = range(...)`");
                }
                auto f = mk(BK::dl, type_of(e->kind));
                auto it = dl_functors().find(e->name);
                if (it == dl_functors().end()) {
                    error(e->loc, std::format("functor '{}' is not known", e->name));
                }
                else {
                    f->dl = it->second;
                }
                for (const auto& x: e->args) f->args.push_back(expr(x, pipe));
                return f;
            }
        }
        return mk(BK::constant, SqlType{TypeId::int8});
    }

    // An aggregate as an `apply` of its subquery: the outer variables its body
    // reads (from the correlation frame), the body, the aggregate.
    void aggregate(const ExprPtr& e, Pipe& pipe, int vars)
    {
        Pipe sub;
        sub.col.assign(size_t(vars), -1);
        sub.plan = std::make_shared<Plan>();
        sub.plan->kind = PK::one;

        std::set<int> outer;
        needed(e, outer);
        if (!outer.empty()) {
            auto ext = node(PK::extend, sub);
            for (int v: outer) {
                const int c = pipe.col[size_t(v)];
                if (c < 0) continue;
                auto o = mk(BK::outer, pipe.types[size_t(c)]);
                o->index = c;
                sub.col[size_t(v)] = int(sub.types.size());
                sub.types.push_back(o->type);
                ext->exprs.push_back(o);
            }
            ext->types = sub.types;
            sub.plan = ext;
        }
        std::vector<bool> bound(size_t(vars), false);
        for (int v = 0; v < vars; v++) bound[size_t(v)] = sub.col[size_t(v)] >= 0;
        order_literals(e->body, -1, bound, sub, vars, /*in_aggregate=*/true, {});

        AggSpec spec;
        const std::string& fn = e->name;
        spec.fn = fn == "count" ? AggFn::dl_count : fn == "sum" ? AggFn::dl_sum : fn == "min" ? AggFn::dl_min
                : fn == "max" ? AggFn::dl_max : AggFn::dl_mean;
        if (!e->args.empty()) {
            hoist(e->args[0], sub, vars);
            spec.arg = expr(e->args[0], sub);
        }
        spec.type = spec.fn == AggFn::dl_count ? SqlType{TypeId::int8}
                  : spec.fn == AggFn::dl_mean ? SqlType{TypeId::float8}
                  : e->args.empty() ? SqlType{TypeId::int8} : type_of(e->args[0]->kind);
        std::vector<SqlType> out{spec.type};
        for (int w: e->witnesses) {
            if (sub.col[size_t(w)] < 0) continue;
            spec.witnesses.push_back(column(sub, sub.col[size_t(w)]));
            out.push_back(sub.types[size_t(sub.col[size_t(w)])]);
        }
        auto agg = node(PK::aggregate, sub);
        agg->aggs.push_back(spec);
        agg->types = out;

        auto app = node(PK::apply, pipe);
        app->in2 = agg;
        const int at = int(pipe.types.size());
        pipe.types.insert(pipe.types.end(), out.begin(), out.end());
        app->types = pipe.types;
        pipe.plan = app;
        pipe.agg_col[e.get()] = at;
        int wc = at + 1;
        for (int w: e->witnesses) {
            if (sub.col[size_t(w)] < 0) continue;
            pipe.col[size_t(w)] = wc++;
        }
    }

    // ---- rules

    // Appends the body's operators to the pipe, in Q2's greedy order;
    // `delta_lit` is the literal read from the delta (placed first), -1 none;
    // `head` the variables the head reads. An atom none of whose new variables
    // is read after it is a semi-join (not in an aggregate's body: there the
    // matches are counted).
    void order_literals(const std::vector<Literal>& body, int delta_lit, std::vector<bool>& bound, Pipe& pipe, int vars,
                        bool in_aggregate, const std::set<int>& head)
    {
        std::vector<int> rest;
        for (int i = 0; i < int(body.size()); i++) rest.push_back(i);
        auto take = [&](size_t pos) { rest.erase(rest.begin() + long(pos)); };

        while (!rest.empty()) {
            bool progress = false;
            for (size_t i = 0; i < rest.size();) {
                const Literal& l = body[size_t(rest[i])];
                if (l.kind == LitKind::constraint) {
                    const auto& c = l.cond;
                    if (c->name == "=") {
                        bool assigned = false;
                        for (int side = 0; side < 2 && !assigned; side++) {
                            const auto& v = c->args[size_t(side)];
                            const auto& other = c->args[size_t(1 - side)];
                            const bool to_var = v->op == ExprOp::var && !bound[size_t(v->var)];
                            const bool to_none = v->op == ExprOp::unnamed && other->op == ExprOp::aggregate;
                            if (to_var && other->op == ExprOp::functor && other->name == "range" && all_bound(other, bound)) {
                                for (const auto& x: other->args) hoist(x, pipe, vars);
                                auto r = node(PK::range, pipe);
                                for (const auto& x: other->args) r->exprs.push_back(expr(x, pipe));
                                pipe.col[size_t(v->var)] = int(pipe.types.size());
                                pipe.types.push_back(type_of(other->kind));
                                r->types = pipe.types;
                                pipe.plan = r;
                                bound[size_t(v->var)] = true;
                                assigned = true;
                                continue;
                            }
                            if ((to_var || to_none) && all_bound(other, bound)) {
                                hoist(other, pipe, vars);
                                if (to_var) {
                                    if (other->op == ExprOp::aggregate) {
                                        pipe.col[size_t(v->var)] = pipe.agg_col[other.get()];
                                    }
                                    else {
                                        auto x = node(PK::extend, pipe);
                                        x->exprs.push_back(expr(other, pipe));
                                        pipe.col[size_t(v->var)] = int(pipe.types.size());
                                        pipe.types.push_back(x->exprs[0]->type);
                                        x->types = pipe.types;
                                        pipe.plan = x;
                                    }
                                    bound[size_t(v->var)] = true;
                                }
                                if (other->op == ExprOp::aggregate) {
                                    for (int w: other->witnesses) bound[size_t(w)] = true;
                                }
                                assigned = true;
                            }
                        }
                        if (assigned) {
                            take(i);
                            progress = true;
                            continue;
                        }
                    }
                    if (all_bound(c, bound)) {
                        hoist(c, pipe, vars);
                        auto f = node(PK::filter, pipe);
                        f->pred = expr(c, pipe);
                        pipe.plan = f;
                        take(i);
                        progress = true;
                        continue;
                    }
                }
                else if (l.kind == LitKind::negation && !(term && !in_aggregate && rest[i] == delta_lit)) {
                    bool ready = true;
                    for (const auto& x: l.atom.args) {
                        ready = ready && (x->op == ExprOp::unnamed || all_bound(x, bound));
                    }
                    if (ready) {
                        for (const auto& x: l.atom.args) hoist(x, pipe, vars);
                        auto n = node(PK::lookup, pipe);
                        n->rel = rels[size_t(l.atom.rel_id)].get();
                        n->mode = LookupMode::anti;
                        if (!in_aggregate) n->view = view_of(rest[i]);
                        for (size_t c = 0; c < l.atom.args.size(); c++) {
                            if (l.atom.args[c]->op != ExprOp::unnamed) {
                                n->key_cols.push_back(uint32_t(c));
                                n->exprs.push_back(expr(l.atom.args[c], pipe));
                            }
                        }
                        pipe.plan = n;
                        take(i);
                        progress = true;
                        continue;
                    }
                }
                i++;
            }
            if (progress) {
                continue;
            }

            // An atom: the delta's first, else the one with the most bound columns.
            int best = -1;
            int best_bound = -1;
            for (size_t i = 0; i < rest.size(); i++) {
                const Literal& l = body[size_t(rest[i])];
                const bool neg_delta = term && !in_aggregate && l.kind == LitKind::negation && rest[i] == delta_lit;
                if (l.kind != LitKind::atom && !neg_delta) continue;
                bool placeable = true;
                int nb = 0;
                for (const auto& x: l.atom.args) {
                    if (x->op == ExprOp::var) {
                        nb += bound[size_t(x->var)];
                    }
                    else if (x->op != ExprOp::unnamed) {
                        if (all_bound(x, bound)) nb++;
                        else placeable = false;
                    }
                }
                if (!placeable) continue;
                if (rest[i] == delta_lit) {
                    best = int(i);
                    break;
                }
                if (nb > best_bound) {
                    best = int(i);
                    best_bound = nb;
                }
            }
            if (best < 0) {
                if (compile_error.empty()) compile_error = "a rule's body has literals no order can ground";
                return;
            }
            const int li = rest[size_t(best)];
            const Literal& l = body[size_t(li)];
            take(size_t(best));

            // The variables read after this atom.
            std::set<int> later = head;
            for (int r: rest) {
                std::vector<Literal> one{body[size_t(r)]};
                needed_body(one, later);
            }

            for (const auto& x: l.atom.args) {
                if (x->op != ExprOp::var && x->op != ExprOp::unnamed) hoist(x, pipe, vars);
            }
            auto n = node(PK::lookup, pipe);
            n->rel = rels[size_t(l.atom.rel_id)].get();
            const bool term_here = (term || cont) && !in_aggregate;
            n->delta = !term_here && li == delta_lit;
            if (term_here) {
                n->view = li == delta_lit ? (l.kind == LitKind::negation ? LookupView::neg_delta : LookupView::delta)
                                          : view_of(li);
                if (n->view == LookupView::neg_delta) {
                    for (size_t c = 0; c < l.atom.args.size(); c++) {
                        if (l.atom.args[c]->op != ExprOp::unnamed) n->neg_cols.push_back(uint32_t(c));
                    }
                }
            }
            std::map<int, uint32_t> first;   // a new variable's first column in the atom
            std::vector<std::pair<int, uint32_t>> newly;
            for (size_t c = 0; c < l.atom.args.size(); c++) {
                const auto& x = l.atom.args[c];
                if (x->op == ExprOp::unnamed) continue;
                if (x->op == ExprOp::var && !bound[size_t(x->var)]) {
                    if (auto it = first.find(x->var); it != first.end()) {
                        n->equal.emplace_back(it->second, uint32_t(c));
                    }
                    else {
                        first.emplace(x->var, uint32_t(c));
                        newly.emplace_back(x->var, uint32_t(c));
                    }
                    continue;
                }
                n->key_cols.push_back(uint32_t(c));
                n->exprs.push_back(expr(x, pipe));
            }
            bool read_later = false;
            for (auto [v, c]: newly) read_later = read_later || later.contains(v);
            if (!read_later && !in_aggregate && (!term || n->view == LookupView::cur || n->view == LookupView::old)) {
                // A counting term counts this atom's matches instead of listing them.
                n->mode = term ? LookupMode::count : LookupMode::semi;
            }
            else {
                for (auto [v, c]: newly) {
                    pipe.col[size_t(v)] = int(pipe.types.size());
                    pipe.types.push_back(n->rel->types()[c]);
                    n->take.push_back(c);
                }
                n->types = pipe.types;
            }
            for (auto [v, c]: newly) bound[size_t(v)] = true;
            pipe.plan = n;
        }
    }

    struct Compiled {
        PlanP plan;
        int head{};
        uint32_t uses{};   // a step's plan: compiled at its 64th use (J5)
    };

    void use(Compiled& c)
    {
        if (jit == JitMode::off || c.plan->jit) return;
        if (jit == JitMode::on || ++c.uses == 64) {
            Plan* one[] = {c.plan.get()};
            if (jit_compile(std::span<Plan* const>(one))) stats.compiled++;
        }
    }

    Compiled compile_rule(const Rule& r, int delta_lit)
    {
        Pipe pipe;
        pipe.col.assign(size_t(std::max(r.vars, 1)), -1);
        pipe.plan = std::make_shared<Plan>();
        pipe.plan->kind = PK::one;
        std::vector<bool> bound(size_t(std::max(r.vars, 1)), false);
        std::set<int> head;
        for (const auto& x: r.head.args) needed(x, head);
        order_literals(r.body, delta_lit, bound, pipe, r.vars, false, head);
        for (const auto& x: r.head.args) hoist(x, pipe, r.vars);
        auto proj = node(PK::project, pipe);
        proj->types.clear();
        for (const auto& x: r.head.args) {
            proj->exprs.push_back(expr(x, pipe));
            proj->types.push_back(proj->exprs.back()->type);
        }
        return {proj, r.head.rel_id};
    }

    // ---- choice-domain (V7.5)

    // The keys' values each choice relation has taken.
    std::vector<std::vector<std::unordered_set<std::string>>> chosen;

    // Whether the tuple may go in: no tuple there has its values of a key.
    // Taken, the values are the tuple's from then on.
    bool choose(int rel, RowRef t)
    {
        const auto& keys = p().rels[size_t(rel)].choice;
        if (keys.empty()) return true;
        if (chosen.size() < rels.size()) chosen.resize(rels.size());
        auto& sets = chosen[size_t(rel)];
        sets.resize(keys.size());
        std::vector<std::string> ks(keys.size());
        for (size_t k = 0; k < keys.size(); k++) {
            for (int c: keys[k]) {
                const Value& v = t[size_t(c)];
                if (v.type == TypeId::text) {
                    const uint32_t len = uint32_t(v.s.size());
                    ks[k].append(reinterpret_cast<const char*>(&len), 4);
                    ks[k] += v.s;
                }
                else {
                    const int64_t bits = v.type == TypeId::float8 ? std::bit_cast<int64_t>(v.f == 0 ? 0.0 : v.f) : v.i;
                    ks[k].append(reinterpret_cast<const char*>(&bits), 8);
                }
            }
            if (sets[k].contains(ks[k])) return false;
        }
        for (size_t k = 0; k < keys.size(); k++) sets[k].insert(std::move(ks[k]));
        return true;
    }

    // ---- evaluation

    Expected<void> run_rule(const Compiled& c)
    {
        Ctx ctx{nullptr, run_pool, no_params, {}, {}, {}};
        ctx.dl = &dl;
        Relation& to = *rels[size_t(c.head)];
        auto r = sql::run(*c.plan, ctx, [&](RowRef t) -> Expected<bool> {
            for (const auto& v: t) {
                if (v.null) return true;
            }
            if (to.contains(t) || !choose(c.head, t)) return true;
            LOGOS_TRY(bool fresh, to.insert(t));
            if (fresh) stats.derived++;
            return true;
        });
        run_pool.clear();
        LOGOS_TRY_VOID(std::move(r));
        return {};
    }

    // A fact (no body, constants in the head) goes in as it is, without a
    // plan: a program of facts is a load.
    Expected<bool> insert_fact(const Rule& r)
    {
        if (!r.body.empty()) return false;
        Row& t = fact_row;
        t.resize(r.head.args.size());
        const auto& types = rels[size_t(r.head.rel_id)]->types();
        for (size_t i = 0; i < t.size(); i++) {
            const auto& x = r.head.args[i];
            if (x->op != ExprOp::constant) return false;
            if (types[i].id == TypeId::text) {
                t[i] = Value::of_text(TypeId::text, x->text);
            }
            else if (auto v = dl_parse(types[i].id, x->text)) {
                t[i] = *v;
            }
            else {
                return false;   // the compiled rule reports it
            }
        }
        Relation& to = *rels[size_t(r.head.rel_id)];
        if (!to.contains(t) && !choose(r.head.rel_id, t)) return true;
        LOGOS_TRY(bool fresh, to.insert(t));
        LOGOS_TRY(uint32_t row, to.row_of(t));
        to.set_edb(row, true);
        if (fresh) {
            stats.derived++;
            for (const auto& v: t) {
                if (v.type == TypeId::text) dl.ordinal(v.s);
            }
        }
        return true;
    }

    // The tuples a plan's lookups read (J5's measure of its work).
    static size_t reads(const Plan& p)
    {
        size_t n = p.kind == PK::lookup && p.rel ? p.rel->size() : 0;
        if (p.in) n += reads(*p.in);
        if (p.in2) n += reads(*p.in2);
        return n;
    }

    // Compiles the plans (in one module) when the mode or `worth` says so.
    void maybe_compile(std::vector<Compiled>& cs, bool worth)
    {
        if (jit == JitMode::off || !(worth || jit == JitMode::on)) return;
        std::vector<Plan*> roots;
        for (auto& c: cs) {
            if (!c.plan->jit) roots.push_back(c.plan.get());
        }
        if (!roots.empty() && jit_compile(roots)) stats.compiled += roots.size();
    }

    void open_windows()
    {
        for (auto& r: rels) r->hi = r->size();
    }

    // A stratum's plans: the base rules, the semi-naive variants.
    struct StratumPlans {
        std::vector<Compiled> base, deltas;
    };

    Expected<StratumPlans> compile_stratum(const Stratum& s)
    {
        std::vector<bool> in_stratum(p().rels.size(), false);
        for (int r: s.rels) in_stratum[size_t(r)] = true;
        StratumPlans sp;
        open_windows();
        for (int ri: s.rules) {
            const Rule& r = p().rules[size_t(ri)];
            LOGOS_TRY(bool fact, insert_fact(r));
            if (fact) {
                continue;
            }
            sp.base.push_back(compile_rule(r, -1));
            if (s.recursive) {
                for (int li = 0; li < int(r.body.size()); li++) {
                    const auto& l = r.body[size_t(li)];
                    if (l.kind == LitKind::atom && in_stratum[size_t(l.atom.rel_id)]) {
                        sp.deltas.push_back(compile_rule(r, li));
                    }
                }
            }
        }
        if (!compile_error.empty()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}", compile_error);
        }
        return sp;
    }

    // The semi-naive rounds of a recursive stratum from its marks.
    Expected<void> rounds(const Stratum& s, StratumPlans& sp)
    {
        int n = 0;
        while (true) {
            open_windows();
            bool any = false;
            for (int r: s.rels) any = any || rels[size_t(r)]->hi > rels[size_t(r)]->mark;
            if (!any) break;
            stats.iterations++;
            if (++n == 3 || jit == JitMode::on) {
                size_t total = 0;
                for (int r: s.rels) total += rels[size_t(r)]->size();
                maybe_compile(sp.deltas, total >= 4096);
            }
            for (const auto& c: sp.deltas) {
                LOGOS_TRY_VOID(run_rule(c));
            }
            for (int r: s.rels) rels[size_t(r)]->mark = rels[size_t(r)]->hi;
        }
        return {};
    }

    // A stratum in batch: the base rules over the relations as they are (the
    // rows they read are known after them, what they derive is the first
    // delta), then the rounds.
    Expected<void> run_stratum(const Stratum& s, StratumPlans& sp)
    {
        open_windows();
        for (int r: s.rels) rels[size_t(r)]->mark = rels[size_t(r)]->hi;
        size_t base_reads = 0;
        for (auto& c: sp.base) base_reads += reads(*c.plan);
        maybe_compile(sp.base, base_reads >= 65536);
        for (auto& c: sp.base) {
            LOGOS_TRY_VOID(run_rule(c));
        }
        if (s.recursive) {
            LOGOS_TRY_VOID(rounds(s, sp));
        }
        return {};
    }

    std::vector<StratumPlans> plans;   // per stratum, made by run()
    bool ran{};

    Expected<void> run()
    {
        plans.clear();
        for (const auto& s: a.strata) {
            LOGOS_TRY(auto sp, compile_stratum(s));
            LOGOS_TRY_VOID(run_stratum(s, sp));
            plans.push_back(std::move(sp));
        }
        ran = true;
        return {};
    }

    // ---- steps (8.2)

    // The relations a stratum's rules read: positively, through a negation,
    // in an aggregate's body.
    struct Reads {
        std::set<int> pos, neg, agg;
    };

    static void expr_reads(const ExprPtr& e, Reads& r)
    {
        if (!e) return;
        if (e->op == ExprOp::aggregate) {
            Reads inner;
            body_reads(e->body, inner);
            r.agg.insert(inner.pos.begin(), inner.pos.end());
            r.agg.insert(inner.neg.begin(), inner.neg.end());
            r.agg.insert(inner.agg.begin(), inner.agg.end());
        }
        for (const auto& x: e->args) expr_reads(x, r);
    }

    static void body_reads(const std::vector<Literal>& body, Reads& r)
    {
        for (const auto& l: body) {
            if (l.kind == LitKind::constraint) {
                expr_reads(l.cond, r);
                continue;
            }
            (l.kind == LitKind::atom ? r.pos : r.neg).insert(l.atom.rel_id);
            for (const auto& x: l.atom.args) expr_reads(x, r);
        }
    }

    Reads stratum_reads(const Stratum& s) const
    {
        Reads r;
        for (int ri: s.rules) {
            const Rule& rule = p().rules[size_t(ri)];
            body_reads(rule.body, r);
            for (const auto& x: rule.head.args) expr_reads(x, r);
        }
        return r;
    }

    std::map<std::pair<int, int>, Compiled> term_plans, cont_plans;
    std::vector<bool> counts_made;   // per stratum
    std::vector<int> to_compact;
    std::vector<std::function<void(const DatalogDelta&)>> no_subs;
    std::map<int, std::vector<std::function<void(const DatalogDelta&)>>> subs;

    Compiled compile_mode(const Rule& r, int li, bool as_term, bool as_cont)
    {
        term = as_term;
        cont = as_cont;
        term_delta = li;
        Compiled c = compile_rule(r, li);
        term = cont = false;
        term_delta = -1;
        return c;
    }

    static int64_t& count_at(Relation& rel, uint32_t row)
    {
        if (rel.counts.size() <= row) rel.counts.resize(size_t(row) + 1, 0);
        return rel.counts[row];
    }

    // Runs a plan; each derived tuple with ctx.weight to fn(tuple, weight).
    template <typename Fn>
    Expected<void> run_weighted(const Plan& plan, Fn&& fn)
    {
        Ctx ctx{nullptr, run_pool, no_params, {}, {}, {}};
        ctx.dl = &dl;
        auto r = sql::run(plan, ctx, [&](RowRef t) -> Expected<bool> {
            for (const auto& v: t) {
                if (v.null) return true;
            }
            LOGOS_TRY_VOID(fn(t, ctx.weight));
            return true;
        });
        run_pool.clear();
        LOGOS_TRY_VOID(std::move(r));
        return {};
    }

    // The derivation counts of a non-recursive stratum's relation from its
    // present state: an input fact is one, each binding of a rule's body one.
    Expected<void> make_counts(const Stratum& s)
    {
        for (int rid: s.rels) {
            Relation& rel = *rels[size_t(rid)];
            rel.counts.assign(rel.size(), 0);
            for (size_t r = 0; r < rel.size(); r++) {
                if (rel.flags(r) & Relation::EDB) rel.counts[r] = 1;
            }
            rel.counted = true;
        }
        open_windows();
        for (int ri: s.rules) {
            const Rule& rule = p().rules[size_t(ri)];
            if (rule.body.empty()) continue;
            Compiled c = compile_mode(rule, -1, true, false);
            if (!compile_error.empty()) return make_error(ErrorCode::INVALID_ARGUMENT, "{}", compile_error);
            Relation& head = *rels[size_t(c.head)];
            LOGOS_TRY_VOID(run_weighted(*c.plan, [&](RowRef t, int64_t w) -> Expected<void> {
                LOGOS_TRY(uint32_t row, head.row_of(t));
                count_at(head, row) += w;
                return {};
            }));
        }
        return {};
    }

    Expected<void> counting(const Stratum& s, const std::vector<std::vector<std::pair<uint32_t, int>>>& edb_flips)
    {
        std::vector<std::pair<int, uint32_t>> touched;
        for (int rid: s.rels) {
            Relation& rel = *rels[size_t(rid)];
            for (auto [row, w]: edb_flips[size_t(rid)]) {
                count_at(rel, row) += w;
                touched.emplace_back(rid, row);
            }
        }
        open_windows();
        for (int ri: s.rules) {
            const Rule& rule = p().rules[size_t(ri)];
            for (int li = 0; li < int(rule.body.size()); li++) {
                const Literal& l = rule.body[size_t(li)];
                if (l.kind == LitKind::constraint || !rels[size_t(l.atom.rel_id)]->changed()) continue;
                auto key = std::make_pair(ri, li);
                auto it = term_plans.find(key);
                if (it == term_plans.end()) {
                    it = term_plans.emplace(key, compile_mode(rule, li, true, false)).first;
                    if (!compile_error.empty()) return make_error(ErrorCode::INVALID_ARGUMENT, "{}", compile_error);
                }
                use(it->second);
                const int hid = it->second.head;
                Relation& head = *rels[size_t(hid)];
                LOGOS_TRY_VOID(run_weighted(*it->second.plan, [&](RowRef t, int64_t w) -> Expected<void> {
                    LOGOS_TRY(uint32_t row, head.row_of(t));
                    count_at(head, row) += w;
                    touched.emplace_back(hid, row);
                    return {};
                }));
            }
        }
        for (auto [rid, row]: touched) {
            Relation& rel = *rels[size_t(rid)];
            const bool in = count_at(rel, row) > 0;
            if (bool(rel.flags(row) & Relation::NEW) != in) rel.set_new(row, in);
        }
        return {};
    }

    Expected<void> continuation(size_t si, const std::vector<size_t>& start)
    {
        const Stratum& s = a.strata[si];
        std::vector<bool> in_stratum(p().rels.size(), false);
        for (int r: s.rels) in_stratum[size_t(r)] = true;
        open_windows();
        for (int r: s.rels) rels[size_t(r)]->mark = start[size_t(r)];
        for (int ri: s.rules) {
            const Rule& rule = p().rules[size_t(ri)];
            for (int li = 0; li < int(rule.body.size()); li++) {
                const Literal& l = rule.body[size_t(li)];
                if (l.kind != LitKind::atom || in_stratum[size_t(l.atom.rel_id)] || !rels[size_t(l.atom.rel_id)]->changed()) {
                    continue;
                }
                auto key = std::make_pair(ri, li);
                auto it = cont_plans.find(key);
                if (it == cont_plans.end()) {
                    it = cont_plans.emplace(key, compile_mode(rule, li, false, true)).first;
                    if (!compile_error.empty()) return make_error(ErrorCode::INVALID_ARGUMENT, "{}", compile_error);
                }
                use(it->second);
                LOGOS_TRY_VOID(run_rule(it->second));
            }
        }
        return rounds(s, plans[si]);
    }

    Expected<void> recompute(size_t si)
    {
        const Stratum& s = a.strata[si];
        // The stratum's relations rebuilt aside: its plans made over them.
        std::vector<std::unique_ptr<Relation>> aside;
        for (int r: s.rels) {
            aside.push_back(std::make_unique<Relation>(rels[size_t(r)]->types()));
        }
        for (size_t i = 0; i < s.rels.size(); i++) {
            Relation& real = *rels[size_t(s.rels[i])];
            Row t(real.types().size());
            for (size_t r = 0; r < real.size(); r++) {
                if (!(real.flags(r) & Relation::EDB)) continue;
                real.rows().decode(r, t);
                LOGOS_TRY(bool in, aside[i]->insert(t));
                (void)in;
            }
            std::swap(rels[size_t(s.rels[i])], aside[i]);
        }
        auto ran_aside = [&]() -> Expected<void> {
            LOGOS_TRY(auto sp, compile_stratum(s));
            return run_stratum(s, sp);
        }();
        for (size_t i = 0; i < s.rels.size(); i++) std::swap(rels[size_t(s.rels[i])], aside[i]);
        LOGOS_TRY_VOID(std::move(ran_aside));

        // The difference applied.
        for (size_t i = 0; i < s.rels.size(); i++) {
            Relation& real = *rels[size_t(s.rels[i])];
            Relation& fresh = *aside[i];
            Row t(real.types().size());
            const size_t n = real.size();
            for (size_t r = 0; r < n; r++) {
                real.rows().decode(r, t);
                const bool in = fresh.contains(t);
                if (bool(real.flags(r) & Relation::NEW) != in) real.set_new(uint32_t(r), in);
            }
            for (size_t r = 0; r < fresh.size(); r++) {
                fresh.rows().decode(r, t);
                LOGOS_TRY(uint32_t row, real.row_of(t));
                if (!(real.flags(row) & Relation::NEW)) real.set_new(row, true);
            }
            real.counted = false;
            to_compact.push_back(s.rels[i]);
        }
        if (!s.recursive) counts_made[si] = false;   // made again before the next step
        return {};
    }

    Expected<std::vector<DatalogDelta>> step(std::span<const DatalogChange> changes)
    {
        if (!ran) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "a step before the program's first run");
        }
        // A choice depends on the order the tuples come in: a deletion would
        // have to choose again from what the others' choices left.
        for (const auto& rel: p().rels) {
            if (!rel.choice.empty()) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}' is choice-domain: it is not incremental", rel.name);
            }
        }
        // The rows dead since the last step's outputs were read: a recursive
        // stratum's relations keep none (its rounds read windows of row
        // numbers), the others while they are fewer than the live.
        for (int r: to_compact) {
            if (rels[size_t(r)]->dead()) {
                LOGOS_TRY_VOID(rels[size_t(r)]->compact());
            }
        }
        to_compact.clear();
        for (auto& r: rels) {
            if (r->dead() > 1024 && r->dead() > r->live()) {
                LOGOS_TRY_VOID(r->compact());
            }
        }
        // The changes checked before anything changes: a failed step is none.
        for (const auto& ch: changes) {
            const int id = p().find_rel(ch.rel);
            if (id < 0) return make_error(ErrorCode::NOT_FOUND, "relation '{}' is not declared", ch.rel);
            LOGOS_TRY_VOID(check_tuple(id, ch.tuple));
        }
        if (counts_made.empty()) counts_made.assign(a.strata.size(), false);
        std::vector<bool> has_rules(p().rels.size(), false);
        for (const auto& r: p().rules) has_rules[size_t(r.head.rel_id)] = true;

        // The counts of the strata that may count, from the state before.
        for (size_t si = 0; si < a.strata.size(); si++) {
            const auto& s = a.strata[si];
            if (s.recursive || s.rules.empty() || counts_made[si]) continue;
            LOGOS_TRY_VOID(make_counts(s));
            counts_made[si] = true;
        }

        std::vector<size_t> start(rels.size());
        for (size_t r = 0; r < rels.size(); r++) {
            rels[r]->stepping = true;
            start[r] = rels[r]->size();
        }

        // The inputs: a relation of facts only is its facts.
        std::vector<std::vector<std::pair<uint32_t, int>>> edb_flips(rels.size());
        for (const auto& ch: changes) {
            const int id = p().find_rel(ch.rel);
            Relation& rel = *rels[size_t(id)];
            for (const auto& v: ch.tuple) {
                if (v.type == TypeId::text) dl.ordinal(v.s);
            }
            LOGOS_TRY(uint32_t row, rel.row_of(ch.tuple));
            const bool on = ch.weight > 0;
            if (bool(rel.flags(row) & Relation::EDB) == on) continue;
            rel.set_edb(row, on);
            if (has_rules[size_t(id)]) edb_flips[size_t(id)].emplace_back(row, on ? 1 : -1);
            else rel.set_new(row, on);
        }

        for (size_t si = 0; si < a.strata.size(); si++) {
            const Stratum& s = a.strata[si];
            if (s.rules.empty()) continue;
            const Reads rd = stratum_reads(s);
            auto any_changed = [&](const std::set<int>& xs) {
                return std::any_of(xs.begin(), xs.end(), [&](int r) { return rels[size_t(r)]->changed(); });
            };
            bool own_flips = false, own_deletes = false;
            for (int r: s.rels) {
                for (auto [row, w]: edb_flips[size_t(r)]) {
                    own_flips = true;
                    own_deletes = own_deletes || w < 0;
                }
            }
            const bool pos = any_changed(rd.pos), neg = any_changed(rd.neg), agg = any_changed(rd.agg);
            if (!pos && !neg && !agg && !own_flips) continue;

            if (!s.recursive && !agg) {
                LOGOS_TRY_VOID(counting(s, edb_flips));
                continue;
            }
            bool inserts_only = !neg && !agg && !own_deletes;
            for (int r: rd.pos) inserts_only = inserts_only && rels[size_t(r)]->only_insertions();
            if (s.recursive && inserts_only) {
                for (int r: s.rels) {
                    for (auto [row, w]: edb_flips[size_t(r)]) {
                        if (!(rels[size_t(r)]->flags(row) & Relation::NEW)) rels[size_t(r)]->set_new(row, true);
                    }
                }
                stats.continued++;
                LOGOS_TRY_VOID(continuation(si, start));
                continue;
            }
            stats.recomputed++;
            LOGOS_TRY_VOID(recompute(si));
        }

        // The outputs, then the new state.
        std::vector<DatalogDelta> out;
        for (size_t r = 0; r < rels.size(); r++) {
            const Relation& rel = *rels[r];
            rel.each_change([&](uint32_t row, int w) {
                DatalogDelta d;
                d.rel = p().rels[r].name;
                d.tuple.resize(rel.types().size());
                rel.rows().decode(row, d.tuple);
                d.weight = w;
                out.push_back(std::move(d));
            });
        }
        for (auto& rel: rels) {
            rel->finish_step();
            rel->stepping = false;
            rel->hi = rel->size();
        }
        for (const auto& d: out) {
            auto it = subs.find(p().find_rel(d.rel));
            if (it == subs.end()) continue;
            for (const auto& fn: it->second) fn(d);
        }
        stats.steps++;
        return out;
    }

    Expected<void> check_tuple(int id, std::span<const Value> t) const
    {
        const auto& types = rels[size_t(id)]->types();
        const auto& rel = p().rels[size_t(id)].name;
        if (t.size() != types.size()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}' has {} attributes, not {}", rel, types.size(), t.size());
        }
        for (size_t i = 0; i < t.size(); i++) {
            if (t[i].null || t[i].type != types[i].id) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}': attribute {} is a {}", rel, i + 1,
                                  type_name(types[i]));
            }
        }
        return {};
    }

    // ---- input and output

    Expected<void> insert(int rel, RowRef t)
    {
        for (const auto& v: t) {
            if (v.type == TypeId::text) dl.ordinal(v.s);
        }
        Relation& r = *rels[size_t(rel)];
        if (!r.contains(t) && !choose(rel, t)) return {};
        LOGOS_TRY(bool fresh, r.insert(t));
        (void)fresh;
        LOGOS_TRY(uint32_t row, r.row_of(t));
        r.set_edb(row, true);
        return {};
    }

    // A record's text as Soufflé writes it: `[f, ...]`, nil (V7.2); an ADT's,
    // `$B`, `$B(f, ...)` (V7.3). `quote`: its symbols quoted, `"` and `\`
    // escaped, so that parse_record reads the text back whatever the symbols
    // hold (Q-R28: `$S(x,y)` was not a T). A loop over a stack of the records
    // open: a list of 20000 overflowed the stack, recursing (Q-R28).
    std::string format_field(const std::string& rtype, const Value& v, bool quote = false) const
    {
        struct Open {
            const std::vector<Attr>* fs;
            int64_t ref;
            size_t i;      // the next field
            size_t first;  // the first field written (an ADT's tag is not)
            char close;
        };
        std::vector<Open> open;
        std::string r;
        bool ok = true;
        auto value = [&](const std::string& rt, const Value& x, bool nested) {
            if (rt.empty() || x.null) {
                if (!quote || !nested || x.null || !is_string(x.type)) {
                    r += dl_format(x);
                    return;
                }
                r += '"';
                for (char c: dl_format(x)) {
                    if (c == '"' || c == '\\') r += '\\';
                    r += c;
                }
                r += '"';
                return;
            }
            if (auto a = p().adts.find(rt); a != p().adts.end()) {
                const auto& names = a->second;
                if (p().is_enum(rt)) {
                    if (x.i >= 0 && size_t(x.i) < names.size()) r += "$" + names[size_t(x.i)];
                    else ok = false;
                    return;
                }
                auto tag = dl.field(x.i, 0);
                if (!tag || tag->i < 0 || size_t(tag->i) >= names.size()) {
                    ok = false;
                    return;
                }
                const std::string b = "$" + names[size_t(tag->i)];
                const auto& fs = p().records.at(b);
                r += b;
                if (fs.size() == 1) return;
                r += '(';
                open.push_back({&fs, x.i, 1, 1, ')'});
                return;
            }
            auto it = p().records.find(rt);
            if (it == p().records.end()) {
                r += dl_format(x);
                return;
            }
            if (x.i == 0) {
                r += "nil";
                return;
            }
            r += '[';
            open.push_back({&it->second, x.i, 0, 0, ']'});
        };
        value(rtype, v, false);
        while (ok && !open.empty()) {
            auto& o = open.back();
            if (o.i == o.fs->size()) {
                r += o.close;
                open.pop_back();
                continue;
            }
            auto f = dl.field(o.ref, o.i);
            if (!f) {
                ok = false;
                break;
            }
            if (o.i > o.first) r += ", ";
            const std::string& rt = (*o.fs)[o.i].record;
            o.i++;
            value(rt, *f, true);   // may push: `o` is not used after it
        }
        return ok ? r : dl_format(v);
    }

    // A record or an ADT's value read from its text (the facts'): its
    // reference; the text after it in `s`. A loop over a stack of the records
    // open, as format_field (Q-R28: 20000 nested `[1, ` overflowed the stack).
    std::optional<Value> parse_record(const std::string& rtype, std::string_view& s)
    {
        auto skip = [&] { while (!s.empty() && (s[0] == ' ' || s[0] == '\t')) s.remove_prefix(1); };
        struct Open {
            const std::vector<Attr>* fs;
            size_t i;   // the next field
            char close;
            std::vector<Value> vals;
        };
        std::vector<Open> open;
        // Unescaped symbols: a value views its text until pack() copies it.
        std::deque<std::string> texts;
        auto pack = [&](const std::vector<Value>& vals) { return Value::of_int(TypeId::int8, dl.pack(vals.data(), vals.size())); };
        // A value's head: the whole value (nil, an enumeration's, a branch of no
        // fields), or {} with its fields' record pushed; nullopt: not a value.
        auto head = [&](const std::string& rt) -> std::optional<std::optional<Value>> {
            skip();
            if (auto a = p().adts.find(rt); a != p().adts.end()) {
                if (s.empty() || s[0] != '$') return std::nullopt;
                size_t e = 1;
                while (e < s.size() && (std::isalnum(uint8_t(s[e])) || s[e] == '_' || s[e] == '?')) e++;
                const auto b = s.substr(1, e - 1);
                s.remove_prefix(e);
                auto tag = std::ranges::find(a->second, b);
                if (tag == a->second.end()) return std::nullopt;
                const auto t = Value::of_int(TypeId::int8, int64_t(tag - a->second.begin()));
                if (p().is_enum(rt)) return std::optional<Value>(t);
                const auto& fs = p().records.at("$" + std::string(b));
                if (fs.size() == 1) return std::optional<Value>(pack({t}));
                skip();
                if (s.empty() || s[0] != '(') return std::nullopt;
                s.remove_prefix(1);
                open.push_back({&fs, 1, ')', {t}});
                return std::optional<Value>();
            }
            if (s.starts_with("nil")) {
                s.remove_prefix(3);
                return std::optional<Value>(Value::of_int(TypeId::int8, 0));
            }
            auto it = p().records.find(rt);
            if (it == p().records.end() || s.empty() || s[0] != '[') return std::nullopt;
            s.remove_prefix(1);
            open.push_back({&it->second, 0, ']', {}});
            return std::optional<Value>();
        };
        auto h = head(rtype);
        if (!h) return std::nullopt;
        if (*h) return **h;
        std::optional<Value> got;   // the value of the top record's next field
        while (!open.empty()) {
            if (!got && open.back().i < open.back().fs->size()) {
                skip();
                const Attr& a = (*open.back().fs)[open.back().i];
                if (!a.record.empty()) {
                    auto c = head(a.record);
                    if (!c) return std::nullopt;
                    if (!*c) continue;   // its own fields first
                    got = **c;
                }
                else {
                    const char close = open.back().close;
                    std::string_view tok;
                    if (!s.empty() && s[0] == '"') {
                        auto& unescaped = texts.emplace_back();
                        // Soufflé's: a backslash takes the next character as it is
                        // (Q-R28: `["q\"r", 5]` ended at the escaped quote).
                        size_t e = 1;
                        for (; e < s.size() && s[e] != '"'; e++) {
                            if (s[e] == '\\' && e + 1 < s.size()) e++;
                            unescaped += s[e];
                        }
                        if (e >= s.size()) return std::nullopt;
                        tok = unescaped;
                        s.remove_prefix(e + 1);
                    }
                    else {
                        size_t e = 0;
                        while (e < s.size() && s[e] != ',' && s[e] != close) e++;
                        tok = s.substr(0, e);
                        s.remove_prefix(e);
                        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) tok.remove_suffix(1);
                    }
                    got = dl_parse(type_of(a.kind).id, tok);
                    if (!got) return std::nullopt;
                }
            }
            auto& o = open.back();
            skip();
            if (got) {
                o.vals.push_back(*got);
                got.reset();
                const char want = o.i + 1 < o.fs->size() ? ',' : o.close;
                if (s.empty() || s[0] != want) return std::nullopt;
                s.remove_prefix(1);
                if (++o.i < o.fs->size()) continue;
            }
            else {
                // A record of no fields (or a branch of only its tag): its close.
                if (s.empty() || s[0] != o.close) return std::nullopt;
                s.remove_prefix(1);
            }
            const Value done = pack(o.vals);
            open.pop_back();
            if (open.empty()) return done;
            got = done;
        }
        return std::nullopt;
    }

    std::optional<Value> parse_field(const Attr& a, TypeId t, std::string_view text)
    {
        if (a.record.empty()) return dl_parse(t, text);
        auto v = parse_record(a.record, text);
        while (v && !text.empty() && (text[0] == ' ' || text[0] == '\t')) text.remove_prefix(1);
        if (!text.empty()) return std::nullopt;
        return v;
    }

    std::vector<std::string> lines(int rel, std::string_view delim) const
    {
        const Relation& relation = *rels[size_t(rel)];
        const Rows& rows = relation.rows();
        const size_t k = rows.arity();
        std::vector<uint32_t> order;
        for (uint32_t i = 0; i < rows.size(); i++) {
            if (relation.flags(i) & Relation::NEW) order.push_back(i);
        }
        std::sort(order.begin(), order.end(), [&](uint32_t x, uint32_t y) {
            for (size_t c = 0; c < k; c++) {
                const auto o = rows.order(x, y, c);
                if (o.cmp) return o.cmp < 0;
            }
            return false;
        });
        std::vector<std::string> out;
        Row row(k);
        for (uint32_t i: order) {
            rows.decode(i, row);
            std::string line = k == 0 ? "()" : "";
            for (size_t c = 0; c < k; c++) {
                if (c) line += delim;
                line += format_field(p().rels[size_t(rel)].attrs[c].record, row[c]);
            }
            out.push_back(std::move(line));
        }
        return out;
    }
};

DatalogEngine::DatalogEngine(Analysed program): impl_(std::make_unique<Impl>(std::move(program))) {}
DatalogEngine::~DatalogEngine() = default;
DatalogEngine::DatalogEngine(DatalogEngine&&) noexcept = default;
DatalogEngine& DatalogEngine::operator=(DatalogEngine&&) noexcept = default;

const Program& DatalogEngine::program() const noexcept { return impl_->p(); }
const DatalogStats& DatalogEngine::stats() const noexcept { return impl_->stats; }

Expected<void> DatalogEngine::add_tuple(std::string_view rel, std::span<const Value> t)
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0) {
        return make_error(ErrorCode::NOT_FOUND, "relation '{}' is not declared", rel);
    }
    const auto& types = impl_->rels[size_t(id)]->types();
    if (t.size() != types.size()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}' has {} attributes, not {}", rel, types.size(), t.size());
    }
    for (size_t i = 0; i < t.size(); i++) {
        if (t[i].null || t[i].type != types[i].id) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}': attribute {} is a {}", rel, i + 1,
                              type_name(types[i]));
        }
    }
    return impl_->insert(id, t);
}

std::string DatalogEngine::field_text(std::string_view rel, size_t attr, const Value& v) const
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0 || attr >= impl_->p().rels[size_t(id)].attrs.size()) return dl_format(v);
    return impl_->format_field(impl_->p().rels[size_t(id)].attrs[attr].record, v, true);
}

Expected<std::vector<Value>> DatalogEngine::parse_tuple(std::string_view rel, std::span<const std::string_view> fields)
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0) {
        return make_error(ErrorCode::NOT_FOUND, "relation '{}' is not declared", rel);
    }
    const auto& attrs = impl_->p().rels[size_t(id)].attrs;
    const auto& types = impl_->rels[size_t(id)]->types();
    if (fields.size() != attrs.size()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}' has {} attributes, not {}", rel, attrs.size(), fields.size());
    }
    std::vector<Value> t;
    for (size_t c = 0; c < fields.size(); c++) {
        auto v = impl_->parse_field(attrs[c], types[c].id, fields[c]);
        if (!v) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}': '{}' is not a {}", rel, fields[c],
                              attrs[c].record.empty() ? std::string(to_string(attrs[c].kind)) : attrs[c].record);
        }
        t.push_back(*v);
    }
    return t;
}

Expected<void> DatalogEngine::load_inputs(const std::string& dir)
{
    const auto& p = impl_->p();
    for (size_t r = 0; r < p.rels.size(); r++) {
        const auto& rel = p.rels[r];
        if (!rel.input) {
            continue;
        }
        auto param = [&](const char* k, std::string def) {
            auto it = rel.input_params.find(k);
            return it == rel.input_params.end() ? def : it->second;
        };
        if (param("IO", "file") != "file") {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: .input IO={} is not supported", rel.name, param("IO", ""));
        }
        std::filesystem::path path = param("filename", rel.name + ".facts");
        if (path.is_relative()) {
            path = std::filesystem::path(dir) / path;
        }
        const std::string delim = param("delimiter", "\t");
        // M-R13: an empty one was found at 0 for ever (a loop until memory
        // ran out).
        if (delim.empty()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: an empty .input delimiter", rel.name);
        }
        std::ifstream in(path);
        if (!in) {
            return make_error(ErrorCode::NOT_FOUND, "{}: cannot open the facts file {}", rel.name, path.string());
        }
        const auto& types = impl_->rels[r]->types();
        std::string line;
        size_t ln = 0;
        Row t(rel.attrs.size());
        while (std::getline(in, line)) {
            ln++;
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty() && !rel.attrs.empty()) {
                continue;
            }
            std::vector<std::string_view> fields;
            std::string_view rest = line;
            while (true) {
                const size_t pos = rest.find(delim);
                fields.push_back(rest.substr(0, pos));
                if (pos == std::string_view::npos) {
                    break;
                }
                rest.remove_prefix(pos + delim.size());
            }
            if (rel.attrs.empty()) {
                fields.clear();
            }
            if (fields.size() != rel.attrs.size()) {
                return make_error(ErrorCode::PARSE_ERROR, "{}:{}: {} fields, relation '{}' has {} attributes",
                                  path.string(), ln, fields.size(), rel.name, rel.attrs.size());
            }
            for (size_t c = 0; c < fields.size(); c++) {
                auto v = impl_->parse_field(rel.attrs[c], types[c].id, fields[c]);
                if (!v) {
                    return make_error(ErrorCode::PARSE_ERROR, "{}:{}: '{}' is not a {}", path.string(), ln, fields[c],
                                      to_string(rel.attrs[c].kind));
                }
                t[c] = *v;
            }
            // The strings are views into `line`: the relation copies them.
            LOGOS_TRY_VOID(impl_->insert(int(r), t));
        }
    }
    return {};
}

Expected<void> DatalogEngine::run()
{
    return impl_->run();
}

size_t DatalogEngine::size(std::string_view rel) const
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0) {
        panic("relation '{}' is not declared", rel);
    }
    return impl_->rels[size_t(id)]->live();
}

std::vector<std::string> DatalogEngine::lines(std::string_view rel, std::string_view delimiter) const
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0) {
        panic("relation '{}' is not declared", rel);
    }
    return impl_->lines(id, delimiter);
}

Expected<void> DatalogEngine::write_outputs(const std::string& dir, std::ostream& out)
{
    const auto& p = impl_->p();
    for (size_t r = 0; r < p.rels.size(); r++) {
        const auto& rel = p.rels[r];
        if (rel.printsize) {
            out << rel.name << "\t" << impl_->rels[r]->live() << "\n";   // as size() (M-R13: dead rows counted)
        }
        if (!rel.output) {
            continue;
        }
        auto param = [&](const char* k, std::string def) {
            auto it = rel.output_params.find(k);
            return it == rel.output_params.end() ? def : it->second;
        };
        const std::string delim = param("delimiter", "\t");
        if (param("IO", "file") == "stdout") {
            out << "---------------\n" << rel.name << "\n===============\n";
            for (const auto& l: impl_->lines(int(r), delim)) {
                out << l << "\n";
            }
            out << "===============\n";
            continue;
        }
        std::filesystem::path path = param("filename", rel.name + ".csv");
        if (path.is_relative()) {
            path = std::filesystem::path(dir) / path;
        }
        std::ofstream f(path);
        if (!f) {
            return make_error(ErrorCode::IO, "{}: cannot write {}", rel.name, path.string());
        }
        for (const auto& l: impl_->lines(int(r), delim)) {
            f << l << "\n";
        }
        // A full disk is an error, not a short file (M-R13).
        f.close();
        if (!f) {
            return make_error(ErrorCode::IO, "{}: cannot write {}", rel.name, path.string());
        }
    }
    return {};
}

Expected<std::vector<DatalogDelta>> DatalogEngine::step(std::span<const DatalogChange> changes)
{
    return impl_->step(changes);
}

void DatalogEngine::subscribe(std::string_view rel, std::function<void(const DatalogDelta&)> fn)
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0) {
        panic("relation '{}' is not declared", rel);
    }
    impl_->subs[id].push_back(std::move(fn));
}

std::vector<std::vector<Value>> DatalogEngine::tuples(std::string_view rel) const
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0) {
        panic("relation '{}' is not declared", rel);
    }
    const Relation& r = *impl_->rels[size_t(id)];
    std::vector<std::vector<Value>> out;
    for (size_t i = 0; i < r.size(); i++) {
        if (!(r.flags(i) & Relation::NEW)) continue;
        out.emplace_back(r.types().size());
        r.rows().decode(i, out.back());
    }
    return out;
}

}
