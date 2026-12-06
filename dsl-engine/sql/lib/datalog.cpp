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


#include <memoria/sql/datalog.hpp>
#include <memoria/sql/datalog_state.hpp>

#include "datalog_parser.hpp"
#include "tom_read.hpp"

#include <algorithm>
#include <format>
#include <functional>
#include <set>

namespace memoria::sql {

using namespace memoria::ee;

std::string unquote(std::string_view s)
{
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = s.substr(1, s.size() - 2);
    }
    std::string r;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char c = s[++i];
            switch (c) {
                case 'n': r += '\n'; break;
                case 't': r += '\t'; break;
                case 'r': r += '\r'; break;
                default:  r += c; break;
            }
        }
        else {
            r += s[i];
        }
    }
    return r;
}

ExprPtr clone(const ExprPtr& e)
{
    if (!e) {
        return e;
    }
    auto c = std::make_shared<Expr>(*e);
    for (auto& a: c->args) {
        a = clone(a);
    }
    for (auto& l: c->body) {
        l = clone(l);
    }
    return c;
}

Atom clone(const Atom& a)
{
    Atom c = a;
    for (auto& e: c.args) {
        e = clone(e);
    }
    return c;
}

Literal clone(const Literal& l)
{
    Literal c = l;
    c.atom = clone(l.atom);
    c.cond = clone(l.cond);
    return c;
}

Dnf dnf_and(const Dnf& a, const Dnf& b)
{
    Dnf r;
    for (const auto& x: a) {
        for (const auto& y: b) {
            std::vector<Literal> conj;
            for (const auto& l: x) {
                conj.push_back(clone(l));
            }
            for (const auto& l: y) {
                conj.push_back(clone(l));
            }
            r.push_back(std::move(conj));
        }
    }
    return r;
}

DatalogState::DatalogState(std::string_view source, std::string file): source_(source)
{
    program.file = std::move(file);
    line_starts_.push_back(0);
    for (size_t i = 0; i < source.size(); i++) {
        if (source[i] == '\n') {
            line_starts_.push_back(i + 1);
        }
    }
}

Loc DatalogState::loc(size_t off) const noexcept
{
    if (off > source_.size()) {
        return {};
    }
    auto it = std::upper_bound(line_starts_.begin(), line_starts_.end(), off);
    const size_t line = size_t(it - line_starts_.begin());
    return Loc{uint32_t(line), uint32_t(off - line_starts_[line - 1] + 1)};
}

std::string DatalogState::error_at(Loc l, const std::string& what) const
{
    return std::format("{}:{}:{}: {}", program.file, l.line, l.column, what);
}

bool DatalogState::add_decl(std::string_view name, Loc at, std::vector<Attr> attrs, const std::vector<Qualifier>& qualifiers)
{
    RelDecl d;
    d.name = std::string(name);
    d.attrs = std::move(attrs);
    d.loc = at;
    static const std::set<std::string_view> ignored{"btree", "brie", "btree_delete", "magic", "no_magic",
                                                    "inline", "no_inline", "overridable"};
    for (auto [q, q_loc]: qualifiers) {
        if (q == "input") {
            d.input = true;
        }
        else if (q == "output") {
            d.output = true;
        }
        else if (q == "printsize") {
            d.printsize = true;
        }
        else if (!ignored.contains(q)) {
            errors_.push_back(error_at(q_loc, std::format("relation qualifier '{}' is not supported", q)));
        }
    }
    if (program.find_rel(d.name) >= 0) {
        errors_.push_back(error_at(d.loc, std::format("relation '{}' is declared twice", name)));
    }
    program.rels.push_back(std::move(d));
    return true;
}

bool DatalogState::add_type(std::string_view name, Loc at, const std::vector<std::string>& parts)
{
    if (types_.contains(name)) {
        errors_.push_back(error_at(at, std::format("type '{}' is declared twice", name)));
    }
    types_[std::string(name)] = {parts, at};
    return true;
}

bool DatalogState::add_io(std::string_view directive, std::vector<IoTarget>& targets)
{
    for (auto& t: targets) {
        ios_.push_back(Io{std::string(directive), std::move(t.name), std::move(t.params), t.loc});
    }
    return true;
}

bool DatalogState::add_clause(std::vector<Atom> heads, Dnf body)
{
    for (const auto& conj: body) {
        for (const auto& h: heads) {
            Rule r;
            r.head = clone(h);
            r.loc = h.loc;
            for (const auto& l: conj) {
                r.body.push_back(clone(l));
            }
            program.rules.push_back(std::move(r));
        }
    }
    return true;
}

ExprPtr DatalogState::functor(std::string_view name, Loc at, std::vector<ExprPtr> args)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::functor;
    e->name = std::string(name);
    e->loc = at;
    if (e->loc.line == 0 && !args.empty() && args[0]) {
        e->loc = args[0]->loc;
    }
    e->args = std::move(args);
    return e;
}

ExprPtr DatalogState::variable(std::string_view name, Loc at)
{
    auto e = std::make_shared<Expr>();
    e->op = name == "_" ? ExprOp::unnamed : ExprOp::var;
    e->name = std::string(name);
    e->loc = at;
    return e;
}

ExprPtr DatalogState::constant(std::string_view text, ConstForm form, Loc at)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::constant;
    e->loc = at;
    switch (form) {
        case ConstForm::string:
            e->text = unquote(text);
            e->literal_string = true;
            break;
        case ConstForm::unsigned_:
            e->text = std::string(text.substr(0, text.size() - 1));
            e->literal_unsigned = true;
            break;
        case ConstForm::float_:
            e->text = std::string(text);
            e->literal_float = true;
            break;
        case ConstForm::integer:
            e->text = std::string(text);
            break;
    }
    return e;
}

ExprPtr DatalogState::negate(Loc minus, ExprPtr e)
{
    if (e->op == ExprOp::constant && !e->literal_string && !e->literal_unsigned && e->text[0] != '-') {
        e->text = "-" + e->text;
        e->loc = minus;
        return e;
    }
    return functor("neg", {}, {std::move(e)});
}

ExprPtr DatalogState::aggregate(std::string_view fn, Loc at, ExprPtr target, std::vector<Literal> body)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::aggregate;
    e->name = std::string(fn);
    e->loc = at;
    if (target) {
        e->args.push_back(std::move(target));
    }
    e->body = std::move(body);
    return e;
}

std::optional<std::string> DatalogState::finish()
{
    // A type's kind: a base, or the common kind of its parts.
    std::function<std::optional<Kind>(const std::string&, Loc, int)> kind_of =
        [&](const std::string& name, Loc at, int depth) -> std::optional<Kind> {
        if (name == "number") return Kind::number;
        if (name == "unsigned") return Kind::unsigned_;
        if (name == "float") return Kind::float_;
        if (name == "symbol") return Kind::symbol;
        auto it = types_.find(name);
        if (it == types_.end()) {
            errors_.push_back(error_at(at, std::format("type '{}' is not declared", name)));
            return std::nullopt;
        }
        if (depth > 64) {
            errors_.push_back(error_at(it->second.second, std::format("type '{}' is defined by itself", name)));
            return std::nullopt;
        }
        std::optional<Kind> k;
        for (const auto& p: it->second.first) {
            auto pk = kind_of(p, it->second.second, depth + 1);
            if (!pk) {
                return std::nullopt;
            }
            if (k && *k != *pk) {
                errors_.push_back(error_at(it->second.second,
                    std::format("union type '{}' mixes {} and {}", name, to_string(*k), to_string(*pk))));
                return std::nullopt;
            }
            k = pk;
        }
        return k;
    };

    // Every declared type resolves, used or not.
    for (const auto& [name, def]: types_) {
        kind_of(name, def.second, 0);
    }
    for (auto& r: program.rels) {
        for (auto& a: r.attrs) {
            if (auto k = kind_of(a.type_name, r.loc, 0)) {
                a.kind = *k;
            }
        }
    }
    for (auto& io: ios_) {
        const int id = program.find_rel(io.name);
        if (id < 0) {
            errors_.push_back(error_at(io.loc, std::format("{} of '{}', which is not declared", io.directive, io.name)));
            continue;
        }
        auto& rel = program.rels[size_t(id)];
        auto& params = io.directive == ".input" ? rel.input_params : rel.output_params;
        for (auto& [k, v]: io.params) {
            params[k] = v;
        }
        if (io.directive == ".input") {
            rel.input = true;
        }
        else if (io.directive == ".output") {
            rel.output = true;
        }
        else {
            rel.printsize = true;
        }
    }
    if (!errors_.empty()) {
        return errors_.front();
    }
    return std::nullopt;
}

namespace {

namespace T = datalog_grammar::datalog_ast;   // the tree's fields and node codes (datalog.peg)

using tom::AnyVal;
using tom::get;

// The reader of the parse's tree (docs/sql-engine-design.md, 6.7): the program's
// items into the builder; a body split into rules (DNF).
class Reader {
public:
    explicit Reader(DatalogState& st): st_(st) {}

    void program(AnyVal root)
    {
        for (AnyVal i: list(root)) item(i);
    }

private:
    Loc at(AnyVal n) const noexcept { return st_.loc(tom::span_start(tom::span(n, T::SRC_SPAN))); }

    // A list node's ITEMS, a repetition's array, or one node.
    static std::vector<AnyVal> list(AnyVal v)
    {
        const int32_t c = tom::code(v);
        if (c == T::LIST || c == T::PROGRAM || c == T::CONJ || c == T::DISJ || c == T::IO_PARAMS) {
            return tom::elements(get(v, T::ITEMS));
        }
        if (c >= 0) return {v};
        return tom::elements(v);
    }

    static std::string_view name(AnyVal n)
    {
        return tom::text(tom::code(n) == T::NAME_REF ? get(n, T::VALUE) : n);
    }

    void item(AnyVal n)
    {
        switch (tom::code(n)) {
        case T::DECL: {
            std::vector<Attr> attrs;
            for (AnyVal a: list(get(n, T::ARGS))) {
                Attr x;
                x.name = std::string(tom::text(get(a, T::NAME)));
                x.type_name = std::string(tom::text(get(a, T::TYPE)));
                attrs.push_back(std::move(x));
            }
            std::vector<DatalogState::Qualifier> quals;
            for (AnyVal q: list(get(n, T::QUALS))) quals.push_back({tom::text(get(q, T::VALUE)), at(q)});
            for (AnyVal r: list(get(n, T::NAME))) st_.add_decl(name(r), at(r), attrs, quals);
            break;
        }
        case T::TYPE_DEF: {
            std::vector<std::string> parts;
            for (AnyVal p: list(get(n, T::ITEMS))) parts.emplace_back(name(p));
            AnyVal nm = get(n, T::NAME);
            st_.add_type(name(nm), at(nm), parts);
            break;
        }
        case T::IO: {
            std::vector<IoTarget> ts;
            for (AnyVal t: list(get(n, T::ITEMS))) {
                IoTarget x{std::string(tom::text(get(t, T::NAME))), at(t), {}};
                for (AnyVal p: list(get(get(t, T::PARAMS), T::ITEMS))) {
                    const auto v = tom::text(get(p, T::VALUE));
                    x.params.emplace_back(std::string(tom::text(get(p, T::NAME))),
                                          v.starts_with('"') ? unquote(v) : std::string(v));
                }
                ts.push_back(std::move(x));
            }
            st_.add_io(tom::text(get(n, T::OP)), ts);
            break;
        }
        case T::CLAUSE: {
            std::vector<Atom> heads;
            for (AnyVal h: list(get(n, T::HEADS))) heads.push_back(atom(h));
            AnyVal body = get(n, T::BODY);
            st_.add_clause(std::move(heads), body.is_null() ? Dnf{{}} : dnf(body));
            break;
        }
        default: break;   // .pragma
        }
    }

    Dnf dnf(AnyVal n)
    {
        if (tom::code(n) == T::DISJ) {
            Dnf r;
            for (AnyVal c: list(n)) {
                for (auto& conj: dnf(c)) r.push_back(std::move(conj));
            }
            return r;
        }
        if (tom::code(n) == T::CONJ) {
            Dnf r{{}};
            for (AnyVal t: list(n)) r = dnf_and(r, dnf(t));
            return r;
        }
        return Dnf{{literal(n)}};
    }

    Literal literal(AnyVal n)
    {
        switch (tom::code(n)) {
        case T::ATOM: return positive(atom(n));
        case T::NEG_LIT: {
            AnyVal v = get(n, T::VALUE);
            if (tom::code(v) == T::ATOM) return negation(atom(v));
            return constraint(st_.functor("not", {}, {condition(v)}));
        }
        default: return constraint(condition(n));
        }
    }

    ExprPtr condition(AnyVal n)
    {
        switch (tom::code(n)) {
        case T::CMP: {
            AnyVal rhs = get(n, T::RHS);
            return st_.functor(tom::text(get(rhs, T::OP)), at(rhs), {expr(get(n, T::LHS)), expr(get(rhs, T::RHS))});
        }
        case T::PRED: return st_.functor(tom::text(get(n, T::NAME)), at(n), {expr(get(n, T::LHS)), expr(get(n, T::RHS))});
        default: return st_.functor(tom::text(get(n, T::VALUE)), at(n), {});   // true, false
        }
    }

    Atom atom(AnyVal n)
    {
        Atom a;
        a.rel = std::string(tom::text(get(n, T::NAME)));
        a.loc = at(n);
        a.args = exprs(get(n, T::ARGS));
        return a;
    }

    std::vector<ExprPtr> exprs(AnyVal l)
    {
        std::vector<ExprPtr> r;
        for (AnyVal x: list(l)) r.push_back(expr(x));
        return r;
    }

    ExprPtr expr(AnyVal n)
    {
        switch (tom::code(n)) {
        case T::BINOP:
            return st_.functor(tom::text(get(n, T::OP)), at(n), {expr(get(n, T::LHS)), expr(get(n, T::RHS))});
        case T::NEG_EXPR: return st_.negate(at(n), expr(get(n, T::VALUE)));
        case T::UNOP: return st_.functor(tom::text(get(n, T::OP)), at(n), {expr(get(n, T::VALUE))});
        case T::FUNCTOR: return st_.functor(tom::text(get(n, T::NAME)), at(n), exprs(get(n, T::ARGS)));
        case T::VAR: return st_.variable(tom::text(get(n, T::NAME)), at(n));
        case T::INT_CONST: return st_.constant(tom::text(get(n, T::VALUE)), ConstForm::integer, at(n));
        case T::UINT_CONST: return st_.constant(tom::text(get(n, T::VALUE)), ConstForm::unsigned_, at(n));
        case T::FLOAT_CONST: return st_.constant(tom::text(get(n, T::VALUE)), ConstForm::float_, at(n));
        case T::STR_CONST: return st_.constant(tom::text(get(n, T::VALUE)), ConstForm::string, at(n));
        case T::AGGREGATE: {
            AnyVal body = get(n, T::BODY);
            std::vector<Literal> lits;
            for (AnyVal l: list(body)) lits.push_back(literal(l));
            AnyVal target = get(n, T::VALUE);
            return st_.aggregate(tom::text(get(n, T::NAME)), at(n), target.is_null() ? ExprPtr{} : expr(target),
                                 std::move(lits));
        }
        default: return st_.variable("_", at(n));   // not an expression: the grammar's bug
        }
    }

    DatalogState& st_;
};

}

Expected<Program> parse_datalog(std::string_view source, std::string file)
{
    DatalogState st(source, std::move(file));
    datalog_grammar::DatalogParser p(source);
    auto doc = p.parse_program();
    if (!doc || doc.root().is_null() || !p.at_eof()) {
        const auto text = p.furthest_text();
        return make_error(ErrorCode::PARSE_ERROR, "{}:{}:{}: syntax error {}", st.program.file, p.furthest_line(),
                          p.furthest_column(), text.empty() ? std::string("at the end") : std::format("near '{}'", text));
    }
    Reader(st).program(doc.root());
    if (auto err = st.finish()) {
        return make_error(ErrorCode::PARSE_ERROR, "{}", *err);
    }
    return std::move(st.program);
}

}
