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

// The SQL parser's reader (docs/sql-engine-design.md, 6.7): the generated parser
// (grammars/sql.peg) returns the script as a Writ TOM tree, the grammar's own; this
// reads it into the engine's AST (memoria/sql/ast.hpp). What the grammar leaves to
// its reader is here: names and literals spelled, `?` numbered, SQL's call forms,
// a table's constraints gathered, each statement's text.

#include <memoria/sql/parser.hpp>

#include "sql_parser.hpp"

#include "tom_read.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>

namespace memoria::sql {

using namespace ast;

namespace {

namespace T = sql_grammar::sql_ast;   // the tree's fields and node codes (sql.peg)

using tom::AnyVal;
using tom::get;
using tom::has;
int32_t code_of(AnyVal v) noexcept { return tom::code(v); }
std::string_view text_of(AnyVal v) noexcept { return tom::text(v); }

std::string lower(std::string_view s)
{
    std::string r(s);
    for (auto& c: r) {
        c = char(std::tolower(static_cast<unsigned char>(c)));
    }
    return r;
}

// A list's elements: a LIST node's ITEMS or a repetition's array; nulls skipped.
std::vector<AnyVal> items_of(AnyVal v)
{
    if (code_of(v) == T::LIST || code_of(v) == T::SCRIPT) {
        v = get(v, T::ITEMS);
    }
    return tom::elements(v);
}

class Lower {
public:
    explicit Lower(std::string_view source): src_(source) {}

    std::vector<StmtP> script(AnyVal root)
    {
        std::vector<StmtP> r;
        for (AnyVal s: items_of(root)) {
            r.push_back(stmt(s));
        }
        // `?` is numbered by its place in the script.
        std::ranges::stable_sort(qparams_, {}, [](const auto& p) { return p->pos; });
        int n = 1;
        for (auto& p: qparams_) p->param = n++;
        return r;
    }

private:
    // ---- spans and spelling

    Pos pos(AnyVal n) const noexcept
    {
        return Pos(tom::span_start(tom::span(n, T::SRC_SPAN)));
    }

    // A binary operator's position: after its left operand's text, past
    // spaces, comments' absence assumed, and the operand's closing parentheses.
    Pos op_pos(AnyVal lhs, Pos fallback) const noexcept
    {
        const auto t = text(lhs);
        if (!t.data()) return fallback;
        size_t at = size_t(t.data() - src_.data()) + t.size();
        while (at < src_.size() && (src_[at] == ' ' || src_[at] == '\t' || src_[at] == '\n' || src_[at] == '\r' || src_[at] == ')')) at++;
        return at < src_.size() ? Pos(at) : fallback;
    }

    std::string_view text(AnyVal n) const noexcept
    {
        const uint64_t s = tom::span(n, T::SRC_SPAN);
        const size_t at = std::min(tom::span_start(s), src_.size());
        return src_.substr(at, std::min(tom::span_length(s), src_.size() - at));
    }

    // A string constant's value: '...' with '' for a quote, or E'...' with
    // PostgreSQL's backslash escapes (\b \f \n \r \t, \o \oo \ooo octal,
    // \xh \xhh hexadecimal, \uXXXX \UXXXXXXXX code points; another
    // character escaped is itself).
    static std::string string_value(std::string_view t)
    {
        const bool esc = !t.empty() && (t[0] == 'e' || t[0] == 'E');
        if (esc) t.remove_prefix(1);
        std::string s;
        auto utf8 = [&](uint32_t c) {
            if (c < 0x80) s.push_back(char(c));
            else if (c < 0x800) { s.push_back(char(0xC0 | (c >> 6))); s.push_back(char(0x80 | (c & 0x3F))); }
            else if (c < 0x10000) {
                s.push_back(char(0xE0 | (c >> 12))); s.push_back(char(0x80 | ((c >> 6) & 0x3F))); s.push_back(char(0x80 | (c & 0x3F)));
            }
            else {
                s.push_back(char(0xF0 | (c >> 18))); s.push_back(char(0x80 | ((c >> 12) & 0x3F)));
                s.push_back(char(0x80 | ((c >> 6) & 0x3F))); s.push_back(char(0x80 | (c & 0x3F)));
            }
        };
        auto digits = [&](size_t& i, size_t max, int base) {
            uint32_t v = 0;
            size_t k = 0;
            for (; k < max && i + 1 < t.size() - 1; k++) {
                const char d = t[i + 1];
                const int x = d >= '0' && d <= '9' ? d - '0' : d >= 'a' && d <= 'f' ? d - 'a' + 10 : d >= 'A' && d <= 'F' ? d - 'A' + 10 : 99;
                if (x >= base) break;
                v = v * uint32_t(base) + uint32_t(x);
                i++;
            }
            return std::pair{v, k};
        };
        for (size_t i = 1; i + 1 < t.size(); i++) {
            const char c = t[i];
            if (c == '\'') {
                s.push_back(c);
                i++;
                continue;
            }
            if (!esc || c != '\\' || i + 2 >= t.size()) {
                s.push_back(c);
                continue;
            }
            const char e = t[++i];
            switch (e) {
                case 'b': s.push_back('\b'); break;
                case 'f': s.push_back('\f'); break;
                case 'n': s.push_back('\n'); break;
                case 'r': s.push_back('\r'); break;
                case 't': s.push_back('\t'); break;
                case 'x': {
                    auto [v, k] = digits(i, 2, 16);
                    if (k == 0) s.push_back('x');
                    else s.push_back(char(v));
                    break;
                }
                case 'u':
                case 'U': {
                    auto [v, k] = digits(i, e == 'u' ? 4 : 8, 16);
                    if (k == 0) s.push_back(e);
                    else utf8(v);
                    break;
                }
                default:
                    if (e >= '0' && e <= '7') {
                        i--;
                        auto [v, k] = digits(i, 3, 8);
                        s.push_back(char(v));
                    }
                    else {
                        s.push_back(e);
                    }
            }
        }
        return s;
    }

    // A name: an IDENTIFIER node or a token; unquoted names in lower case.
    static std::string ident(AnyVal n)
    {
        if (code_of(n) == T::IDENTIFIER) n = get(n, T::VALUE);
        const auto t = text_of(n);
        if (t.size() >= 2 && t.front() == '"') {
            std::string r;
            for (size_t i = 1; i + 1 < t.size(); i++) {
                r.push_back(t[i]);
                if (t[i] == '"') i++;
            }
            return r;
        }
        return lower(t);
    }

    static std::vector<std::string> names(AnyVal list)
    {
        std::vector<std::string> r;
        for (AnyVal n: items_of(list)) r.push_back(ident(n));
        return r;
    }

    static bool flag(AnyVal n, uint8_t key) noexcept { return has(n, key); }

    // ---- types

    TypeName type(AnyVal n)
    {
        if (code_of(n) == T::ARRAY_TYPE) {
            TypeName t = type(get(n, T::TYPE));
            t.name += "[]";
            return t;
        }
        TypeName t;
        AnyVal nm = get(n, T::NAME);
        t.name = code_of(nm) == T::IDENTIFIER ? ident(nm) : std::string(text_of(nm));
        if (has(n, T::SCHEMA)) {
            // pg_catalog.int4: the engine's types are pg_catalog's.
            const auto schema = ident(get(n, T::SCHEMA));
            if (schema != "pg_catalog") t.name = schema + "." + t.name;
        }
        AnyVal tz = get(n, T::TZ);
        if (!tz.is_null() && lower(text_of(get(tz, T::OP))) == "with") {
            t.name += " with time zone";
        }
        AnyVal mods = get(n, T::MODS);
        if (!mods.is_null()) {
            t.m1 = int32_t(std::stol(std::string(text_of(get(mods, T::LHS)))));
            AnyVal m2 = get(mods, T::RHS);
            if (!m2.is_null()) t.m2 = int32_t(std::stol(std::string(text_of(get(m2, T::VALUE)))));
        }
        return t;
    }

    // ---- expressions

    static ExprP node(EK kind, Pos pos)
    {
        auto e = std::make_shared<Expr>();
        e->kind = kind;
        e->pos = pos;
        return e;
    }

    ExprP literal(Lit lit, Pos p, std::string text)
    {
        auto e = node(EK::literal, p);
        e->lit = lit;
        e->text = std::move(text);
        return e;
    }

    std::vector<ExprP> exprs(AnyVal list)
    {
        std::vector<ExprP> r;
        for (AnyVal x: items_of(list)) r.push_back(expr(x));
        return r;
    }

    ExprP opt_expr(AnyVal n) { return n.is_null() ? nullptr : expr(n); }

    static std::string op_text(AnyVal tok)
    {
        if (code_of(tok) == T::OPERATOR_REF) {
            // OPERATOR(pg_catalog.op) is op; another schema's has no operators
            // (the binder's 42883).
            auto op = op_text(get(tok, T::OP));
            if (has(tok, T::SCHEMA)) {
                const auto schema = ident(get(tok, T::SCHEMA));
                if (schema != "pg_catalog") return schema + "." + op;
            }
            return op;
        }
        auto op = lower(text_of(tok));
        return op == "!=" ? std::string("<>") : op;
    }

    ExprP func(std::string name, Pos p, std::vector<ExprP> args)
    {
        auto e = node(EK::func, p);
        e->op = std::move(name);
        e->args = std::move(args);
        return e;
    }

    ExprP expr(AnyVal n)
    {
        const Pos p = pos(n);
        switch (code_of(n)) {
        case T::LIT_INT: return literal(Lit::integer, p, std::string(text_of(get(n, T::VALUE))));
        case T::LIT_DEC: return literal(Lit::decimal, p, std::string(text_of(get(n, T::VALUE))));
        case T::LIT_STR: {
            return literal(Lit::string, p, string_value(text_of(get(n, T::VALUE))));
        }
        case T::LIT_NULL: return literal(Lit::null, p, "NULL");
        case T::DEFAULT_EXPR: return node(EK::default_, p);
        case T::LIT_BOOL: {
            const auto t = text_of(get(n, T::VALUE));
            return literal(Lit::boolean, p, (t[0] == 't' || t[0] == 'T') ? "true" : "false");
        }
        case T::PARAM_REF: {
            auto e = node(EK::param, p);
            const auto t = text_of(get(n, T::VALUE));
            if (t == "?") qparams_.push_back(e);
            else e->param = std::stoi(std::string(t.substr(1)));
            return e;
        }
        case T::COLUMN: {
            AnyVal nm = get(n, T::NAME);
            auto name = ident(nm);
            const bool qualified = has(n, T::QUAL);
            if (!qualified && (name == "current_date" || name == "current_timestamp" || name == "localtimestamp"
                               || name == "current_catalog" || name == "current_schema" || name == "current_user"
                               || name == "session_user" || name == "current_role" || name == "user")
                && text_of(code_of(nm) == T::IDENTIFIER ? get(nm, T::VALUE) : nm).front() != '"') {
                // SQL's niladic functions: reserved words, as PostgreSQL's.
                return func(std::move(name), pos(nm), {});
            }
            // PostgreSQL's position: the qualified name's start.
            auto e = node(EK::column, has(n, T::SCHEMA) ? pos(get(n, T::SCHEMA)) : qualified ? pos(get(n, T::QUAL)) : pos(nm));
            if (qualified) e->qual = ident(get(n, T::QUAL));
            if (has(n, T::SCHEMA)) e->qual = ident(get(n, T::SCHEMA)) + "." + e->qual;
            e->text = std::move(name);
            return e;
        }
        case T::BINOP: {
            auto a = expr(get(n, T::LHS));
            auto op = op_text(get(n, T::OP));
            if (op == "~~" || op == "!~~" || op == "~~*" || op == "!~~*") {
                // PostgreSQL's operators of LIKE and ILIKE.
                auto e = node(EK::like, a->pos);
                e->negated = op[0] == '!';
                e->op = op.back() == '*' ? "ilike" : "like";
                e->args.push_back(std::move(a));
                e->args.push_back(expr(get(n, T::RHS)));
                return e;
            }
            // At its operator, as PostgreSQL's errors point (S1).
            auto e = node(EK::binary, op_pos(get(n, T::LHS), a->pos));
            e->op = std::move(op);
            e->args.push_back(std::move(a));
            e->args.push_back(expr(get(n, T::RHS)));
            return e;
        }
        case T::UNARY: {
            const auto op = op_text(get(n, T::OP));
            auto x = expr(get(n, T::VALUE));
            // A negative number literal stays a literal (PostgreSQL folds it too).
            if (op == "-" && x->kind == EK::literal && (x->lit == Lit::integer || x->lit == Lit::decimal) &&
                x->text[0] != '-') {
                x->text = "-" + x->text;
                x->pos = p;
                return x;
            }
            auto e = node(EK::unary, p);
            e->op = op;
            e->args.push_back(std::move(x));
            return e;
        }
        case T::IS: {
            auto a = expr(get(n, T::LHS));
            auto e = node(EK::is, a->pos);
            auto what = op_text(get(n, T::OP));
            e->negated = has(n, T::NEG);
            if (what == "isnull") what = "null";
            if (what == "notnull") {
                what = "null";
                e->negated = true;
            }
            e->op = std::move(what);
            e->args.push_back(std::move(a));
            if (has(n, T::RHS)) e->args.push_back(expr(get(n, T::RHS)));
            return e;
        }
        case T::QUANTIFIED: {
            auto a = expr(get(n, T::LHS));
            if (!has(n, T::QUERY)) {
                // op ANY | ALL (an array)
                auto e = node(EK::any_array, a->pos);
                e->op = op_text(get(n, T::OP));
                e->text = op_text(get(n, T::ALL)) == "all" ? "all" : "any";
                e->args.push_back(std::move(a));
                e->args.push_back(expr(get(n, T::RHS)));
                return e;
            }
            auto e = node(EK::in_query, a->pos);
            e->op = op_text(get(n, T::OP));
            e->text = op_text(get(n, T::ALL)) == "all" ? "all" : "any";
            e->args.push_back(std::move(a));
            e->query = query(get(n, T::QUERY));
            return e;
        }
        case T::BETWEEN: case T::IN_QUERY: case T::IN_LIST: case T::LIKE: {
            auto a = expr(get(n, T::LHS));
            const int32_t c = code_of(n);
            auto e = node(c == T::BETWEEN ? EK::between : c == T::IN_QUERY ? EK::in_query : c == T::IN_LIST ? EK::in_list : EK::like,
                          a->pos);
            e->negated = has(n, T::NEG);
            e->args.push_back(std::move(a));
            if (c == T::BETWEEN) {
                e->symmetric = has(n, T::SYMMETRIC);
                for (auto& x: exprs(get(n, T::ARGS))) e->args.push_back(std::move(x));
            }
            else if (c == T::IN_QUERY) {
                e->query = query(get(n, T::QUERY));
            }
            else if (c == T::IN_LIST) {
                for (auto& x: exprs(get(n, T::ARGS))) e->args.push_back(std::move(x));
            }
            else {
                e->op = op_text(get(n, T::OP));
                e->args.push_back(expr(get(n, T::RHS)));
                if (has(n, T::ESCAPE)) e->args.push_back(expr(get(n, T::ESCAPE)));
            }
            return e;
        }
        case T::CAST: {
            auto x = expr(get(n, T::VALUE));
            // x::type at the operand's place, CAST(...) and type 'text' at their first token.
            auto e = node(EK::cast, std::min(p, x->pos));
            e->type = type(get(n, T::TYPE));
            e->args.push_back(std::move(x));
            return e;
        }
        case T::EXISTS: case T::SUBQUERY: {
            auto e = node(code_of(n) == T::EXISTS ? EK::exists : EK::subquery, p);
            e->query = query(get(n, T::QUERY));
            return e;
        }
        case T::PAREN: {
            auto xs = exprs(get(n, T::ITEMS));
            if (xs.size() == 1) return xs[0];
            auto e = node(EK::row, xs[0]->pos);
            e->args = std::move(xs);
            return e;
        }
        case T::ARRAY_CTOR: {
            auto e = node(EK::array, p);
            if (has(n, T::QUERY)) e->query = query(get(n, T::QUERY));
            else e->args = exprs(get(n, T::ARGS));
            return e;
        }
        case T::SUBSCRIPT: {
            auto base = expr(get(n, T::VALUE));
            auto e = node(EK::subscript, base->pos);
            e->args.push_back(std::move(base));
            e->args.push_back(opt_expr(get(n, T::LHS)));
            if (has(n, T::OP)) {
                e->star = true;
                e->args.push_back(opt_expr(get(n, T::RHS)));
            }
            return e;
        }
        case T::FIELD: {
            auto base = expr(get(n, T::VALUE));
            auto e = node(EK::field, base->pos);
            e->args.push_back(std::move(base));
            e->text = ident(get(n, T::NAME));
            return e;
        }
        case T::COLLATE: {
            auto base = expr(get(n, T::VALUE));
            // At COLLATE, PostgreSQL's errors' position.
            auto e = node(EK::collate, op_pos(get(n, T::VALUE), base->pos));
            e->args.push_back(std::move(base));
            AnyVal c = get(n, T::NAME);
            e->text = ident(code_of(c) == T::QNAME ? get(c, T::NAME) : c);
            return e;
        }
        case T::ROW: {
            auto xs = exprs(get(n, T::ARGS));
            auto e = node(EK::row, xs.empty() ? 0 : xs[0]->pos);
            e->args = std::move(xs);
            return e;
        }
        case T::CASE: {
            auto e = node(EK::case_, p);
            e->args.push_back(opt_expr(get(n, T::VALUE)));
            for (AnyVal w: items_of(get(n, T::ITEMS))) {
                e->args.push_back(expr(get(w, T::LHS)));
                e->args.push_back(expr(get(w, T::RHS)));
            }
            e->else_ = opt_expr(get(n, T::ELSE));
            return e;
        }
        case T::WORD: return literal(Lit::string, p, ident(get(n, T::VALUE)));
        case T::TRIM: return trim(n, p);
        case T::FUNC: return call(n, p);
        default: return literal(Lit::null, p, "NULL");   // not an expression: the grammar's bug
        }
    }

    // trim([LEADING | TRAILING | BOTH] [chars] FROM s), trim(s[, chars]): btrim, ltrim, rtrim.
    ExprP trim(AnyVal n, Pos p)
    {
        const auto spec = lower(text_of(get(n, T::OP)));
        AnyVal a = get(n, T::ARGS);
        std::vector<ExprP> strs;
        ExprP chars;
        if (!has(a, T::VALUE)) {
            strs = exprs(get(a, T::ARGS));
        }
        else {
            auto first = expr(get(a, T::VALUE));
            AnyVal tail = get(a, T::TAIL);
            if (code_of(tail) == T::TRIM_FROM) {
                chars = std::move(first);
                strs = exprs(get(tail, T::ARGS));
            }
            else {
                strs.push_back(std::move(first));
                for (auto& x: exprs(tail)) strs.push_back(std::move(x));
            }
        }
        if (chars) strs.push_back(std::move(chars));
        return func(spec == "leading" ? "ltrim" : spec == "trailing" ? "rtrim" : "btrim", p, std::move(strs));
    }

    ExprP call(AnyVal n, Pos p)
    {
        // pg_catalog.f is f; another schema's name is kept whole (information_schema's
        // functions, or the binder's 42883).
        auto [schema, name] = qname(get(n, T::NAME));
        if (!schema.empty() && schema != "pg_catalog") name = schema + "." + name;
        auto args = exprs(get(n, T::ARGS));
        AnyVal tail = get(n, T::TAIL);
        if (!tail.is_null()) {
            // SQL's forms: substring(s FROM a FOR b) as substring(s, a, b), position(a IN s)
            // as strpos(s, a).
            const auto kw = lower(text_of(get(tail, T::OP)));
            auto a = expr(get(tail, T::LHS));
            if (kw == "in" && name == "position" && args.size() == 1) {
                return func("strpos", p, {std::move(a), std::move(args[0])});
            }
            if (kw != "in" && name == "substring" && args.size() == 1) {
                if (kw == "from") {
                    args.push_back(std::move(a));
                    if (has(tail, T::RHS)) args.push_back(expr(get(tail, T::RHS)));
                }
                else {
                    args.push_back(literal(Lit::integer, p, "1"));
                    args.push_back(std::move(a));
                }
                return func(std::move(name), p, std::move(args));
            }
            // Not a form of SQL's: a function of that name never takes it.
            return func(name + " " + kw, p, std::move(args));
        }
        auto e = func(std::move(name), p, std::move(args));
        e->star = has(n, T::STAR);
        e->distinct = has(n, T::DISTINCT);
        e->agg_order = order(get(n, T::ORDER));
        e->filter = opt_expr(get(n, T::FILTER));
        if (has(n, T::OVER)) e->over = window(get(n, T::OVER));
        return e;
    }

    std::shared_ptr<WindowDef> window(AnyVal n)
    {
        auto w = std::make_shared<WindowDef>();
        w->partition = exprs(get(n, T::PARTITION));
        w->order = order(get(n, T::ORDER));
        AnyVal f = get(n, T::FRAME);
        if (!f.is_null()) {
            const auto mode = lower(text_of(get(f, T::OP)));
            w->mode = mode == "rows" ? FrameMode::rows : mode == "range" ? FrameMode::range : FrameMode::groups;
            w->start = bound(get(f, T::LHS));
            if (has(f, T::RHS)) w->end = bound(get(f, T::RHS));
        }
        return w;
    }

    FrameBound bound(AnyVal n)
    {
        const auto op = lower(text_of(get(n, T::OP)));
        const bool preceding = lower(text_of(get(n, T::KIND))) == "preceding";
        if (op == "current") return FrameBound{BoundKind::current, nullptr};
        if (op == "unbounded") {
            return FrameBound{preceding ? BoundKind::unbounded_preceding : BoundKind::unbounded_following, nullptr};
        }
        return FrameBound{preceding ? BoundKind::preceding : BoundKind::following, expr(get(n, T::VALUE))};
    }

    std::vector<OrderItem> order(AnyVal list)
    {
        std::vector<OrderItem> r;
        for (AnyVal i: items_of(list)) {
            OrderItem o{expr(get(i, T::VALUE))};
            o.desc = lower(text_of(get(i, T::DESC))) == "desc";
            AnyVal nulls = get(i, T::NULLS);
            if (!nulls.is_null()) o.nulls = lower(text_of(get(nulls, T::OP))) == "first" ? 1 : 2;
            r.push_back(std::move(o));
        }
        return r;
    }

    // ---- queries

    QueryP query(AnyVal n)
    {
        switch (code_of(n)) {
        case T::QUERY_EXPR: return query_expr(n);
        case T::SET_OP: {
            auto q = std::make_shared<Query>();
            q->left = query(get(n, T::LHS));
            q->pos = q->left->pos;
            const auto op = lower(text_of(get(n, T::OP)));
            q->op = op == "union" ? SetOp::union_ : op == "except" ? SetOp::except : SetOp::intersect;
            q->all = lower(text_of(get(n, T::ALL))) == "all";
            q->right = query(get(n, T::RHS));
            return q;
        }
        case T::VALUES: {
            auto q = std::make_shared<Query>();
            q->pos = pos(n);
            q->is_values = true;
            for (AnyVal row: items_of(get(n, T::ITEMS))) q->values.push_back(exprs(row));
            return q;
        }
        default: return select(n);
        }
    }

    QueryP query_expr(AnyVal n)
    {
        auto q = query(get(n, T::BODY));
        AnyVal with = get(n, T::WITH);
        const auto limits = items_of(get(n, T::LIMIT));
        if (!items_of(get(n, T::OP)).empty()) q->locking = true;
        if (with.is_null() && !has(n, T::ORDER) && limits.empty()) {
            return q;
        }
        // A parenthesised query with its own clauses: a subquery of a new block.
        if (!q->order.empty() || q->limit || q->offset || !q->with.empty()) {
            auto ref = std::make_shared<TableRef>();
            ref->kind = TableRef::K::subquery;
            ref->query = q;
            ref->alias = "*subquery*";
            auto outer = std::make_shared<Query>();
            outer->pos = q->pos;
            outer->items.push_back(SelectItem{nullptr, {}, true, {}});
            outer->from.push_back(ref);
            q = outer;
        }
        if (!with.is_null()) {
            q->recursive = has(with, T::RECURSIVE);
            for (AnyVal c: items_of(get(with, T::ITEMS))) {
                q->with.push_back(Cte{ident(get(c, T::NAME)), names(get(c, T::COLS)), query(get(c, T::QUERY))});
            }
        }
        q->order = order(get(n, T::ORDER));
        for (AnyVal l: limits) {
            switch (code_of(l)) {
            case T::OFFSET_N: q->offset = expr(get(l, T::VALUE)); break;
            case T::FETCH_ONE: q->limit = literal(Lit::integer, pos(l), "1"); break;
            default: q->limit = opt_expr(get(l, T::VALUE)); break;   // LIMIT ALL: none
            }
        }
        return q;
    }

    QueryP select(AnyVal n)
    {
        auto q = std::make_shared<Query>();
        q->pos = pos(n);
        AnyVal d = get(n, T::DISTINCT);
        if (!d.is_null() && lower(text_of(get(d, T::OP))) == "distinct") {
            q->distinct = true;
            q->distinct_on = exprs(get(d, T::ARGS));
        }
        q->items = select_items(get(n, T::ITEMS));
        for (AnyVal t: items_of(get(n, T::FROM))) q->from.push_back(table(t));
        q->where = opt_expr(get(n, T::WHERE));
        q->group = exprs(get(n, T::GROUP));
        q->having = opt_expr(get(n, T::HAVING));
        return q;
    }

    std::vector<SelectItem> select_items(AnyVal list)
    {
        std::vector<SelectItem> r;
        for (AnyVal i: items_of(list)) {
            if (code_of(i) == T::STAR_ITEM) {
                std::string q = has(i, T::QUAL) ? ident(get(i, T::QUAL)) : std::string{};
                if (has(i, T::SCHEMA)) q = ident(get(i, T::SCHEMA)) + "." + q;
                r.push_back(SelectItem{nullptr, {}, true, std::move(q)});
            }
            else {
                r.push_back(SelectItem{expr(get(i, T::VALUE)), has(i, T::ALIAS) ? ident(get(i, T::ALIAS)) : std::string{},
                                       false, {}});
            }
        }
        return r;
    }

    void alias(TableRef& t, AnyVal a)
    {
        if (a.is_null()) return;
        t.alias = ident(get(a, T::NAME));
        t.col_aliases = names(get(a, T::COLS));
    }

    TableRefP table(AnyVal n)
    {
        auto t = std::make_shared<TableRef>();
        t->pos = pos(n);
        switch (code_of(n)) {
        case T::SUBQUERY_REF:
            t->kind = TableRef::K::subquery;
            t->query = query(get(n, T::QUERY));
            alias(*t, get(n, T::ALIAS));
            return t;
        case T::LATERAL: {
            auto x = table(get(n, T::VALUE));
            if (x->kind == TableRef::K::subquery) x->lateral = true;
            return x;
        }
        case T::JOIN: {
            t->kind = TableRef::K::join;
            t->left = table(get(n, T::LHS));
            t->pos = t->left->pos;
            AnyVal k = get(n, T::KIND);
            if (code_of(k) < 0 && !k.is_null()) {
                t->join = JoinKind::cross;
            }
            else {
                const auto jt = lower(text_of(get(k, T::OP)));
                t->join = jt == "left" ? JoinKind::left : jt == "right" ? JoinKind::right : jt == "full" ? JoinKind::full
                                                                                                      : JoinKind::inner;
            }
            t->natural = has(n, T::NATURAL);
            t->right = table(get(n, T::RHS));
            AnyVal c = get(n, T::VALUE);
            if (code_of(c) == T::ON_COND) t->on = expr(get(c, T::VALUE));
            if (code_of(c) == T::USING_COLS) t->using_cols = names(get(c, T::COLS));
            return t;
        }
        default:
            t->kind = TableRef::K::table;
            std::tie(t->schema, t->name) = qname(get(n, T::NAME));
            t->pos = pos(get(n, T::NAME));
            t->name_end = t->pos + Pos(text(get(n, T::NAME)).size());
            if (has(n, T::ARGS)) {
                t->kind = TableRef::K::function;
                t->args = exprs(get(get(n, T::ARGS), T::ARGS));
            }
            alias(*t, get(n, T::ALIAS));
            return t;
        }
    }

    // ---- statements

    // A qualified name (QNAME) or not: its schema (empty: none) and name.
    std::pair<std::string, std::string> qname(AnyVal n)
    {
        if (code_of(n) == T::QNAME) return {ident(get(n, T::SCHEMA)), ident(get(n, T::NAME))};
        return {std::string{}, ident(n)};
    }

    void qnames(AnyVal list, Stmt& s)
    {
        for (AnyVal i: items_of(list)) {
            auto [sch, nm] = qname(i);
            s.schemas.push_back(std::move(sch));
            s.names.push_back(std::move(nm));
        }
    }

    // A transaction's modes as settings: transaction_isolation=read committed,
    // transaction_read_only=on, transaction_deferrable=off.
    std::vector<std::string> txn_modes(AnyVal list)
    {
        std::vector<std::string> r;
        for (AnyVal m: items_of(list)) {
            const auto op = lower(text_of(get(m, T::OP)));
            if (op == "isolation") {
                const auto w = lower(text_of(get(m, T::VALUE)));
                r.push_back("transaction_isolation=" + (w == "serializable" ? w : w == "repeatable" ? "repeatable read" : "read " + w));
            }
            else if (op == "read") {
                r.push_back(std::string("transaction_read_only=") + (lower(text_of(get(m, T::VALUE))) == "only" ? "on" : "off"));
            }
            else {
                r.push_back(std::string("transaction_deferrable=") + (has(m, T::VALUE) ? "off" : "on"));
            }
        }
        return r;
    }

    StmtP make(SK kind, AnyVal n)
    {
        auto s = std::make_shared<Stmt>();
        s->kind = kind;
        s->pos = pos(n);
        s->text = std::string(text(n));
        return s;
    }

    StmtP stmt(AnyVal n)
    {
        switch (code_of(n)) {
        case T::EXPLAIN: {
            auto s = make(SK::explain, n);
            for (AnyVal o: items_of(get(n, T::ITEMS))) {
                std::string v = has(o, T::VALUE) ? std::string(text_of(get(o, T::VALUE))) : "true";
                if (v.size() >= 2 && v.front() == '\'') v = string_value(v);
                s->values.push_back(lower(text_of(get(o, T::NAME))) + "=" + lower(v));
            }
            s->query = query(get(n, T::QUERY));
            return s;
        }
        case T::MAINTENANCE: {
            auto s = make(SK::maintenance, n);
            s->object_kind = lower(text_of(get(n, T::OP)));
            if (s->object_kind == "analyse") s->object_kind = "analyze";
            if (has(n, T::NAME)) {
                // REINDEX TABLE | INDEX name: the relation; SCHEMA, DATABASE, SYSTEM: not one.
                const auto k = lower(text_of(get(n, T::VALUE)));
                if (k == "table" || k == "index") {
                    auto [sch, nm] = qname(get(n, T::NAME));
                    s->schemas.push_back(std::move(sch));
                    s->names.push_back(std::move(nm));
                }
            }
            for (AnyVal r: items_of(get(n, T::COLS))) {
                auto [sch, nm] = qname(get(r, T::VALUE));
                s->schemas.push_back(std::move(sch));
                s->names.push_back(std::move(nm));
            }
            return s;
        }
        case T::SET_TRANSACTION: {
            auto s = make(SK::set_transaction, n);
            s->or_replace = has(n, T::OP);
            s->values = txn_modes(get(n, T::ITEMS));
            return s;
        }
        case T::CREATE_TABLE: return create_table(n);
        case T::CREATE_INDEX: {
            auto s = make(SK::create_index, n);
            s->unique = has(n, T::UNIQUE);
            s->if_not_exists = has(n, T::IF_EXISTS);
            if (has(n, T::NAME)) s->name = ident(get(n, T::NAME));
            std::tie(s->table_schema, s->table) = qname(get(n, T::TABLE));
            if (has(n, T::OP)) s->object_kind = lower(text_of(get(n, T::OP)));   // USING method
            for (AnyVal c: items_of(get(n, T::COLS))) s->cols.push_back(ident(get(c, T::NAME)));
            return s;
        }
        case T::CREATE_VIEW: {
            auto s = make(SK::create_view, n);
            s->or_replace = has(n, T::OP);
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->cols = names(get(n, T::COLS));
            s->query = query(get(n, T::QUERY));
            return s;
        }
        case T::DROP: {
            const auto k = lower(text_of(get(n, T::KIND)));
            auto s = make(k == "table" ? SK::drop_table : k == "index" ? SK::drop_index
                          : k == "schema" ? SK::drop_schema : SK::drop_view, n);
            s->if_exists = has(n, T::IF_EXISTS);
            qnames(get(n, T::COLS), *s);
            s->cascade = has(n, T::OP) && lower(text_of(get(n, T::OP))) == "cascade";
            return s;
        }
        case T::ALTER_RENAME: {
            auto s = make(SK::rename, n);
            s->object_kind = lower(text_of(get(n, T::KIND)));
            s->if_exists = has(n, T::IF_EXISTS);
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->target = ident(get(n, T::TARGET));
            return s;
        }
        case T::ALTER_TABLE: {
            auto s = make(SK::alter_table, n);
            s->if_exists = has(n, T::IF_EXISTS);
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            AnyVal a = get(n, T::VALUE);
            switch (code_of(a)) {
                case T::ADD_COLUMN: {
                    s->alter_op = "add";
                    s->column_if = has(a, T::IF_EXISTS);
                    Constraints cs;
                    s->columns.push_back(column(cs, get(a, T::VALUE)));
                    s->unique_keys = std::move(cs.keys);
                    s->key_names = std::move(cs.key_names);
                    s->checks = std::move(cs.checks);
                    s->has_pk = cs.has_pk;
                    s->references = cs.references;
                    break;
                }
                case T::DROP_COLUMN:
                    s->alter_op = "drop";
                    s->column_if = has(a, T::IF_EXISTS);
                    s->column = ident(get(a, T::NAME));
                    s->cascade = has(a, T::OP) && lower(text_of(get(a, T::OP))) == "cascade";
                    break;
                default:
                    s->alter_op = "rename";
                    s->column = ident(get(a, T::NAME));
                    s->target = ident(get(a, T::TARGET));
                    break;
            }
            return s;
        }
        case T::CREATE_SCHEMA: {
            auto s = make(SK::create_schema, n);
            s->if_not_exists = has(n, T::IF_EXISTS);
            s->name = ident(get(n, T::NAME));
            return s;
        }
        case T::SET_VAR: {
            auto s = make(SK::set, n);
            s->name = lower(ident(get(n, T::NAME)));
            for (AnyVal v: items_of(get(n, T::ITEMS))) {
                if (code_of(v) == T::DEFAULT_VALUE) {
                    s->values.clear();
                    break;
                }
                if (code_of(v) == T::LIT_STR) {
                    s->values.push_back(string_value(text_of(get(v, T::VALUE))));
                }
                else if (code_of(v) == T::LIT_INT || code_of(v) == T::LIT_DEC) {
                    s->values.push_back(std::string(text_of(get(v, T::VALUE))));
                }
                else {
                    s->values.push_back(ident(v));
                }
            }
            return s;
        }
        case T::CHECKPOINT: return make(SK::checkpoint, n);
        case T::DECLARE_CURSOR: {
            auto s = make(SK::declare_cursor, n);
            s->name = ident(get(n, T::NAME));
            for (AnyVal o: items_of(get(n, T::ITEMS))) {
                const auto w = lower(text_of(get(o, T::OP)));
                if (w == "binary") s->cursor.binary = true;
                else if (w == "scroll") s->cursor.scroll = 1;
                else if (w == "no") s->cursor.scroll = -1;
            }
            if (has(n, T::OP)) s->cursor.hold = lower(text_of(get(get(n, T::OP), T::OP))) == "with";
            s->query = query(get(n, T::QUERY));
            return s;
        }
        case T::FETCH_CURSOR: {
            auto s = make(SK::fetch, n);
            s->fetch.move = lower(text_of(get(n, T::OP))) == "move";
            s->name = ident(get(n, T::NAME));
            if (has(n, T::VALUE)) {
                AnyVal d = get(n, T::VALUE);
                const std::string w = has(d, T::OP) ? lower(text_of(get(d, T::OP))) : std::string();
                int64_t count = 1;
                if (has(d, T::VALUE)) {
                    AnyVal c = get(d, T::VALUE);
                    const bool neg = code_of(c) == T::FETCH_NEG;
                    const auto digits = text_of(neg ? get(c, T::VALUE) : c);
                    if (std::from_chars(digits.data(), digits.data() + digits.size(), count).ec != std::errc{}) {
                        count = INT64_MAX;   // past int8: PostgreSQL's too (its counts are int8)
                    }
                    if (neg) count = -count;
                }
                if (w.empty()) s->fetch = FetchDef{"forward", count, false, s->fetch.move};   // FETCH n
                else if (w == "all") s->fetch = FetchDef{"forward", 0, true, s->fetch.move};
                else {
                    s->fetch.dir = w;
                    s->fetch.count = has(d, T::VALUE) ? count : 1;
                    s->fetch.all = has(d, T::ALL);
                }
            }
            return s;
        }
        case T::CLOSE_CURSOR: {
            auto s = make(SK::close_cursor, n);
            if (has(n, T::NAME)) s->name = ident(get(n, T::NAME));
            return s;
        }
        case T::PREPARE: {
            auto s = make(SK::prepare, n);
            s->name = ident(get(n, T::NAME));
            if (has(n, T::ITEMS)) {
                for (AnyVal t: items_of(get(n, T::ITEMS))) s->types.push_back(type(t));
            }
            s->inner = stmt(get(n, T::VALUE));
            return s;
        }
        case T::EXECUTE: {
            auto s = make(SK::execute, n);
            s->name = ident(get(n, T::NAME));
            if (has(n, T::ARGS)) s->args = exprs(get(n, T::ARGS));
            return s;
        }
        case T::DEALLOCATE: {
            auto s = make(SK::deallocate, n);
            if (has(n, T::NAME)) s->name = ident(get(n, T::NAME));
            return s;
        }
        case T::SHOW: {
            auto s = make(SK::show, n);
            s->name = lower(ident(get(n, T::NAME)));
            return s;
        }
        case T::INSERT: {
            auto s = make(SK::insert, n);
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            if (has(n, T::ALIAS)) s->alias = ident(get(n, T::ALIAS));
            s->cols = names(get(n, T::COLS));
            if (code_of(get(n, T::QUERY)) == T::DEFAULT_VALUES) {
                // One row of no values: every column its default.
                s->query = std::make_shared<Query>();
                s->query->is_values = true;
                s->query->values.emplace_back();
            }
            else {
                s->query = query(get(n, T::QUERY));
            }
            if (has(n, T::CONFLICT)) s->on_conflict = on_conflict(get(n, T::CONFLICT));
            s->returning = select_items(get(n, T::RETURNING));
            return s;
        }
        case T::UPDATE: {
            auto s = make(SK::update, n);
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            if (has(n, T::ALIAS)) s->alias = ident(get(n, T::ALIAS));
            s->sets = sets(get(n, T::SETS));
            s->where = opt_expr(get(n, T::WHERE));
            s->returning = select_items(get(n, T::RETURNING));
            return s;
        }
        case T::DELETE: {
            auto s = make(SK::delete_, n);
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            if (has(n, T::ALIAS)) s->alias = ident(get(n, T::ALIAS));
            s->where = opt_expr(get(n, T::WHERE));
            s->returning = select_items(get(n, T::RETURNING));
            return s;
        }
        case T::BEGIN: {
            auto s = make(SK::begin, n);
            s->values = txn_modes(get(n, T::ITEMS));
            return s;
        }
        case T::COMMIT: return make(SK::commit, n);
        case T::ROLLBACK: {
            if (!has(n, T::NAME)) return make(SK::rollback, n);
            auto s = make(SK::rollback_to, n);
            s->name = ident(get(n, T::NAME));
            return s;
        }
        case T::SAVEPOINT: case T::RELEASE: {
            auto s = make(code_of(n) == T::SAVEPOINT ? SK::savepoint : SK::release, n);
            s->name = ident(get(n, T::NAME));
            return s;
        }
        case T::TRUNCATE: {
            auto s = make(SK::truncate, n);
            qnames(get(n, T::COLS), *s);
            return s;
        }
        default: {
            auto s = make(SK::select, n);
            s->query = query(n);
            return s;
        }
        }
    }

    std::vector<std::pair<std::string, ExprP>> sets(AnyVal list)
    {
        std::vector<std::pair<std::string, ExprP>> r;
        for (AnyVal i: items_of(list)) r.emplace_back(ident(get(i, T::NAME)), expr(get(i, T::VALUE)));
        return r;
    }

    std::shared_ptr<OnConflict> on_conflict(AnyVal n)
    {
        auto c = std::make_shared<OnConflict>();
        AnyVal t = get(n, T::TARGET);
        if (code_of(t) == T::CONFLICT_COLS) c->cols = names(get(t, T::COLS));
        if (code_of(t) == T::CONFLICT_CONSTRAINT) c->constraint = ident(get(t, T::NAME));
        AnyVal a = get(n, T::VALUE);
        if (code_of(a) == T::DO_UPDATE) {
            c->update = true;
            c->sets = sets(get(a, T::SETS));
            c->where = opt_expr(get(a, T::WHERE));
        }
        return c;
    }

    // A table's keys (the primary first), their names and its checks, in the order
    // written; a CONSTRAINT name names the constraint after it.
    struct Constraints {
        std::vector<std::vector<std::string>> keys;
        std::vector<std::string> key_names;
        std::vector<CheckDef> checks;
        bool has_pk{}, multiple_pk{};
        bool references{};   // a foreign key
        int last{};   // 1: a key (last_key), 2: the last check
        size_t last_key{};

        void key(bool primary, std::vector<std::string> cols, std::string name)
        {
            if (primary) {
                multiple_pk |= has_pk;
                keys.insert(keys.begin(), std::move(cols));
                key_names.insert(key_names.begin(), std::move(name));
                has_pk = true;
                last_key = 0;
            }
            else {
                keys.push_back(std::move(cols));
                key_names.push_back(std::move(name));
                last_key = keys.size() - 1;
            }
            last = 1;
        }
        void check(ExprP e, std::string name)
        {
            checks.push_back(CheckDef{std::move(name), std::move(e)});
            last = 2;
        }
        void name_last(std::string name)
        {
            if (last == 1) key_names[last_key] = std::move(name);
            if (last == 2) checks.back().name = std::move(name);
        }
    };

    void table_constraint(Constraints& cs, AnyVal c)
    {
        switch (code_of(c)) {
        case T::PRIMARY_KEY: cs.key(true, names(get(c, T::COLS)), {}); break;
        case T::UNIQUE_KEY: cs.key(false, names(get(c, T::COLS)), {}); break;
        case T::CHECK: cs.check(expr(get(c, T::VALUE)), {}); break;
        case T::REFERENCES: cs.references = true; break;
        default: break;
        }
    }

    ColumnDef column(Constraints& cs, AnyVal n)
    {
        ColumnDef c;
        c.name = ident(get(n, T::NAME));
        c.type = type(get(n, T::TYPE));
        std::string cname;
        for (AnyVal k: items_of(get(n, T::ITEMS))) {
            const int32_t code = code_of(k);
            if (code == T::NOT_NULL) c.not_null = true;
            if (code == T::PRIMARY_KEY) {
                c.primary = true;
                cs.key(true, {c.name}, std::move(cname));
            }
            if (code == T::UNIQUE_KEY) {
                c.unique = true;
                cs.key(false, {c.name}, std::move(cname));
            }
            if (code == T::DEFAULT_VALUE) c.default_ = expr(get(k, T::VALUE));
            if (code == T::CHECK) cs.check(expr(get(k, T::VALUE)), std::move(cname));
            if (code == T::REFERENCES) cs.references = true;
            if (code == T::CONSTRAINT_NAME) cname = ident(get(k, T::NAME));
            else cname.clear();
        }
        cs.last = 0;
        return c;
    }

    StmtP create_table(AnyVal n)
    {
        auto s = make(SK::create_table, n);
        std::tie(s->schema, s->name) = qname(get(n, T::NAME));
        s->if_not_exists = has(n, T::IF_EXISTS);
        AnyVal body = get(n, T::BODY);
        if (code_of(body) == T::TABLE_AS) {
            s->names = names(get(body, T::COLS));
            s->query = query(get(body, T::QUERY));
            return s;
        }
        Constraints cs;
        for (AnyVal e: items_of(get(body, T::ITEMS))) {
            switch (code_of(e)) {
            case T::COLUMN_DEF: s->columns.push_back(column(cs, e)); break;
            case T::NAMED_CONSTRAINT:
                table_constraint(cs, get(e, T::VALUE));
                cs.name_last(ident(get(e, T::NAME)));
                break;
            default: table_constraint(cs, e); break;
            }
        }
        s->unique_keys = std::move(cs.keys);
        s->key_names = std::move(cs.key_names);
        s->references = cs.references;
        s->checks = std::move(cs.checks);
        s->has_pk = cs.has_pk;
        s->multiple_pk = cs.multiple_pk;
        return s;
    }

    std::string_view src_;
    std::vector<ExprP> qparams_;
};

// The token after `offset` (PostgreSQL names the token where the parse failed,
// the one after the furthest that was consumed); empty at the end.
std::string_view token_at(std::string_view src, size_t offset)
{
    size_t i = offset;
    while (i < src.size()) {
        if (std::isspace(static_cast<unsigned char>(src[i]))) {
            i++;
        }
        else if (src.substr(i, 2) == "--") {
            while (i < src.size() && src[i] != '\n') i++;
        }
        else if (src.substr(i, 2) == "/*") {
            const auto e = src.find("*/", i + 2);
            i = e == std::string_view::npos ? src.size() : e + 2;
        }
        else {
            break;
        }
    }
    if (i >= src.size()) return {};
    size_t j = i;
    auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$' || (c & 0x80); };
    if (word(src[i])) {
        while (j < src.size() && (word(src[j]) || src[j] == '.')) j++;
        // A number's point belongs to it, a name's does not.
        if (!std::isdigit(static_cast<unsigned char>(src[i]))) {
            j = i;
            while (j < src.size() && word(src[j])) j++;
        }
    }
    else if (src[i] == '\'' || src[i] == '"') {
        const char q = src[i];
        j = i + 1;
        while (j < src.size()) {
            if (src[j] == q) {
                if (j + 1 < src.size() && src[j + 1] == q) { j += 2; continue; }
                j++;
                break;
            }
            j++;
        }
    }
    else {
        static constexpr std::string_view two[] = {"<>", "!=", "<=", ">=", "||", "::"};
        j = i + 1;
        for (auto t: two) {
            if (src.substr(i, 2) == t) j = i + 2;
        }
    }
    return src.substr(i, j - i);
}

}

Expected<std::vector<StmtP>> parse_sql(std::string_view source)
{
    sql_grammar::SqlParser p(source);
    auto doc = p.parse_script();
    if (!doc || doc.root().is_null() || !p.at_eof()) {
        const auto last = p.furthest_text();
        const size_t from = last.data() ? size_t(last.data() - source.data()) + last.size() : 0;
        const auto text = token_at(source, from);
        // PostgreSQL's: the message names the token, the position (S1) says where.
        const size_t at = text.empty() ? source.size() : size_t(text.data() - source.data());
        return make_error(ErrorCode::PARSE_ERROR, "syntax error at {} (SQLSTATE 42601 at {})",
                          text.empty() ? std::string("end of input") : std::format("or near \"{}\"", text), at);
    }
    return Lower(source).script(doc.root());
}

}
