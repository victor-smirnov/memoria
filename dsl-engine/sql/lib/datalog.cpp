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
#include <map>
#include <memory>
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
    for (const auto& [q, q_loc, keys]: qualifiers) {
        if (q == "choice-domain") {
            for (const auto& k: keys) {
                auto& key = d.choice.emplace_back();
                for (const auto& a: k) {
                    auto it = std::ranges::find(d.attrs, a, &Attr::name);
                    if (it == d.attrs.end()) {
                        errors_.push_back(error_at(q_loc, std::format("choice-domain: relation '{}' has no attribute {}", name, a)));
                        continue;
                    }
                    key.push_back(int(it - d.attrs.begin()));
                }
            }
            if (d.choice.size() == 1 && d.choice[0].size() == d.attrs.size()) {
                errors_.push_back(error_at(q_loc, "choice-domain: a key of every attribute chooses nothing"));
            }
        }
        else if (q == "input") {
            d.input = true;
        }
        else if (q == "output") {
            d.output = true;
        }
        else if (q == "printsize") {
            d.printsize = true;
        }
        else if (q == "eqrel") {
            eqrels_.emplace_back(d.name, q_loc);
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
    if (types_.contains(name) || records_.contains(name) || adts_.contains(name)) {
        errors_.push_back(error_at(at, std::format("type '{}' is declared twice", name)));
    }
    types_[std::string(name)] = {parts, at};
    return true;
}

bool DatalogState::add_adt(std::string_view name, Loc at, std::vector<std::pair<std::string, std::vector<Attr>>> branches)
{
    if (types_.contains(name) || records_.contains(name) || adts_.contains(name)) {
        errors_.push_back(error_at(at, std::format("type '{}' is declared twice", name)));
    }
    adts_[std::string(name)] = {std::move(branches), at};
    return true;
}

bool DatalogState::add_record_type(std::string_view name, Loc at, std::vector<Attr> fields)
{
    if (types_.contains(name) || records_.contains(name) || adts_.contains(name)) {
        errors_.push_back(error_at(at, std::format("type '{}' is declared twice", name)));
    }
    records_[std::string(name)] = {std::move(fields), at};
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

ExprPtr DatalogState::record(Loc at, std::vector<ExprPtr> fields)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::record;
    e->loc = at;
    e->args = std::move(fields);
    return e;
}

ExprPtr DatalogState::constructor(std::string_view branch, Loc at, std::vector<ExprPtr> args)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::record;
    e->name = "$" + std::string(branch);
    e->loc = at;
    e->args = std::move(args);
    return e;
}

ExprPtr DatalogState::nil(Loc at)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::record;
    e->name = "nil";
    e->loc = at;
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
        if (records_.contains(name) || adts_.contains(name)) return Kind::number;   // a record's reference, an ADT's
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
    // A type's record type: itself, or the one it names (`.type A = R`, `<: R`).
    std::function<std::string(const std::string&, int)> record_of = [&](const std::string& name, int depth) -> std::string {
        if (records_.contains(name) || adts_.contains(name)) return name;
        auto it = types_.find(name);
        if (it == types_.end() || it->second.first.size() != 1 || depth > 64) return {};
        return record_of(it->second.first[0], depth + 1);
    };
    for (auto& [name, def]: records_) {
        auto fields = def.first;
        for (auto& f: fields) {
            if (auto k = kind_of(f.type_name, def.second, 0)) f.kind = *k;
            f.record = record_of(f.type_name, 0);
        }
        program.records[name] = std::move(fields);
    }
    // An ADT's branch B: the record type $B, its tag first (V7.3).
    std::map<std::string, std::string> branch_of;
    for (auto& [name, def]: adts_) {
        std::vector<std::string> names;
        for (auto& [b, fs]: def.first) {
            if (!branch_of.emplace(b, name).second) {
                errors_.push_back(error_at(def.second, std::format("branch '{}' is declared twice", b)));
            }
            names.push_back(b);
        }
        std::ranges::sort(names);
        for (auto& [b, fs]: def.first) {
            std::vector<Attr> fields(1);
            fields[0].name = "$tag";
            fields[0].type_name = "number";
            for (auto f: fs) {
                if (auto k = kind_of(f.type_name, def.second, 0)) f.kind = *k;
                f.record = record_of(f.type_name, 0);
                fields.push_back(std::move(f));
            }
            program.records["$" + b] = std::move(fields);
        }
        program.adts[name] = std::move(names);
    }
    for (auto& r: program.rels) {
        for (auto& a: r.attrs) {
            if (auto k = kind_of(a.type_name, r.loc, 0)) {
                a.kind = *k;
            }
            a.record = record_of(a.type_name, 0);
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
    // An equivalence relation (V7.4): its pairs' reflexive, symmetric and
    // transitive closure, by the closure's rules over the relation itself.
    for (const auto& [name, at]: eqrels_) {
        const int id = program.find_rel(name);
        const auto& attrs = program.rels[size_t(id)].attrs;
        if (attrs.size() != 2 || attrs[0].kind != attrs[1].kind || attrs[0].record != attrs[1].record) {
            errors_.push_back(error_at(at, std::format("an eqrel relation has two attributes of one type; '{}' has not", name)));
            continue;
        }
        auto var = [&](const char* v) {
            auto e = std::make_shared<Expr>();
            e->op = ExprOp::var;
            e->name = v;
            e->loc = at;
            return e;
        };
        auto atom = [&](const char* a, const char* b) {
            Atom x;
            x.rel = name;
            x.loc = at;
            x.args = {var(a), var(b)};
            return x;
        };
        auto lit = [&](const char* a, const char* b) {
            Literal l;
            l.kind = LitKind::atom;
            l.atom = atom(a, b);
            return l;
        };
        auto rule = [&](Atom head, std::vector<Literal> body) {
            Rule r;
            r.head = std::move(head);
            r.body = std::move(body);
            r.loc = at;
            program.rules.push_back(std::move(r));
        };
        rule(atom("x", "x"), {lit("x", "y")});
        rule(atom("y", "x"), {lit("x", "y")});
        rule(atom("x", "z"), {lit("x", "y"), lit("y", "z")});
    }
    if (errors_.empty()) lower_records();
    if (!errors_.empty()) {
        return errors_.front();
    }
    return std::nullopt;
}

// ---- records (docs/sql-engine-design.md, 5.2.1, V7.2)
//
// A record is a number, its reference (0 nil). The rules' records become
// functors: `@pack(f, ...)` makes (interns) one, `@rf(r, i)` reads its field i
// (text: the field's kind) and fails on nil. A record in a positive atom is a
// fresh variable whose fields the body then reads; in a head, a negation or an
// expression, a pack. `v = [...]` reads v's fields when v is bound by the rest of
// the body, else packs them.

namespace {

void record_vars(const ExprPtr& e, std::set<std::string>& out)
{
    if (!e) return;
    if (e->op == ExprOp::var) out.insert(e->name);
    if (e->op == ExprOp::aggregate) return;   // its own variables
    for (const auto& a: e->args) record_vars(a, out);
}

bool is_record(const ExprPtr& e) { return e && e->op == ExprOp::record; }

// A record pattern with `_` among its fields (nested ones too): it can only be
// read, never made (Q-R28: `p(x), x = [_, 1]` was "'_' in a record that is made").
bool has_unnamed(const ExprPtr& e)
{
    if (!e) return false;
    if (e->op == ExprOp::unnamed) return true;
    if (!is_record(e)) return false;
    return std::ranges::any_of(e->args, has_unnamed);
}

}

void DatalogState::lower_records()
{
    auto& recs = program.records;
    int fresh = 0;

    auto attr_record = [&](const Atom& a, size_t i) -> std::string {
        const int id = program.find_rel(a.rel);
        if (id < 0 || i >= program.rels[size_t(id)].attrs.size()) return {};
        return program.rels[size_t(id)].attrs[i].record;
    };
    auto make_var = [&](std::string name, Loc at) {
        auto v = std::make_shared<Expr>();
        v->op = ExprOp::var;
        v->name = std::move(name);
        v->loc = at;
        return v;
    };
    auto make_fn = [&](std::string name, Loc at, std::vector<ExprPtr> args, std::string text = {}) {
        auto f = std::make_shared<Expr>();
        f->op = ExprOp::functor;
        f->name = std::move(name);
        f->text = std::move(text);
        f->loc = at;
        f->args = std::move(args);
        return f;
    };
    auto make_num = [&](int64_t n, Loc at) {
        auto c = std::make_shared<Expr>();
        c->op = ExprOp::constant;
        c->text = std::to_string(n);
        c->loc = at;
        return c;
    };
    auto constraint = [&](ExprPtr cond) {
        Literal l;
        l.kind = LitKind::constraint;
        l.cond = std::move(cond);
        return l;
    };
    // The fields of a record type, or null after an error.
    auto fields_of = [&](const std::string& rtype, const ExprPtr& rec) -> const std::vector<Attr>* {
        auto it = recs.find(rtype);
        if (it == recs.end()) {
            errors_.push_back(error_at(rec->loc, "a record where the type is not a record type"));
            return nullptr;
        }
        if (it->second.size() != rec->args.size()) {
            errors_.push_back(error_at(rec->loc, std::format("record type '{}' has {} fields, not {}", rtype,
                                                             it->second.size(), rec->args.size())));
            return nullptr;
        }
        return &it->second;
    };

    std::function<ExprPtr(const ExprPtr&)> lower_expr;
    std::function<void(std::vector<Literal>&)> lower_body;

    // An ADT's constructor `$B(...)` (V7.3) as the record `[tag, ...]` of type $B,
    // or an enumeration's tag; {null, ""} after an error.
    std::map<std::string, std::pair<std::string, int64_t>, std::less<>> branches;   // B: its ADT, its tag
    for (const auto& [adt, names]: program.adts) {
        for (size_t i = 0; i < names.size(); i++) branches[names[i]] = {adt, int64_t(i)};
    }
    auto constructor = [&](const ExprPtr& rec, const std::string& given) -> std::pair<ExprPtr, std::string> {
        auto it = branches.find(std::string_view(rec->name).substr(1));
        if (it == branches.end()) {
            errors_.push_back(error_at(rec->loc, std::format("constructor '{}' is not declared", rec->name)));
            return {nullptr, {}};
        }
        const auto& [adt, tag] = it->second;
        if (!given.empty() && given != adt) {
            errors_.push_back(error_at(rec->loc, std::format("'{}' is a branch of '{}', not of '{}'", rec->name, adt, given)));
            return {nullptr, {}};
        }
        if (program.is_enum(adt)) {
            if (!rec->args.empty()) {
                errors_.push_back(error_at(rec->loc, std::format("branch '{}' has no fields, given {}", rec->name, rec->args.size())));
                return {nullptr, {}};
            }
            return {make_num(tag, rec->loc), {}};
        }
        if (const size_t n = recs.at(rec->name).size() - 1; n != rec->args.size()) {
            errors_.push_back(error_at(rec->loc, std::format("branch '{}' has {} fields, given {}", rec->name, n, rec->args.size())));
            return {nullptr, {}};
        }
        auto r = std::make_shared<Expr>();
        r->op = ExprOp::record;
        r->loc = rec->loc;
        r->args.push_back(make_num(tag, rec->loc));
        r->args.insert(r->args.end(), rec->args.begin(), rec->args.end());
        return {r, rec->name};
    };
    auto is_ctor = [](const ExprPtr& e) { return e->name.starts_with("$"); };

    // A record built from its fields (rtype empty: its type is the analysis's to check).
    std::function<ExprPtr(const ExprPtr&, const std::string&)> pack = [&](const ExprPtr& rec0, const std::string& rtype0) -> ExprPtr {
        if (rec0->name == "nil") return make_num(0, rec0->loc);
        ExprPtr rec = rec0;
        std::string rtype = rtype0;
        if (is_ctor(rec0)) {
            auto [r, rt] = constructor(rec0, rtype0);
            if (!r) return make_num(0, rec0->loc);
            if (!is_record(r)) return r;
            rec = r;
            rtype = rt;
        }
        const std::vector<Attr>* fs = rtype.empty() ? nullptr : fields_of(rtype, rec);
        std::vector<ExprPtr> args;
        for (size_t i = 0; i < rec->args.size(); i++) {
            const auto& f = rec->args[i];
            if (f->op == ExprOp::unnamed) {
                errors_.push_back(error_at(f->loc, "'_' in a record that is made, not read"));
            }
            args.push_back(is_record(f) ? pack(f, fs ? (*fs)[i].record : std::string()) : lower_expr(f));
        }
        return make_fn("@pack", rec->loc, std::move(args), fs ? rtype : std::string());
    };

    lower_expr = [&](const ExprPtr& e) -> ExprPtr {
        if (!e) return e;
        if (is_record(e)) return pack(e, {});
        if (e->op == ExprOp::aggregate) {
            for (auto& a: e->args) a = lower_expr(a);
            lower_body(e->body);
            return e;
        }
        for (auto& a: e->args) a = lower_expr(a);
        return e;
    };

    // The constraints reading a record's fields from v (bound).
    std::function<void(const ExprPtr&, const ExprPtr&, const std::string&, std::vector<Literal>&)> unpack =
        [&](const ExprPtr& v, const ExprPtr& rec0, const std::string& rtype0, std::vector<Literal>& out) {
        if (rec0->name == "nil") {
            out.push_back(constraint(make_fn("=", rec0->loc, {v, make_num(0, rec0->loc)})));
            return;
        }
        ExprPtr rec = rec0;
        std::string rtype = rtype0;
        if (is_ctor(rec0)) {
            auto [r, rt] = constructor(rec0, rtype0);
            if (!r) return;
            if (!is_record(r)) {   // an enumeration's: its tag
                out.push_back(constraint(make_fn("=", rec0->loc, {v, r})));
                return;
            }
            rec = r;
            rtype = rt;
        }
        // rtype empty: a variable's record whose type no atom tells; its
        // fields' kinds are the analysis's to infer.
        const std::vector<Attr>* fs = rtype.empty() ? nullptr : fields_of(rtype, rec);
        if (!fs && !rtype.empty()) return;
        // Not nil (a record of no fields has nothing to fail on).
        out.push_back(constraint(make_fn("!=", rec->loc, {v, make_num(0, rec->loc)})));
        for (size_t i = 0; i < rec->args.size(); i++) {
            const auto& f = rec->args[i];
            auto read = make_fn("@rf", f->loc, {v, make_num(int64_t(i), f->loc)},
                                fs ? std::string(ee::to_string((*fs)[i].kind)) : std::string());
            if (f->op == ExprOp::unnamed) continue;
            if (is_record(f)) {
                if (f->name == "nil") {
                    out.push_back(constraint(make_fn("=", f->loc, {read, make_num(0, f->loc)})));
                    continue;
                }
                auto w = make_var(std::format("$r{}", ++fresh), f->loc);
                out.push_back(constraint(make_fn("=", f->loc, {w, read})));
                unpack(w, f, fs ? (*fs)[i].record : std::string(), out);
            }
            else if (f->op == ExprOp::var) {
                out.push_back(constraint(make_fn("=", f->loc, {f, read})));
            }
            else {
                out.push_back(constraint(make_fn("=", f->loc, {read, lower_expr(f)})));
            }
        }
    };

    lower_body = [&](std::vector<Literal>& body) {
        std::vector<Literal> extra;
        // `v = [...]` (either way round), decided below.
        std::vector<std::pair<ExprPtr, ExprPtr>> pending;
        std::map<std::string, std::string> var_record;   // a variable's record type, where an atom says
        for (auto& l: body) {
            if (l.kind == LitKind::atom || l.kind == LitKind::negation) {
                for (size_t i = 0; i < l.atom.args.size(); i++) {
                    auto& a = l.atom.args[i];
                    const std::string rt = attr_record(l.atom, i);
                    if (is_record(a) && a->name != "nil" && rt.empty() && program.find_rel(l.atom.rel) >= 0
                        && i < program.rels[size_t(program.find_rel(l.atom.rel))].attrs.size()) {
                        errors_.push_back(error_at(a->loc, std::format("attribute {} of '{}' is not a record", i + 1, l.atom.rel)));
                        continue;
                    }
                    if (a->op == ExprOp::var && !rt.empty()) var_record.emplace(a->name, rt);
                    if (!is_record(a)) {
                        a = lower_expr(a);
                    }
                    else if (l.kind == LitKind::negation) {
                        a = pack(a, rt);
                    }
                    else if (a->name == "nil") {
                        a = make_num(0, a->loc);
                    }
                    else {
                        auto v = make_var(std::format("$r{}", ++fresh), a->loc);
                        if (!rt.empty()) var_record.emplace(v->name, rt);
                        unpack(v, a, rt, extra);
                        a = v;
                    }
                }
            }
            else {
                auto& c = l.cond;
                if (c->op == ExprOp::functor && c->name == "=" && c->args.size() == 2) {
                    auto x = c->args[0], y = c->args[1];
                    if (is_record(x) && y->op == ExprOp::var) std::swap(x, y);
                    if (x->op == ExprOp::var && is_record(y) && y->name != "nil") {
                        pending.emplace_back(x, y);
                        l.cond = nullptr;   // dropped below
                        continue;
                    }
                }
                c = lower_expr(c);
            }
        }
        std::erase_if(body, [](const Literal& l) { return l.kind == LitKind::constraint && !l.cond; });
        for (auto& l: extra) body.push_back(std::move(l));

        // The bound variables: an atom's, then those an equality binds from them.
        auto bound = [&] {
            std::set<std::string> g;
            for (const auto& l: body) {
                if (l.kind == LitKind::atom) {
                    for (const auto& a: l.atom.args) {
                        if (a->op == ExprOp::var) g.insert(a->name);
                    }
                }
            }
            for (bool more = true; more;) {
                more = false;
                for (const auto& l: body) {
                    if (l.kind != LitKind::constraint || l.cond->name != "=" || l.cond->args.size() != 2) continue;
                    for (int side = 0; side < 2; side++) {
                        const auto& x = l.cond->args[size_t(side)];
                        const auto& y = l.cond->args[size_t(1 - side)];
                        if (x->op != ExprOp::var || g.contains(x->name)) continue;
                        std::set<std::string> need;
                        record_vars(y, need);
                        if (std::ranges::all_of(need, [&](const std::string& n) { return g.contains(n); })) {
                            g.insert(x->name);
                            more = true;
                        }
                    }
                }
            }
            return g;
        };
        while (!pending.empty()) {
            const auto g = bound();
            bool progress = false;
            for (size_t k = 0; k < pending.size(); k++) {
                auto [v, rec] = pending[k];
                std::set<std::string> need;
                record_vars(rec, need);
                const bool fields_bound = std::ranges::all_of(need, [&](const std::string& n) { return g.contains(n); });
                const bool last = !progress && k + 1 == pending.size();
                if (g.contains(v->name) && (!fields_bound || has_unnamed(rec))) {
                    auto it = var_record.find(v->name);
                    std::vector<Literal> out;
                    unpack(v, rec, it == var_record.end() ? std::string() : it->second, out);
                    for (auto& l: out) body.push_back(std::move(l));
                }
                else if (fields_bound || last) {
                    auto it = var_record.find(v->name);
                    body.push_back(constraint(make_fn("=", rec->loc, {v, pack(rec, it == var_record.end() ? std::string() : it->second)})));
                }
                else {
                    continue;
                }
                pending.erase(pending.begin() + std::ptrdiff_t(k));
                progress = true;
                break;
            }
            // Equalities between variables share a record type.
            for (const auto& l: body) {
                if (l.kind != LitKind::constraint || l.cond->name != "=" || l.cond->args.size() != 2) continue;
                const auto& x = l.cond->args[0];
                const auto& y = l.cond->args[1];
                if (x->op != ExprOp::var || y->op != ExprOp::var) continue;
                if (auto it = var_record.find(x->name); it != var_record.end()) var_record.emplace(y->name, it->second);
                if (auto it = var_record.find(y->name); it != var_record.end()) var_record.emplace(x->name, it->second);
            }
        }
    };

    for (auto& r: program.rules) {
        lower_body(r.body);
        for (size_t i = 0; i < r.head.args.size(); i++) {
            auto& a = r.head.args[i];
            a = is_record(a) ? pack(a, attr_record(r.head, i)) : lower_expr(a);
        }
    }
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
        collect(list(root), nullptr, globals_);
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

    // A qualified name's text (a.b.c); a plain name's.
    static std::string qname(AnyVal n)
    {
        if (tom::code(n) != T::QNAME) return std::string(name(n));
        std::string r;
        for (AnyVal p: tom::elements(get(n, T::ITEMS))) {
            if (!r.empty()) r += '.';
            r += name(p);
        }
        return r;
    }

    // ---- components (docs/sql-engine-design.md, 5.2.1, V7.1)

    // A component's definition: its node, the components defined in it, and
    // the scope it is defined in (a component's name is looked up from there out).
    struct CompDef {
        AnyVal node;
        const CompDef* parent{};
        std::map<std::string, CompDef, std::less<>> nested;
        std::vector<std::string> params;
    };

    // An instance being expanded: its path's prefix, the relations and types it
    // declares (relative names, a nested instance's under its name), the enclosing one.
    struct Inst {
        std::string prefix;
        std::set<std::string, std::less<>> rels;
        std::set<std::string, std::less<>> types;
        const Inst* outer{};
    };

    // The context of the items being read: the instance, the component's type
    // arguments, the component (for its nested components), the relations whose
    // inherited clauses are overridden.
    struct Ctx {
        const Inst* inst{};
        std::map<std::string, std::string, std::less<>> targs;
        const CompDef* def{};
        std::set<std::string, std::less<>> overridden;
    };

    void collect(const std::vector<AnyVal>& items, const CompDef* parent, std::map<std::string, CompDef, std::less<>>& into)
    {
        for (AnyVal i: items) {
            if (tom::code(i) != T::COMP_DEF) continue;
            const std::string nm(tom::text(get(i, T::NAME)));
            if (into.contains(nm)) {
                st_.add_error(at(i), std::format("component '{}' is defined twice", nm));
                continue;
            }
            auto& d = into[nm];
            d.node = i;
            d.parent = parent;
            for (AnyVal p: list(get(i, T::PARAMS))) d.params.emplace_back(name(p));
            collect(list(get(i, T::ITEMS)), &d, d.nested);
        }
    }

    const CompDef* find_comp(std::string_view nm, const CompDef* from) const
    {
        for (const CompDef* d = from; d; d = d->parent) {
            if (auto it = d->nested.find(nm); it != d->nested.end()) return &it->second;
        }
        auto it = globals_.find(nm);
        return it == globals_.end() ? nullptr : &it->second;
    }

    // A relation's name in the context: the innermost instance declaring it, else global.
    std::string resolve_rel(const std::string& nm) const
    {
        for (const Inst* i = ctx_.inst; i; i = i->outer) {
            if (i->rels.contains(nm)) return i->prefix + nm;
        }
        return nm;
    }

    std::string resolve_type(const std::string& nm) const
    {
        if (auto it = ctx_.targs.find(nm); it != ctx_.targs.end()) return it->second;
        for (const Inst* i = ctx_.inst; i; i = i->outer) {
            if (i->types.contains(nm)) return i->prefix + nm;
        }
        return nm;
    }

    // A component reference's definition and type arguments (resolved in the context).
    std::optional<std::pair<const CompDef*, std::map<std::string, std::string, std::less<>>>> comp_of(AnyVal ref)
    {
        const auto nm = tom::text(get(ref, T::NAME));
        const CompDef* d = find_comp(nm, ctx_.def);
        if (!d) {
            st_.add_error(at(ref), std::format("component '{}' is not defined", nm));
            return std::nullopt;
        }
        std::vector<std::string> args;
        for (AnyVal a: list(get(ref, T::ARGS))) args.push_back(resolve_type(qname(a)));
        if (args.size() != d->params.size()) {
            st_.add_error(at(ref), std::format("component '{}' takes {} type arguments, given {}", nm, d->params.size(), args.size()));
            return std::nullopt;
        }
        std::map<std::string, std::string, std::less<>> targs;
        for (size_t i = 0; i < args.size(); i++) targs[d->params[i]] = args[i];
        return std::pair{d, std::move(targs)};
    }

    // What an instance of the component declares (its bases' and nested instances' too).
    void declared(const CompDef& d, Inst& into, int depth)
    {
        if (depth > MaxCompDepth) return;
        Ctx saved = ctx_;
        ctx_.def = &d;
        for (AnyVal b: list(get(d.node, T::BASES))) {
            if (auto c = comp_of(b)) {
                ctx_.targs = c->second;
                declared(*c->first, into, depth + 1);
                ctx_ = saved;
                ctx_.def = &d;
            }
        }
        for (AnyVal i: list(get(d.node, T::ITEMS))) {
            switch (tom::code(i)) {
            case T::DECL:
                for (AnyVal r: list(get(i, T::NAME))) into.rels.emplace(name(r));
                break;
            case T::TYPE_DEF: into.types.emplace(name(get(i, T::NAME))); break;
            case T::INIT: {
                if (auto c = comp_of(get(i, T::VALUE))) {
                    Inst sub;
                    ctx_.targs = c->second;
                    declared(*c->first, sub, depth + 1);
                    const std::string j(tom::text(get(i, T::NAME)));
                    for (const auto& r: sub.rels) into.rels.insert(j + "." + r);
                    for (const auto& t: sub.types) into.types.insert(j + "." + t);
                    ctx_ = saved;
                    ctx_.def = &d;
                }
                break;
            }
            default: break;
            }
        }
        ctx_ = saved;
    }

    // `.init j = C<...>` in the context: the instance's items expanded.
    void instantiate(AnyVal init)
    {
        const std::string j(tom::text(get(init, T::NAME)));
        auto c = comp_of(get(init, T::VALUE));
        if (!c) return;
        if (++depth_ > MaxCompDepth) {
            st_.add_error(at(init), std::format("components instantiated deeper than {} (a component instantiates itself?)", MaxCompDepth));
            depth_--;
            return;
        }
        auto inst = std::make_unique<Inst>();
        inst->prefix = (ctx_.inst ? ctx_.inst->prefix : std::string()) + j + ".";
        inst->outer = ctx_.inst;
        Ctx saved = ctx_;
        ctx_.targs = c->second;
        declared(*c->first, *inst, 0);
        ctx_.inst = inst.get();
        expand(*c->first, c->second, {});
        ctx_ = saved;
        instances_.push_back(std::move(inst));
        depth_--;
    }

    // A component's items in the current instance: its bases' first (their clauses
    // of a relation it overrides dropped), then its own.
    void expand(const CompDef& d, const std::map<std::string, std::string, std::less<>>& targs,
                const std::set<std::string, std::less<>>& overridden)
    {
        if (++depth_ > MaxCompDepth) {
            st_.add_error(at(d.node), std::format("components inherited deeper than {} (a component inherits itself?)", MaxCompDepth));
            depth_--;
            return;
        }
        Ctx saved = ctx_;
        ctx_.def = &d;
        ctx_.targs = targs;
        std::set<std::string, std::less<>> own;
        for (AnyVal i: list(get(d.node, T::ITEMS))) {
            if (tom::code(i) == T::OVERRIDE) own.emplace(tom::text(get(i, T::NAME)));
        }
        auto down = overridden;
        down.insert(own.begin(), own.end());
        for (AnyVal b: list(get(d.node, T::BASES))) {
            if (auto c = comp_of(b)) {
                expand(*c->first, c->second, down);
                ctx_.def = &d;
                ctx_.targs = targs;
            }
        }
        ctx_.overridden = overridden;
        for (AnyVal i: list(get(d.node, T::ITEMS))) item(i);
        ctx_ = saved;
        depth_--;
    }

    void item(AnyVal n)
    {
        const std::string prefix = ctx_.inst ? ctx_.inst->prefix : std::string();
        switch (tom::code(n)) {
        case T::COMP_DEF: break;   // collected
        case T::INIT: instantiate(n); break;
        case T::OVERRIDE: break;   // read by expand
        case T::DECL: {
            std::vector<Attr> attrs;
            for (AnyVal a: list(get(n, T::ARGS))) {
                Attr x;
                x.name = std::string(tom::text(get(a, T::NAME)));
                x.type_name = resolve_type(std::string(tom::text(get(a, T::TYPE))));
                attrs.push_back(std::move(x));
            }
            std::vector<DatalogState::Qualifier> quals;
            for (AnyVal q: list(get(n, T::QUALS))) {
                if (tom::code(q) == T::CHOICE) {
                    DatalogState::Qualifier c{"choice-domain", at(q), {}};
                    for (AnyVal k: tom::elements(get(q, T::ITEMS))) {
                        auto& key = c.keys.emplace_back();
                        for (AnyVal a: tom::elements(get(k, T::ITEMS))) key.emplace_back(name(a));
                    }
                    quals.push_back(std::move(c));
                    continue;
                }
                quals.push_back({tom::text(get(q, T::VALUE)), at(q), {}});
            }
            for (AnyVal r: list(get(n, T::NAME))) st_.add_decl(prefix + std::string(name(r)), at(r), attrs, quals);
            break;
        }
        case T::TYPE_DEF: {
            if (AnyVal rt = get(n, T::VALUE); !rt.is_null() && tom::code(rt) == T::ADT_TYPE) {
                std::vector<std::pair<std::string, std::vector<Attr>>> branches;
                for (AnyVal b: list(get(rt, T::ITEMS))) {
                    std::vector<Attr> fields;
                    for (AnyVal a: list(get(b, T::ITEMS))) {
                        Attr x;
                        x.name = std::string(tom::text(get(a, T::NAME)));
                        x.type_name = resolve_type(std::string(tom::text(get(a, T::TYPE))));
                        fields.push_back(std::move(x));
                    }
                    branches.emplace_back(std::string(tom::text(get(b, T::NAME))), std::move(fields));
                }
                AnyVal nm = get(n, T::NAME);
                st_.add_adt(prefix + std::string(name(nm)), at(nm), std::move(branches));
                break;
            }
            if (AnyVal rt = get(n, T::VALUE); !rt.is_null()) {
                std::vector<Attr> fields;
                for (AnyVal a: list(get(rt, T::ITEMS))) {
                    Attr x;
                    x.name = std::string(tom::text(get(a, T::NAME)));
                    x.type_name = resolve_type(std::string(tom::text(get(a, T::TYPE))));
                    fields.push_back(std::move(x));
                }
                AnyVal nm = get(n, T::NAME);
                st_.add_record_type(prefix + std::string(name(nm)), at(nm), std::move(fields));
                break;
            }
            std::vector<std::string> parts;
            for (AnyVal p: list(get(n, T::ITEMS))) parts.push_back(resolve_type(std::string(name(p))));
            AnyVal nm = get(n, T::NAME);
            st_.add_type(prefix + std::string(name(nm)), at(nm), parts);
            break;
        }
        case T::IO: {
            std::vector<IoTarget> ts;
            for (AnyVal t: list(get(n, T::ITEMS))) {
                IoTarget x{resolve_rel(qname(get(t, T::NAME))), at(t), {}};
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
            for (AnyVal h: list(get(n, T::HEADS))) {
                // A clause of a relation the deriving component overrides: not inherited.
                if (ctx_.overridden.contains(qname(get(h, T::NAME)))) return;
                heads.push_back(atom(h));
            }
            AnyVal body = get(n, T::BODY);
            st_.add_clause(std::move(heads), body.is_null() ? Dnf{{}} : dnf(body));
            break;
        }
        default: break;   // .pragma
        }
    }

    Dnf dnf(AnyVal n)
    {
        // A body's disjunctions are multiplied out into rules: a conjunction
        // of n disjunctions makes 2^n (M-R13: 26 ran out of memory). Up to
        // MaxBodyRules a clause.
        constexpr size_t MaxBodyRules = 4096;
        if (tom::code(n) == T::DISJ) {
            Dnf r;
            for (AnyVal c: list(n)) {
                for (auto& conj: dnf(c)) r.push_back(std::move(conj));
                if (r.size() > MaxBodyRules) {
                    st_.add_error(at(n), std::format("a body of more than {} alternatives (disjunctions multiplied out)", MaxBodyRules));
                    return Dnf{{}};
                }
            }
            return r;
        }
        if (tom::code(n) == T::CONJ) {
            Dnf r{{}};
            for (AnyVal t: list(n)) {
                Dnf d = dnf(t);
                if (r.size() * d.size() > MaxBodyRules) {
                    st_.add_error(at(n), std::format("a body of more than {} alternatives (disjunctions multiplied out)", MaxBodyRules));
                    return Dnf{{}};
                }
                r = dnf_and(r, d);
            }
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
        a.rel = resolve_rel(qname(get(n, T::NAME)));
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
        case T::RECORD: return st_.record(at(n), exprs(get(n, T::ARGS)));
        case T::NIL: return st_.nil(at(n));
        case T::CTOR: return st_.constructor(tom::text(get(n, T::NAME)), at(n), exprs(get(n, T::ARGS)));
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

    static constexpr int MaxCompDepth = 64;

    DatalogState& st_;
    std::map<std::string, CompDef, std::less<>> globals_;
    std::vector<std::unique_ptr<Inst>> instances_;
    Ctx ctx_;
    int depth_{};
};

}

namespace {

// The parser, the reader, the analysis and the expression trees' destructors
// recurse once a level of nesting: a parenthesis, a prefix operator, and an
// operand of a chain of binary operators (`1+1+...` is a tree as deep as it
// is long). Bounded before the parse (M-R13: 20000 parentheses, prefix
// minuses or 200000 terms overflowed the stack), as SQL's check_nesting().
std::optional<std::string> datalog_too_deep(std::string_view src)
{
    constexpr int MaxNesting = 200;
    constexpr int MaxOperators = 4000;   // in one clause
    int depth = 0, prefix = 0, operators = 0;
    bool operand_next = true;
    const size_t n = src.size();
    size_t line = 1;
    for (size_t i = 0; i < n;) {
        const char c = src[i];
        if (c == '\n') { line++; i++; continue; }
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            while (i < n && src[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            i += 2;
            while (i < n && !(src[i] == '*' && i + 1 < n && src[i + 1] == '/')) { line += src[i] == '\n'; i++; }
            i += 2;
            continue;
        }
        if (c == '"') {
            i++;
            while (i < n && src[i] != '"') { if (src[i] == '\\') i++; i++; }
            i++;
            operand_next = false;
            prefix = 0;
            continue;
        }
        if (c == '(' || c == '{' || c == '[') {
            depth++;
            operand_next = true;
        }
        else if (c == ')' || c == '}' || c == ']') {
            depth = std::max(0, depth - 1);
            operand_next = false;
            prefix = 0;
        }
        else if (c == '.' && (i + 1 >= n || !std::isdigit(static_cast<unsigned char>(src[i + 1])))) {
            operators = 0;      // the end of a clause (not a number's point)
            operand_next = true;
        }
        else if (std::strchr("+-*/%^&|!~<>=", c)) {
            if (operand_next) prefix++;
            else operators++;
            operand_next = true;
        }
        else if (c == ',' || c == ':' || c == ';') {
            operand_next = true;
            prefix = 0;
        }
        else if (!std::isspace(static_cast<unsigned char>(c))) {
            operand_next = false;
            prefix = 0;
        }
        if (depth + prefix > MaxNesting) {
            return std::format("line {}: the program nests deeper than {} levels", line, MaxNesting);
        }
        if (operators > MaxOperators) {
            return std::format("line {}: a clause of more than {} operators", line, MaxOperators);
        }
        i++;
    }
    return std::nullopt;
}

}

namespace {

// Soufflé runs a program through the C preprocessor: its object-like
// `#define NAME text`, replaced token by token outside strings and comments
// (docs/sql-engine-design.md, 5.2.1). A directive's line becomes empty, so the
// lines keep their numbers. Another directive is an error.
Expected<std::string> preprocess(std::string_view src, const std::string& file)
{
    if (src.find('#') == std::string_view::npos) return std::string(src);
    std::map<std::string, std::string, std::less<>> defs;
    std::string out;
    out.reserve(src.size());
    auto ident_start = [](char c) { return std::isalpha(uint8_t(c)) || c == '_'; };
    auto ident_char = [](char c) { return std::isalnum(uint8_t(c)) || c == '_' || c == '?'; };
    // A name's replacement, rescanned (cpp's: a macro inside its own expansion stays).
    std::function<void(std::string_view, std::set<std::string, std::less<>>&, std::string&)> expand =
        [&](std::string_view w, std::set<std::string, std::less<>>& active, std::string& to) {
        auto it = defs.find(w);
        if (it == defs.end() || active.contains(w)) {
            to += w;
            return;
        }
        active.emplace(w);
        const std::string_view body = it->second;
        for (size_t i = 0; i < body.size();) {
            if (body[i] == '"') {
                size_t j = i + 1;
                while (j < body.size() && body[j] != '"') j += body[j] == '\\' ? 2 : 1;
                j = std::min(j + 1, body.size());
                to += body.substr(i, j - i);
                i = j;
            }
            else if (ident_start(body[i]) && (i == 0 || !ident_char(body[i - 1]))) {
                size_t j = i;
                while (j < body.size() && ident_char(body[j])) j++;
                expand(body.substr(i, j - i), active, to);
                i = j;
            }
            else {
                to += body[i++];
            }
        }
        active.erase(active.find(w));
    };
    size_t line_no = 0;
    bool in_block = false;
    for (size_t at = 0; at <= src.size();) {
        size_t e = src.find('\n', at);
        if (e == std::string_view::npos) e = src.size();
        std::string_view line = src.substr(at, e - at);
        line_no++;
        size_t k = 0;
        while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) k++;
        if (!in_block && k < line.size() && line[k] == '#') {
            std::string_view d = line.substr(k + 1);
            while (!d.empty() && d[0] == ' ') d.remove_prefix(1);
            if (!d.starts_with("define ")) {
                return make_error(ErrorCode::PARSE_ERROR, "{}:{}:{}: the preprocessor's directive is not supported (only #define NAME text)",
                                  file, line_no, k + 1);
            }
            d.remove_prefix(7);
            while (!d.empty() && d[0] == ' ') d.remove_prefix(1);
            size_t n = 0;
            while (n < d.size() && ident_char(d[n])) n++;
            if (n == 0 || (n < d.size() && d[n] == '(')) {
                return make_error(ErrorCode::PARSE_ERROR, "{}:{}:{}: only an object-like #define NAME text is supported", file, line_no, k + 1);
            }
            std::string_view body = d.substr(n);
            while (!body.empty() && (body[0] == ' ' || body[0] == '\t')) body.remove_prefix(1);
            defs[std::string(d.substr(0, n))] = std::string(body);
        }
        else {
            // The line's identifiers outside strings and comments replaced.
            for (size_t i = 0; i < line.size();) {
                const char c = line[i];
                if (in_block) {
                    if (c == '*' && i + 1 < line.size() && line[i + 1] == '/') { out += "*/"; i += 2; in_block = false; continue; }
                    out += c; i++; continue;
                }
                if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') { out += line.substr(i); break; }
                if (c == '/' && i + 1 < line.size() && line[i + 1] == '*') { out += "/*"; i += 2; in_block = true; continue; }
                if (c == '"') {
                    size_t j = i + 1;
                    while (j < line.size() && line[j] != '"') j += line[j] == '\\' ? 2 : 1;
                    j = std::min(j + 1, line.size());
                    out += line.substr(i, j - i);
                    i = j;
                    continue;
                }
                if (ident_start(c) && (i == 0 || !ident_char(line[i - 1]))) {
                    size_t j = i;
                    while (j < line.size() && ident_char(line[j])) j++;
                    std::set<std::string, std::less<>> active;
                    expand(line.substr(i, j - i), active, out);
                    i = j;
                    continue;
                }
                out += c;
                i++;
            }
        }
        if (e < src.size()) out += '\n';
        at = e + 1;
    }
    return out;
}

}

Expected<Program> parse_datalog(std::string_view source_text, std::string file)
{
    LOGOS_TRY(auto text, preprocess(source_text, file));
    const std::string_view source = text;
    if (auto deep = datalog_too_deep(source)) {
        return make_error(ErrorCode::PARSE_ERROR, "{}:{}", file, *deep);
    }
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
