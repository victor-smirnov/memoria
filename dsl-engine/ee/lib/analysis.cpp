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

#include <memoria/ee/analysis.hpp>

#include <algorithm>
#include <format>
#include <functional>
#include <map>
#include <set>

namespace memoria::ee {

namespace {

enum class FClass { arith, bits, logic, cmp_eq, cmp_ord, cat, strlen, substr, ord, to_number, to_string,
                    to_unsigned, to_float, match, boolean, negate, autoinc, pack, rec_field };

struct FunctorInfo {
    FClass cls;
    int min_args;
    int max_args;   // -1: any
};

const std::map<std::string, FunctorInfo, std::less<>>& functors()
{
    static const std::map<std::string, FunctorInfo, std::less<>> f{
        {"+", {FClass::arith, 2, 2}}, {"-", {FClass::arith, 2, 2}}, {"*", {FClass::arith, 2, 2}},
        {"/", {FClass::arith, 2, 2}}, {"%", {FClass::arith, 2, 2}}, {"^", {FClass::arith, 2, 2}},
        {"neg", {FClass::arith, 1, 1}}, {"min", {FClass::arith, 1, -1}}, {"max", {FClass::arith, 1, -1}},
        {"band", {FClass::bits, 2, 2}}, {"bor", {FClass::bits, 2, 2}}, {"bxor", {FClass::bits, 2, 2}},
        {"bshl", {FClass::bits, 2, 2}}, {"bshr", {FClass::bits, 2, 2}}, {"bshru", {FClass::bits, 2, 2}},
        {"bnot", {FClass::bits, 1, 1}},
        {"land", {FClass::logic, 2, 2}}, {"lor", {FClass::logic, 2, 2}}, {"lxor", {FClass::logic, 2, 2}},
        {"lnot", {FClass::logic, 1, 1}},
        {"=", {FClass::cmp_eq, 2, 2}}, {"!=", {FClass::cmp_eq, 2, 2}},
        {"<", {FClass::cmp_ord, 2, 2}}, {"<=", {FClass::cmp_ord, 2, 2}},
        {">", {FClass::cmp_ord, 2, 2}}, {">=", {FClass::cmp_ord, 2, 2}},
        {"cat", {FClass::cat, 1, -1}}, {"strlen", {FClass::strlen, 1, 1}}, {"substr", {FClass::substr, 3, 3}},
        {"ord", {FClass::ord, 1, 1}}, {"to_number", {FClass::to_number, 1, 1}},
        {"to_string", {FClass::to_string, 1, 1}}, {"to_unsigned", {FClass::to_unsigned, 1, 1}},
        {"to_float", {FClass::to_float, 1, 1}},
        {"match", {FClass::match, 2, 2}}, {"contains", {FClass::match, 2, 2}},
        {"true", {FClass::boolean, 0, 0}}, {"false", {FClass::boolean, 0, 0}},
        {"not", {FClass::negate, 1, 1}},
        // range(from, to[, step]): the values, one tuple each; only as `X = range(...)`.
        {"range", {FClass::arith, 2, 3}},
        {"autoinc", {FClass::autoinc, 0, 0}},
        // The records' (docs/sql-engine-design.md, 5.2.1, V7.2): the reader's lowering makes them.
        {"@pack", {FClass::pack, 0, -1}},
        {"@rf", {FClass::rec_field, 2, 2}},
    };
    return f;
}

bool numeric(Kind k) noexcept { return k == Kind::number || k == Kind::unsigned_ || k == Kind::float_; }

// Every expression of a literal list, and the atoms, in order; into aggregates too.
void for_each_expr(const ExprPtr& e, const std::function<void(const ExprPtr&)>& f);
void for_each_expr(const std::vector<Literal>& body, const std::function<void(const ExprPtr&)>& f)
{
    for (const auto& l: body) {
        if (l.kind == LitKind::constraint) {
            for_each_expr(l.cond, f);
        }
        else {
            for (const auto& a: l.atom.args) {
                for_each_expr(a, f);
            }
        }
    }
}
void for_each_expr(const ExprPtr& e, const std::function<void(const ExprPtr&)>& f)
{
    if (!e) {
        return;
    }
    f(e);
    for (const auto& a: e->args) {
        for_each_expr(a, f);
    }
    for_each_expr(e->body, f);
}

void for_each_atom(std::vector<Literal>& body, const std::function<void(Atom&, LitKind)>& f);
void for_each_atom_in(const ExprPtr& e, const std::function<void(Atom&, LitKind)>& f)
{
    if (!e) {
        return;
    }
    for (const auto& a: e->args) {
        for_each_atom_in(a, f);
    }
    if (e->op == ExprOp::aggregate) {
        for_each_atom(e->body, f);
    }
}
void for_each_atom(std::vector<Literal>& body, const std::function<void(Atom&, LitKind)>& f)
{
    for (auto& l: body) {
        if (l.kind == LitKind::constraint) {
            for_each_atom_in(l.cond, f);
        }
        else {
            f(l.atom, l.kind);
            for (const auto& a: l.atom.args) {
                for_each_atom_in(a, f);
            }
        }
    }
}

class RuleChecker {
public:
    RuleChecker(Program& p, Rule& r): p_(p), r_(r) {}

    std::optional<std::string> run()
    {
        number_vars();
        if (auto e = resolve_atoms()) {
            return e;
        }
        if (auto e = type_rule()) {
            return e;
        }
        if (auto e = check_grounded()) {
            return e;
        }
        return std::nullopt;
    }

private:
    std::string err(Loc l, const std::string& what) const
    {
        return std::format("{}:{}:{}: {}", p_.file, l.line, l.column, what);
    }

    void number_vars()
    {
        std::map<std::string, int> ids;
        auto visit = [&](const ExprPtr& e) {
            if (e->op == ExprOp::var) {
                auto [it, fresh] = ids.emplace(e->name, int(ids.size()));
                if (fresh) {
                    r_.var_names.push_back(e->name);
                }
                e->var = it->second;
            }
        };
        for (const auto& a: r_.head.args) {
            for_each_expr(a, visit);
        }
        for_each_expr(r_.body, visit);
        r_.vars = int(ids.size());
    }

    std::optional<std::string> resolve_atoms()
    {
        std::optional<std::string> error;
        auto resolve = [&](Atom& a, LitKind) {
            if (error) {
                return;
            }
            a.rel_id = p_.find_rel(a.rel);
            if (a.rel_id < 0) {
                error = err(a.loc, std::format("relation '{}' is not declared", a.rel));
                return;
            }
            const auto& d = p_.rels[size_t(a.rel_id)];
            if (a.args.size() != d.attrs.size()) {
                error = err(a.loc, std::format("relation '{}' has {} attributes, not {}", a.rel, d.attrs.size(),
                                               a.args.size()));
            }
        };
        resolve(r_.head, LitKind::atom);
        // An aggregate is bound in the body (`c = count : {...}`): one in the
        // head's arguments was not resolved, typed nor in the dependency graph
        // (M-R13: the type check read relation -1, a segfault).
        if (!error) {
            for (const auto& a: r_.head.args) {
                bool aggregate = false;
                for_each_expr(a, [&](const ExprPtr& x) { aggregate = aggregate || x->op == ExprOp::aggregate; });
                if (aggregate) {
                    error = err(a->loc.line ? a->loc : r_.loc,
                                "an aggregate in the head; bind it in the body: x = count : { ... }");
                    break;
                }
            }
        }
        for_each_atom(r_.body, resolve);
        return error;
    }

    // ---- types

    std::optional<std::string> unify(int var, Kind k, Loc at)
    {
        auto& vk = kinds_[size_t(var)];
        if (vk && *vk != k) {
            return err(at, std::format("variable {} is a {} here and a {} elsewhere", r_.var_names[size_t(var)],
                                       to_string(k), to_string(*vk)));
        }
        if (!vk) {
            vk = k;
            changed_ = true;
        }
        return std::nullopt;
    }

    // The expression's kind, given what is expected of it; nullopt while unknown.
    // In the strict pass, what stays unknown is an error.
    std::optional<Kind> type(const ExprPtr& e, std::optional<Kind> expected)
    {
        if (error_) {
            return std::nullopt;
        }
        switch (e->op) {
            case ExprOp::unnamed:
                if (expected) {
                    e->kind = *expected;
                }
                return expected;
            case ExprOp::var: {
                auto& vk = kinds_[size_t(e->var)];
                if (!vk && expected) {
                    vk = expected;
                    changed_ = true;
                }
                if (vk && expected && *vk != *expected) {
                    error_ = err(e->loc, std::format("variable {} is a {}, not a {}", e->name, to_string(*vk),
                                                     to_string(*expected)));
                    return std::nullopt;
                }
                if (vk) {
                    e->kind = *vk;
                }
                else if (strict_) {
                    error_ = err(e->loc, std::format("the type of variable {} is not known", e->name));
                }
                return vk;
            }
            case ExprOp::constant: {
                Kind k = e->literal_string ? Kind::symbol
                       : e->literal_float ? Kind::float_
                       : e->literal_unsigned ? Kind::unsigned_
                       : Kind::number;
                if (k == Kind::number && expected && (*expected == Kind::unsigned_ || *expected == Kind::float_)) {
                    k = *expected;
                }
                if (k == Kind::unsigned_ && expected && *expected == Kind::float_) {
                    k = *expected;
                }
                if (expected && *expected != k && *expected != Kind::boolean) {
                    error_ = err(e->loc, std::format("{} is a {}, not a {}", e->literal_string ? "\"" + e->text + "\"" : e->text,
                                                     to_string(k), to_string(*expected)));
                    return std::nullopt;
                }
                e->kind = k;
                return k;
            }
            case ExprOp::aggregate:
                return type_aggregate(e, expected);
            case ExprOp::functor:
                return type_functor(e, expected);
        }
        return std::nullopt;
    }

    std::optional<Kind> type_aggregate(const ExprPtr& e, std::optional<Kind> expected)
    {
        type_body(e->body);
        std::optional<Kind> k;
        if (e->name == "count") {
            if (!e->args.empty()) {
                error_ = err(e->loc, "count takes no target");
                return std::nullopt;
            }
            k = Kind::number;
        }
        else {
            if (e->args.empty()) {
                error_ = err(e->loc, std::format("{} needs a target: {} X : ...", e->name, e->name));
                return std::nullopt;
            }
            const auto target_expected = e->name == "mean" ? std::optional<Kind>{} : expected;
            auto tk = type(e->args[0], target_expected);
            if (tk && e->name != "min" && e->name != "max" && !numeric(*tk)) {
                error_ = err(e->loc, std::format("{} of a {}", e->name, to_string(*tk)));
                return std::nullopt;
            }
            k = e->name == "mean" ? std::optional<Kind>(Kind::float_) : tk;
        }
        if (k) {
            e->kind = *k;
        }
        return k;
    }

    std::optional<Kind> type_functor(const ExprPtr& e, std::optional<Kind> expected)
    {
        auto it = functors().find(e->name);
        if (it == functors().end()) {
            error_ = err(e->loc, std::format("functor '{}' is not known", e->name));
            return std::nullopt;
        }
        const auto& fi = it->second;
        const int n = int(e->args.size());
        if (n < fi.min_args || (fi.max_args >= 0 && n > fi.max_args)) {
            error_ = err(e->loc, std::format("functor '{}' takes {} arguments, not {}", e->name,
                                             fi.max_args < 0 ? std::format("{} or more", fi.min_args)
                                                             : std::to_string(fi.min_args), n));
            return std::nullopt;
        }
        auto all = [&](std::optional<Kind> k) {
            for (auto& a: e->args) {
                type(a, k);
            }
        };
        // The common kind of the operands: a variable's or an expression's, else a
        // constant's other than number, else the expected one, else a number.
        auto common = [&](std::optional<Kind> hint) -> std::optional<Kind> {
            std::optional<Kind> var_k, const_k;
            const bool was = strict_;
            strict_ = false;
            for (auto& a: e->args) {
                auto ak = type(a, std::nullopt);
                if (!ak) {
                    continue;
                }
                if (a->op == ExprOp::constant) {
                    if (!const_k || *const_k == Kind::number) {
                        const_k = ak;
                    }
                }
                else if (!var_k) {
                    var_k = ak;
                }
            }
            strict_ = was;
            if (var_k) return var_k;
            if (const_k && *const_k != Kind::number) return const_k;
            if (hint) return hint;
            // Only number constants: a number, once nothing else can say otherwise.
            if (strict_) return Kind::number;
            return std::nullopt;
        };
        auto result = [&](Kind k) -> std::optional<Kind> {
            if (expected && *expected != k) {
                error_ = err(e->loc, std::format("'{}' gives a {}, not a {}", e->name, to_string(k), to_string(*expected)));
                return std::nullopt;
            }
            e->kind = k;
            return k;
        };
        switch (fi.cls) {
            case FClass::arith:
            case FClass::bits:
            case FClass::logic: {
                auto k = common(expected && numeric(*expected) ? expected : std::nullopt);
                if (!k) {
                    return std::nullopt;
                }
                if (*k == Kind::symbol && e->name == "+") {
                    all(k);   // Soufflé's deprecated concatenation
                    return result(Kind::symbol);
                }
                if (!numeric(*k) || (fi.cls != FClass::arith && *k == Kind::float_)) {
                    error_ = err(e->loc, std::format("'{}' of a {}", e->name, to_string(*k)));
                    return std::nullopt;
                }
                all(k);
                return result(*k);
            }
            case FClass::cmp_eq:
            case FClass::cmp_ord: {
                auto k = common(std::nullopt);
                if (k) {
                    all(k);
                }
                else if (strict_) {
                    all(std::nullopt);
                }
                return result(Kind::boolean);
            }
            case FClass::cat:
                all(Kind::symbol);
                return result(Kind::symbol);
            case FClass::strlen:
            case FClass::ord:
                all(Kind::symbol);
                return result(Kind::number);
            case FClass::substr:
                type(e->args[0], Kind::symbol);
                type(e->args[1], Kind::number);
                type(e->args[2], Kind::number);
                return result(Kind::symbol);
            case FClass::to_number:
            case FClass::to_unsigned:
            case FClass::to_float:
            case FClass::to_string: {
                type(e->args[0], std::nullopt);
                const Kind k = fi.cls == FClass::to_number ? Kind::number
                             : fi.cls == FClass::to_unsigned ? Kind::unsigned_
                             : fi.cls == FClass::to_float ? Kind::float_ : Kind::symbol;
                return result(k);
            }
            case FClass::match:
                all(Kind::symbol);
                return result(Kind::boolean);
            case FClass::boolean:
                return result(Kind::boolean);
            case FClass::autoinc:
                return result(Kind::number);
            case FClass::pack: {
                // text: the record type, when the place tells it; its fields' kinds.
                auto it = p_.records.find(e->text);
                for (size_t i = 0; i < e->args.size(); i++) {
                    type(e->args[i], it != p_.records.end() && i < it->second.size() ? std::optional(it->second[i].kind)
                                                                                     : std::nullopt);
                }
                return result(Kind::number);
            }
            case FClass::rec_field: {
                type(e->args[0], Kind::number);
                type(e->args[1], Kind::number);
                // text: the field's kind, or empty: the place's.
                for (Kind k: {Kind::number, Kind::unsigned_, Kind::float_, Kind::symbol}) {
                    if (e->text == to_string(k)) return result(k);
                }
                if (expected) return result(*expected);
                if (strict_) error_ = err(e->loc, "the type of a record's field is not known");
                return std::nullopt;
            }
            case FClass::negate:
                all(Kind::boolean);
                return result(Kind::boolean);
        }
        return std::nullopt;
    }

    void type_atom(const Atom& a)
    {
        const auto& d = p_.rels[size_t(a.rel_id)];
        for (size_t i = 0; i < a.args.size(); i++) {
            type(a.args[i], d.attrs[i].kind);
        }
    }

    // Atoms first: they fix the variables' kinds; then the constraints.
    void type_body(std::vector<Literal>& body)
    {
        for (auto& l: body) {
            if (l.kind != LitKind::constraint) {
                type_atom(l.atom);
            }
        }
        for (auto& l: body) {
            if (l.kind == LitKind::constraint) {
                type(l.cond, Kind::boolean);
            }
        }
    }

    std::optional<std::string> type_rule()
    {
        kinds_.assign(size_t(r_.vars), std::nullopt);
        // Atoms first (they fix the variables), then until nothing changes, then strict.
        for (int pass = 0; pass < 8; pass++) {
            changed_ = false;
            strict_ = false;
            type_body(r_.body);
            type_atom(r_.head);
            if (error_) {
                return error_;
            }
            if (!changed_) {
                break;
            }
        }
        strict_ = true;
        type_body(r_.body);
        type_atom(r_.head);
        return error_;
    }

    // ---- groundedness

    static void vars_of(const ExprPtr& e, std::set<int>& out)
    {
        for_each_expr(e, [&](const ExprPtr& x) {
            if (x->op == ExprOp::var) {
                out.insert(x->var);
            }
        });
    }

    // The variables an aggregate reads from outside: all of its, but its locals.
    static std::set<int> outer_vars(const ExprPtr& agg)
    {
        std::set<int> all;
        for (const auto& a: agg->args) {
            vars_of(a, all);
        }
        for_each_expr(agg->body, [&](const ExprPtr& x) {
            if (x->op == ExprOp::var) {
                all.insert(x->var);
            }
        });
        for (int l: agg->locals) {
            all.erase(l);
        }
        return all;
    }

    // The variables an expression needs bound: an aggregate's outer ones.
    static std::set<int> needed(const ExprPtr& e)
    {
        std::set<int> r;
        std::function<void(const ExprPtr&)> walk = [&](const ExprPtr& x) {
            if (!x) {
                return;
            }
            if (x->op == ExprOp::var) {
                r.insert(x->var);
            }
            else if (x->op == ExprOp::aggregate) {
                for (int v: outer_vars(x)) {
                    r.insert(v);
                }
            }
            else {
                for (const auto& a: x->args) {
                    walk(a);
                }
            }
        };
        walk(e);
        return r;
    }

    // Locals of every aggregate: its variables used nowhere else in the body
    // (Soufflé's scoping: in `Y = min Z + Y : {...}` the inner Y is the
    // aggregate's own; the head and the literal holding the aggregate do not
    // count). A local of min or max that the head uses is a witness: the
    // aggregate binds it from a tuple that gives the extremum.
    void find_locals()
    {
        std::vector<const Expr*> chain;
        visit_body(r_.body, chain);
    }

    void visit_body(std::vector<Literal>& body, std::vector<const Expr*>& chain)
    {
        for (auto& l: body) {
            if (l.kind == LitKind::constraint) {
                visit(l.cond, &l, chain);
            }
            else {
                for (const auto& a: l.atom.args) {
                    visit(a, &l, chain);
                }
            }
        }
    }

    void visit(const ExprPtr& e, const Literal* containing, std::vector<const Expr*>& chain)
    {
        if (!e) {
            return;
        }
        if (e->op != ExprOp::aggregate) {
            for (const auto& a: e->args) {
                visit(a, containing, chain);
            }
            return;
        }
        chain.push_back(e.get());
        for (const auto& a: e->args) {
            visit(a, containing, chain);
        }
        visit_body(e->body, chain);
        chain.pop_back();

        std::set<int> mine;
        for (const auto& a: e->args) {
            vars_of(a, mine);
        }
        for_each_expr(e->body, [&](const ExprPtr& x) {
            if (x->op == ExprOp::var) {
                mine.insert(x->var);
            }
        });
        std::set<int> head;
        for (const auto& a: r_.head.args) {
            vars_of(a, head);
        }
        e->locals.clear();
        e->witnesses.clear();
        for (int v: mine) {
            if (outside_count(e.get(), containing, v, chain) == 0) {
                e->locals.push_back(v);
                if ((e->name == "min" || e->name == "max") && head.contains(v)) {
                    e->witnesses.push_back(v);
                }
            }
        }
    }

    // Occurrences of v in the body outside the aggregate `agg` and the literal
    // that holds it; into the aggregates that enclose `agg`, not into others.
    int outside_count(const Expr* agg, const Literal* containing, int v, const std::vector<const Expr*>& chain) const
    {
        int n = 0;
        std::function<void(const std::vector<Literal>&)> body;
        std::function<void(const ExprPtr&)> walk = [&](const ExprPtr& x) {
            if (!x || x.get() == agg) {
                return;
            }
            if (x->op == ExprOp::aggregate) {
                if (std::find(chain.begin(), chain.end(), x.get()) == chain.end()) {
                    return;
                }
                for (const auto& a: x->args) {
                    walk(a);
                }
                body(x->body);
                return;
            }
            if (x->op == ExprOp::var && x->var == v) {
                n++;
            }
            for (const auto& a: x->args) {
                walk(a);
            }
        };
        body = [&](const std::vector<Literal>& lits) {
            for (const auto& l: lits) {
                if (&l == containing) {
                    continue;
                }
                if (l.kind == LitKind::constraint) {
                    walk(l.cond);
                }
                else {
                    for (const auto& a: l.atom.args) {
                        walk(a);
                    }
                }
            }
        };
        body(r_.body);
        return n;
    }

    // The variables a scope's body grounds, given those bound from outside.
    static std::set<int> grounds(const std::vector<Literal>& body, std::set<int> g)
    {
        for (const auto& l: body) {
            if (l.kind == LitKind::atom) {
                for (const auto& a: l.atom.args) {
                    if (a->op == ExprOp::var) {
                        g.insert(a->var);
                    }
                }
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& l: body) {
                if (l.kind != LitKind::constraint || l.cond->name != "=") {
                    continue;
                }
                for (int side = 0; side < 2; side++) {
                    const auto& v = l.cond->args[size_t(side)];
                    const auto& other = l.cond->args[size_t(1 - side)];
                    // `_ = min x : {...}`: only the witnesses are bound.
                    if (v->op == ExprOp::unnamed && other->op == ExprOp::aggregate) {
                        auto need = needed(other);
                        if (std::includes(g.begin(), g.end(), need.begin(), need.end())) {
                            for (int w: other->witnesses) {
                                changed = g.insert(w).second || changed;
                            }
                        }
                    }
                    if (v->op == ExprOp::var && !g.contains(v->var)) {
                        auto need = needed(other);
                        if (std::includes(g.begin(), g.end(), need.begin(), need.end())) {
                            g.insert(v->var);
                            if (other->op == ExprOp::aggregate) {
                                g.insert(other->witnesses.begin(), other->witnesses.end());
                            }
                            changed = true;
                        }
                    }
                }
            }
        }
        return g;
    }

    std::optional<std::string> check_scope(const std::vector<Literal>& body, const std::set<int>& outer,
                                           const std::vector<ExprPtr>& results, Loc where)
    {
        const std::set<int> g = grounds(body, outer);
        auto check = [&](const ExprPtr& e, const char* what) -> std::optional<std::string> {
            for (int v: needed(e)) {
                if (!g.contains(v)) {
                    return err(e->loc.line ? e->loc : where,
                               std::format("variable {} {} is not grounded", r_.var_names[size_t(v)], what));
                }
            }
            return std::nullopt;
        };
        for (const auto& e: results) {
            if (auto x = check(e, "in the head")) {
                return x;
            }
            bool unnamed = false;
            for_each_expr(e, [&](const ExprPtr& x) { unnamed = unnamed || x->op == ExprOp::unnamed; });
            if (unnamed && &results == &head_) {
                return err(e->loc.line ? e->loc : where, "an unnamed variable '_' in the head");
            }
        }
        // '_' stands for an atom's argument, or for the value of `_ = aggregate`
        // (its witnesses): in an expression it was taken for 0 or "" (M-R13).
        // (An aggregate's body is its own scope, checked below.)
        auto no_unnamed = [&](const ExprPtr& e) -> std::optional<std::string> {
            bool unnamed = false;
            std::function<void(const ExprPtr&)> walk = [&](const ExprPtr& x) {
                if (!x || unnamed) {
                    return;
                }
                unnamed = x->op == ExprOp::unnamed;
                for (const auto& a: x->args) {
                    walk(a);
                }
            };
            walk(e);
            if (unnamed) {
                return err(e->loc.line ? e->loc : where, "an unnamed variable '_' in an expression");
            }
            return std::nullopt;
        };
        for (const auto& l: body) {
            if (l.kind == LitKind::constraint) {
                if (auto x = check(l.cond, "in a constraint")) {
                    return x;
                }
                const auto& c = l.cond;
                const bool witness_form = c->name == "=" && c->args.size() == 2 &&
                    ((c->args[0]->op == ExprOp::unnamed && c->args[1]->op == ExprOp::aggregate) ||
                     (c->args[1]->op == ExprOp::unnamed && c->args[0]->op == ExprOp::aggregate));
                if (!witness_form) {
                    for (const auto& side: c->args) {
                        if (auto x = no_unnamed(side)) {
                            return x;
                        }
                    }
                }
            }
            else {
                for (const auto& a: l.atom.args) {
                    if (a->op == ExprOp::var || a->op == ExprOp::unnamed) {
                        continue;
                    }
                    if (auto x = no_unnamed(a)) {
                        return x;
                    }
                    if (auto x = check(a, "in an argument")) {
                        return x;
                    }
                }
                if (l.kind == LitKind::negation) {
                    for (const auto& a: l.atom.args) {
                        if (auto x = check(a, "under a negation")) {
                            return x;
                        }
                    }
                }
            }
            // Aggregates inside: their bodies with what is grounded here.
            std::optional<std::string> inner;
            auto visit = [&](const ExprPtr& e) {
                if (inner || e->op != ExprOp::aggregate) {
                    return;
                }
                inner = check_scope(e->body, g, e->args, e->loc);
            };
            if (l.kind == LitKind::constraint) {
                walk_top_aggregates(l.cond, visit);
            }
            else {
                for (const auto& a: l.atom.args) {
                    walk_top_aggregates(a, visit);
                }
            }
            if (inner) {
                return inner;
            }
        }
        return std::nullopt;
    }

    // Aggregates not nested in another aggregate.
    static void walk_top_aggregates(const ExprPtr& e, const std::function<void(const ExprPtr&)>& f)
    {
        if (!e) {
            return;
        }
        if (e->op == ExprOp::aggregate) {
            f(e);
            return;
        }
        for (const auto& a: e->args) {
            walk_top_aggregates(a, f);
        }
    }

    std::optional<std::string> check_grounded()
    {
        find_locals();
        head_ = r_.head.args;
        return check_scope(r_.body, {}, head_, r_.loc);
    }

    Program& p_;
    Rule& r_;
    std::vector<std::optional<Kind>> kinds_;
    std::vector<ExprPtr> head_;
    bool changed_{};
    bool strict_{};
    std::optional<std::string> error_;
};

// ---- strata

struct Edge {
    int to;
    bool negative;   // a negation or an aggregate
    int rule;
};

}

bool is_functor(std::string_view name) noexcept
{
    return functors().contains(name);
}

Expected<Analysed> analyse(Program program)
{
    for (auto& rel: program.rels) {
        for (auto& a: rel.attrs) {
            if (a.kind == Kind::boolean) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: attribute {} has no type", program.file,
                                  rel.loc.line, rel.loc.column, a.name);
            }
        }
    }
    for (auto& rule: program.rules) {
        if (auto e = RuleChecker(program, rule).run()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}", *e);
        }
    }

    // The dependency graph: a rule's head on its body's relations.
    const int n = int(program.rels.size());
    const size_t nz = program.rels.size();
    std::vector<std::vector<Edge>> edges(nz);
    for (int ri = 0; ri < int(program.rules.size()); ri++) {
        auto& rule = program.rules[size_t(ri)];
        const int h = rule.head.rel_id;
        std::function<void(std::vector<Literal>&, bool)> add = [&](std::vector<Literal>& body, bool neg) {
            for (auto& l: body) {
                std::vector<ExprPtr> exprs;
                if (l.kind == LitKind::constraint) {
                    exprs.push_back(l.cond);
                }
                else {
                    edges[size_t(h)].push_back(Edge{l.atom.rel_id, neg || l.kind == LitKind::negation, ri});
                    exprs = l.atom.args;
                }
                for (const auto& e: exprs) {
                    for_each_expr(e, [&](const ExprPtr& x) {
                        if (x->op == ExprOp::aggregate) {
                            add(x->body, true);
                        }
                    });
                }
            }
        };
        add(rule.body, false);
    }

    // Tarjan: components come out sinks first, the order of evaluation.
    std::vector<int> index(nz, -1), low(nz), comp(nz, -1);
    std::vector<bool> on(nz);
    std::vector<int> stack;
    std::vector<std::vector<int>> comps;
    int counter = 0;
    std::function<void(int)> connect = [&](int v) {
        index[size_t(v)] = low[size_t(v)] = counter++;
        stack.push_back(v);
        on[size_t(v)] = true;
        for (const auto& e: edges[size_t(v)]) {
            if (index[size_t(e.to)] < 0) {
                connect(e.to);
                low[size_t(v)] = std::min(low[size_t(v)], low[size_t(e.to)]);
            }
            else if (on[size_t(e.to)]) {
                low[size_t(v)] = std::min(low[size_t(v)], index[size_t(e.to)]);
            }
        }
        if (low[size_t(v)] == index[size_t(v)]) {
            std::vector<int> c;
            int w;
            do {
                w = stack.back();
                stack.pop_back();
                on[size_t(w)] = false;
                comp[size_t(w)] = int(comps.size());
                c.push_back(w);
            } while (w != v);
            std::sort(c.begin(), c.end());
            comps.push_back(std::move(c));
        }
    };
    for (int v = 0; v < n; v++) {
        if (index[size_t(v)] < 0) {
            connect(v);
        }
    }

    Analysed a;
    a.stratum_of = comp;
    for (const auto& c: comps) {
        Stratum s;
        s.rels = c;
        a.strata.push_back(std::move(s));
    }
    for (int v = 0; v < n; v++) {
        for (const auto& e: edges[size_t(v)]) {
            if (comp[size_t(e.to)] != comp[size_t(v)]) {
                continue;
            }
            auto& s = a.strata[size_t(comp[size_t(v)])];
            s.recursive = true;
            if (e.negative) {
                std::string names;
                for (int r: s.rels) {
                    names += (names.empty() ? "" : ", ") + program.rels[size_t(r)].name;
                }
                const auto& rule = program.rules[size_t(e.rule)];
                return make_error(ErrorCode::INVALID_ARGUMENT,
                                  "{}:{}:{}: '{}' depends on '{}' through a negation or an aggregate in a recursion "
                                  "(over {})", program.file, rule.loc.line, rule.loc.column,
                                  program.rels[size_t(v)].name, program.rels[size_t(e.to)].name, names);
            }
        }
    }
    for (int ri = 0; ri < int(program.rules.size()); ri++) {
        a.strata[size_t(comp[size_t(program.rules[size_t(ri)].head.rel_id)])].rules.push_back(ri);
    }
    a.program = std::move(program);
    return a;
}

}
