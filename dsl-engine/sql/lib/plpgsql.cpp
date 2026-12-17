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

// PL/pgSQL's parser (docs/sql-functions-design.md, 4; F2): pl_gram.y's
// statements over a lexer of SQL's tokens (quotes, dollar quotes, comments);
// an SQL part is the text between its statement's words, as read_sql_construct
// takes it (parentheses counted, nothing else).

#include "plpgsql.hpp"
#include "engine.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <map>
#include <set>

namespace memoria::sql::plpgsql {

const char* kind_name(const Stmt& s) noexcept
{
    switch (s.kind) {
        case Kind::block: return "statement block";
        case Kind::assign: return "assignment";
        case Kind::if_: return "IF";
        case Kind::case_: return "CASE";
        case Kind::loop: return "LOOP";
        case Kind::while_: return "WHILE";
        case Kind::fori: return "FOR with integer loop variable";
        case Kind::fors: return "FOR over SELECT rows";
        case Kind::forc: return "FOR over cursor";
        case Kind::fore: return "FOR over EXECUTE statement";
        case Kind::foreach: return "FOREACH over array";
        case Kind::exit: return "EXIT";
        case Kind::continue_: return "CONTINUE";
        case Kind::return_: return "RETURN";
        case Kind::return_next: return "RETURN NEXT";
        case Kind::return_query: return "RETURN QUERY";
        case Kind::raise: return "RAISE";
        case Kind::assert_: return "ASSERT";
        case Kind::perform: return "PERFORM";
        case Kind::sql: return "SQL statement";
        case Kind::execute: return "EXECUTE";
        case Kind::getdiag: return s.stacked ? "GET STACKED DIAGNOSTICS" : "GET DIAGNOSTICS";
        case Kind::null_: return "NULL";
        case Kind::call: return "CALL";
        case Kind::open: return "OPEN";
        case Kind::fetch: return "FETCH";
        case Kind::move: return "MOVE";
        case Kind::close: return "CLOSE";
        case Kind::commit: return "COMMIT";
        case Kind::rollback: return "ROLLBACK";
    }
    return "?";
}

namespace {

enum class T : uint8_t { ident, number, string, param, op, eof };

struct Tok {
    T t{};
    std::string text;      // an identifier's (lower case unless quoted), an operator's, a string's value
    uint32_t pos{};        // its first byte
    uint32_t end{};        // past its last
    bool quoted{};
};

bool ident_start(char c) { return std::isalpha(uint8_t(c)) || c == '_' || uint8_t(c) >= 0x80; }
bool ident_char(char c) { return std::isalnum(uint8_t(c)) || c == '_' || c == '$' || uint8_t(c) >= 0x80; }
bool op_char(char c) { return std::string_view("+-*/<>=~!@#%^&|`?").find(c) != std::string_view::npos; }

Expected<std::vector<Tok>> lex(std::string_view s)
{
    std::vector<Tok> out;
    size_t i = 0;
    const size_t n = s.size();
    auto err = [&](std::string msg, size_t at) { return sql_error_at("42601", std::move(msg), uint32_t(at)); };
    while (true) {
        // Spaces and comments.
        while (i < n) {
            if (std::isspace(uint8_t(s[i]))) {
                i++;
            }
            else if (s[i] == '-' && i + 1 < n && s[i + 1] == '-') {
                while (i < n && s[i] != '\n') i++;
            }
            else if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
                const size_t at = i;
                int depth = 0;
                while (i < n) {
                    if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') { depth++; i += 2; }
                    else if (s[i] == '*' && i + 1 < n && s[i + 1] == '/') { depth--; i += 2; if (depth == 0) break; }
                    else i++;
                }
                if (depth != 0) return err("unterminated /* comment", at);
            }
            else {
                break;
            }
        }
        Tok t;
        t.pos = uint32_t(i);
        if (i >= n) {
            t.t = T::eof;
            t.end = t.pos;
            out.push_back(std::move(t));
            return out;
        }
        const char c = s[i];
        // E'...': a string with backslash escapes.
        const bool estr = (c == 'e' || c == 'E') && i + 1 < n && s[i + 1] == '\'';
        if (c == '\'' || estr) {
            if (estr) i++;
            const size_t at = i;
            i++;
            std::string v;
            while (true) {
                if (i >= n) return err("unterminated quoted string", at);
                if (s[i] == '\'') {
                    if (i + 1 < n && s[i + 1] == '\'') { v += '\''; i += 2; continue; }
                    i++;
                    break;
                }
                if (estr && s[i] == '\\' && i + 1 < n) {
                    const char e = s[i + 1];
                    v += e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e == 'b' ? '\b' : e == 'f' ? '\f' : e;
                    i += 2;
                    continue;
                }
                v += s[i++];
            }
            t.t = T::string;
            t.text = std::move(v);
        }
        else if (c == '"') {
            const size_t at = i;
            i++;
            std::string v;
            while (true) {
                if (i >= n) return err("unterminated quoted identifier", at);
                if (s[i] == '"') {
                    if (i + 1 < n && s[i + 1] == '"') { v += '"'; i += 2; continue; }
                    i++;
                    break;
                }
                v += s[i++];
            }
            t.t = T::ident;
            t.text = std::move(v);
            t.quoted = true;
        }
        else if (c == '$' && i + 1 < n && std::isdigit(uint8_t(s[i + 1]))) {
            i++;
            while (i < n && std::isdigit(uint8_t(s[i]))) i++;
            t.t = T::param;
            t.text = std::string(s.substr(t.pos, i - t.pos));
        }
        else if (c == '$') {
            // A dollar quote: $tag$ ... $tag$.
            size_t j = i + 1;
            while (j < n && s[j] != '$' && (std::isalnum(uint8_t(s[j])) || s[j] == '_')) j++;
            if (j >= n || s[j] != '$') {
                t.t = T::op;
                t.text = "$";
                i++;
            }
            else {
                const std::string tag(s.substr(i, j - i + 1));
                const size_t e = s.find(tag, j + 1);
                if (e == std::string_view::npos) return err("unterminated dollar-quoted string", i);
                t.t = T::string;
                t.text = std::string(s.substr(j + 1, e - j - 1));
                i = e + tag.size();
            }
        }
        else if (ident_start(c)) {
            while (i < n && ident_char(s[i])) i++;
            t.t = T::ident;
            t.text = std::string(s.substr(t.pos, i - t.pos));
            for (auto& ch: t.text) ch = char(std::tolower(uint8_t(ch)));
        }
        else if (std::isdigit(uint8_t(c)) || (c == '.' && i + 1 < n && std::isdigit(uint8_t(s[i + 1])))) {
            while (i < n && std::isdigit(uint8_t(s[i]))) i++;
            if (i + 1 < n && s[i] == '.' && s[i + 1] != '.') {
                i++;
                while (i < n && std::isdigit(uint8_t(s[i]))) i++;
            }
            if (i < n && (s[i] == 'e' || s[i] == 'E')) {
                size_t j = i + 1;
                if (j < n && (s[j] == '+' || s[j] == '-')) j++;
                if (j < n && std::isdigit(uint8_t(s[j]))) {
                    i = j;
                    while (i < n && std::isdigit(uint8_t(s[i]))) i++;
                }
            }
            t.t = T::number;
            t.text = std::string(s.substr(t.pos, i - t.pos));
        }
        else if (c == ':' ) {
            t.t = T::op;
            if (i + 1 < n && (s[i + 1] == ':' || s[i + 1] == '=')) { t.text = std::string(s.substr(i, 2)); i += 2; }
            else { t.text = ":"; i++; }
        }
        else if (c == '.') {
            t.t = T::op;
            if (i + 1 < n && s[i + 1] == '.') { t.text = ".."; i += 2; }
            else { t.text = "."; i++; }
        }
        else if (op_char(c)) {
            // "<<" and ">>" alone (labels); else an operator's characters together.
            t.t = T::op;
            if ((c == '<' || c == '>') && i + 1 < n && s[i + 1] == c) {
                t.text = std::string(2, c);
                i += 2;
            }
            else {
                size_t j = i;
                while (j < n && op_char(s[j])) {
                    // a comment's start ends it
                    if (j > i && ((s[j] == '-' && j + 1 < n && s[j + 1] == '-') || (s[j] == '/' && j + 1 < n && s[j + 1] == '*'))) break;
                    j++;
                }
                t.text = std::string(s.substr(i, j - i));
                i = j;
            }
        }
        else {
            t.t = T::op;
            t.text = std::string(1, c);
            i++;
        }
        t.end = uint32_t(i);
        out.push_back(std::move(t));
    }
}

struct Parser {
    std::string_view src;
    std::vector<Tok> toks;
    size_t i = 0;
    std::vector<uint32_t> line_starts;
    // The blocks' bound cursors: names, their arguments' names.
    std::vector<std::map<std::string, std::vector<std::string>>> cursors;

    int line_of(uint32_t pos) const
    {
        return int(std::upper_bound(line_starts.begin(), line_starts.end(), pos) - line_starts.begin());
    }

    const Tok& cur() const { return toks[i]; }
    const Tok& at(size_t k) const { return toks[std::min(k, toks.size() - 1)]; }
    bool is_kw(size_t k, std::string_view w) const
    {
        const Tok& t = at(k);
        return t.t == T::ident && !t.quoted && t.text == w;
    }
    bool kw(std::string_view w) const { return is_kw(i, w); }
    bool op(std::string_view o) const { return cur().t == T::op && cur().text == o; }

    Unexpected syntax_at(size_t k) const
    {
        const Tok& t = at(k);
        if (t.t == T::eof) return sql_error_at("42601", "syntax error at end of input", t.pos);
        return sql_error_at("42601", std::format("syntax error at or near \"{}\"", src.substr(t.pos, t.end - t.pos)), t.pos);
    }

    Expected<void> expect_kw(std::string_view w)
    {
        if (!kw(w)) return syntax_at(i);
        i++;
        return {};
    }
    Expected<void> expect_op(std::string_view o)
    {
        if (!op(o)) return syntax_at(i);
        i++;
        return {};
    }

    Text text(size_t from, size_t to) const
    {
        // The source between two tokens (`to` not included), spaces trimmed.
        if (to <= from) return Text{std::string(), at(from).pos};
        const uint32_t b = at(from).pos, e = at(to - 1).end;
        return Text{std::string(src.substr(b, e - b)), b};
    }

    // read_sql_construct: the tokens up to one of the stops at depth 0 (its
    // index); eof: an error naming the first stop.
    template <typename Stop>
    Expected<size_t> until(Stop&& stop, std::string_view expected, std::string_view what = "SQL expression")
    {
        int depth = 0;
        for (size_t k = i;; k++) {
            const Tok& t = at(k);
            if (t.t == T::eof) {
                if (expected.empty()) return syntax_at(k);
                return sql_error_at("42601", std::format("missing \"{}\" at end of {}", expected, what), at(i).pos);
            }
            if (depth == 0 && stop(k)) return k;
            if (t.t == T::op && (t.text == "(" || t.text == "[")) depth++;
            else if (t.t == T::op && (t.text == ")" || t.text == "]")) {
                if (depth == 0) return syntax_at(k);
                depth--;
            }
        }
    }

    Expected<Text> expr_until(std::initializer_list<std::string_view> kws, std::initializer_list<std::string_view> ops,
                              std::string_view expected, std::string_view what = "SQL expression")
    {
        const size_t from = i;
        LOGOS_TRY(size_t k, until([&](size_t j) {
            for (auto w: kws) if (is_kw(j, w)) return true;
            for (auto o: ops) if (at(j).t == T::op && at(j).text == o) return true;
            return false;
        }, expected, what));
        if (k == from) return syntax_at(k);
        i = k;
        return text(from, k);
    }

    // A variable's name: a.b.c
    Expected<Name> name()
    {
        if (cur().t != T::ident && cur().t != T::param) return syntax_at(i);
        Name n{cur().text};
        i++;
        while (op(".") && at(i + 1).t == T::ident) {
            n.push_back(at(i + 1).text);
            i += 2;
        }
        return n;
    }

    // The names' places (the last names()').
    std::vector<uint32_t> names_pos;

    Expected<std::vector<Name>> names()
    {
        std::vector<Name> r;
        names_pos.clear();
        names_pos.push_back(cur().pos);
        LOGOS_TRY(auto n, name());
        r.push_back(std::move(n));
        while (op(",")) {
            i++;
            names_pos.push_back(cur().pos);
            LOGOS_TRY(auto m, name());
            r.push_back(std::move(m));
        }
        return r;
    }

    // Comma-separated expressions up to one of the stops.
    Expected<std::vector<Text>> list_until(std::initializer_list<std::string_view> kws, std::initializer_list<std::string_view> ops)
    {
        std::vector<Text> r;
        while (true) {
            const size_t from = i;
            LOGOS_TRY(size_t k, until([&](size_t j) {
                if (at(j).t == T::op && at(j).text == ",") return true;
                for (auto w: kws) if (is_kw(j, w)) return true;
                for (auto o: ops) if (at(j).t == T::op && at(j).text == o) return true;
                return false;
            }, ""));
            if (k == from) return syntax_at(k);
            r.push_back(text(from, k));
            i = k;
            if (!op(",")) return r;
            i++;
        }
    }

    // A bound cursor's arguments: ( [name := | =>] expr, ... ), or none;
    // pl_gram.y's read_cursor_args checks, with their places.
    Expected<void> cursor_args(Stmt& s)
    {
        const std::vector<std::string>* names = cursor_of(s.cursor);
        if (!names) return {};
        if (names->empty()) {
            if (op("(")) return sql_error_at("42601", std::format("cursor \"{}\" has no arguments", s.cursor), cur().pos);
            return {};
        }
        if (!op("(")) return sql_error_at("42601", std::format("cursor \"{}\" has arguments", s.cursor), cur().pos);
        i++;
        std::vector<bool> given(names->size());
        size_t argpos = 0;   // pl_gram.y: a positional argument is the parameter at its place in the list
        while (true) {
            std::string n;
            size_t slot;
            const uint32_t at_pos = cur().pos;
            if (cur().t == T::ident && at(i + 1).t == T::op && (at(i + 1).text == ":=" || at(i + 1).text == "=>")) {
                n = cur().text;
                auto it = std::ranges::find(*names, n);
                if (it == names->end()) {
                    return sql_error_at("42601", std::format("cursor \"{}\" has no argument named \"{}\"", s.cursor, n), at_pos);
                }
                slot = size_t(it - names->begin());
                i += 2;
            }
            else {
                slot = argpos;
                // (At the comma before it, pl_gram.y's.)
                if (slot >= names->size()) return sql_error_at("42601", std::format("too many arguments for cursor \"{}\"", s.cursor), at(i - 1).pos);
            }
            if (given[slot]) {
                return sql_error_at("42601", std::format("value for parameter \"{}\" of cursor \"{}\" specified more than once",
                                                         (*names)[slot], s.cursor), at_pos);
            }
            given[slot] = true;
            const size_t from = i;
            LOGOS_TRY(size_t k, until([&](size_t j) { return at(j).t == T::op && (at(j).text == "," || at(j).text == ")"); }, ")"));
            if (k == from) return syntax_at(k);
            s.cursor_args.push_back(text(from, k));
            s.cursor_arg_names.push_back(n.empty() ? std::string() : n);
            argpos++;
            i = k;
            if (op(")")) break;
            i++;
        }
        for (bool g: given) {
            if (!g) return sql_error_at("42601", std::format("not enough arguments for cursor \"{}\"", s.cursor), cur().pos);
        }
        i++;
        return {};
    }

    Expected<void> end_semi()
    {
        return expect_op(";");
    }

    // An optional label after END / END LOOP, matching the block's.
    Expected<void> end_label(const std::string& label)
    {
        if (cur().t == T::ident && !op(";")) {
            const Tok& t = cur();
            if (label.empty()) {
                return sql_error_at("42601", std::format("end label \"{}\" specified for unlabeled block", t.text), t.pos);
            }
            if (t.text != label) {
                return sql_error_at("42601", std::format("end label \"{}\" differs from block's label \"{}\"", t.text, label), t.pos);
            }
            i++;
        }
        return {};
    }

    bool at_list_end() const
    {
        return kw("end") || kw("elsif") || kw("elseif") || kw("else") || kw("when") || kw("exception") || cur().t == T::eof;
    }

    Expected<Stmts> stmts()
    {
        Stmts r;
        while (!at_list_end()) {
            LOGOS_TRY(auto s, stmt());
            if (s) r.push_back(std::move(s));
        }
        return r;
    }

    Expected<std::shared_ptr<Block>> block(std::string label, uint32_t pos)
    {
        auto b = std::make_shared<Block>();
        b->label = std::move(label);
        b->line = line_of(pos);
        cursors.emplace_back();
        if (kw("declare")) {
            i++;
            while (!kw("begin")) {
                if (cur().t == T::eof) return syntax_at(i);
                if (kw("declare")) { i++; continue; }
                if (op("<<")) {
                    // A label among the declarations: the block's (pl_gram.y allows it there).
                    return syntax_at(i);
                }
                LOGOS_TRY(auto d, decl());
                b->decls.push_back(std::move(d));
            }
        }
        LOGOS_TRY_VOID(expect_kw("begin"));
        LOGOS_TRY(b->body, stmts());
        if (kw("exception")) {
            b->exception = true;
            i++;
            while (kw("when")) {
                Handler h;
                h.line = line_of(cur().pos);
                i++;
                while (true) {
                    if (kw("sqlstate") && at(i + 1).t == T::string) {
                        const auto& code = at(i + 1).text;
                        if (code.size() != 5 || !std::ranges::all_of(code, [](char c) { return std::isdigit(uint8_t(c)) || std::isupper(uint8_t(c)); })) {
                            return sql_error_at("42601", std::format("invalid SQLSTATE code"), at(i + 1).pos);
                        }
                        h.conditions.push_back("SQLSTATE " + code);
                        i += 2;
                    }
                    else if (cur().t == T::ident) {
                        h.conditions.push_back(cur().text);
                        i++;
                    }
                    else {
                        return syntax_at(i);
                    }
                    if (!kw("or")) break;
                    i++;
                }
                LOGOS_TRY_VOID(expect_kw("then"));
                LOGOS_TRY(h.body, stmts());
                b->handlers.push_back(std::move(h));
            }
            if (b->handlers.empty()) return syntax_at(i);
        }
        LOGOS_TRY_VOID(expect_kw("end"));
        LOGOS_TRY_VOID(end_label(b->label));
        cursors.pop_back();
        return b;
    }

    Expected<Decl> decl()
    {
        Decl d;
        if (cur().t != T::ident) return syntax_at(i);
        d.name = cur().text;
        d.pos = cur().pos;
        d.line = line_of(d.pos);
        i++;
        if (kw("alias")) {
            i++;
            LOGOS_TRY_VOID(expect_kw("for"));
            LOGOS_TRY(auto n, name());
            d.alias = std::move(n);
            LOGOS_TRY_VOID(end_semi());
            return d;
        }
        if (kw("cursor") || kw("scroll") || (kw("no") && is_kw(i + 1, "scroll"))) {
            // A bound cursor (F6): [NO] SCROLL CURSOR [(arg type, ...)] {FOR | IS} query.
            d.cursor = true;
            cursors.back()[d.name];
            d.type = Text{"refcursor", d.pos};
            if (kw("no")) {
                d.cursor_scroll = -1;
                i += 2;
            }
            else if (kw("scroll")) {
                d.cursor_scroll = 1;
                i++;
            }
            LOGOS_TRY_VOID(expect_kw("cursor"));
            if (op("(")) {
                i++;
                while (true) {
                    if (cur().t != T::ident) return syntax_at(i);
                    std::string an = cur().text;
                    i++;
                    const size_t from = i;
                    LOGOS_TRY(size_t k, until([&](size_t j) { return at(j).t == T::op && (at(j).text == "," || at(j).text == ")"); }, ")"));
                    if (k == from) return syntax_at(k);
                    d.cursor_args.emplace_back(std::move(an), text(from, k));
                    i = k;
                    if (op(")")) break;
                    i++;
                }
                i++;
            }
            if (!kw("for") && !kw("is")) return syntax_at(i);
            i++;
            LOGOS_TRY(auto q, expr_until({}, {";"}, ";"));
            d.cursor_query = std::move(q);
            auto& an = cursors.back()[d.name];
            for (const auto& a: d.cursor_args) an.push_back(a.first);
            LOGOS_TRY_VOID(end_semi());
            return d;
        }
        if (kw("constant")) {
            d.constant = true;
            i++;
        }
        {
            const size_t from = i;
            LOGOS_TRY(size_t k, until([&](size_t j) {
                return is_kw(j, "collate") || (is_kw(j, "not") && is_kw(j + 1, "null")) || is_kw(j, "default")
                    || (at(j).t == T::op && (at(j).text == ":=" || at(j).text == "=" || at(j).text == ";"));
            }, ";"));
            if (k == from) return syntax_at(k);
            d.type = text(from, k);
            // pl_comp.c's: a variable of a polymorphic pseudo-type (F7; a.%TYPE is the call's).
            if (k == from + 1 && at(from).t == T::ident && !at(from).quoted) {
                static constexpr std::string_view polys[] = {"anyelement", "anyarray", "anynonarray", "anycompatible",
                                                             "anycompatiblearray", "anycompatiblenonarray", "anyenum", "anyrange"};
                if (std::ranges::find(polys, at(from).text) != std::end(polys)) {
                    return Unexpected(with_context(
                        sql_error("0A000", std::format("variable \"{}\" has pseudo-type {}", d.name, at(from).text)).error(),
                        std::format("compilation of PL/pgSQL function \"{}\" near line {}", CompileMark, line_of(d.pos))));
                }
            }
            i = k;
        }
        if (kw("collate")) {
            i++;
            if (cur().t != T::ident) return syntax_at(i);
            d.collation = cur().text;
            d.collation_pos = cur().pos;
            i++;
        }
        if (kw("not")) {
            d.not_null_pos = cur().pos;
            i += 2;
            d.not_null = true;
        }
        if (kw("default") || op(":=") || op("=")) {
            i++;
            LOGOS_TRY(auto e, expr_until({}, {";"}, ";"));
            d.def = std::move(e);
        }
        else if (d.not_null) {
            return sql_error_at("42601", std::format("variable \"{}\" must have a default value, since it's declared NOT NULL", d.name), d.not_null_pos);
        }
        else if (d.constant) {
            // pl_gram.y: a constant without a default is an error at its use (as PostgreSQL: allowed, NULL).
        }
        LOGOS_TRY_VOID(end_semi());
        return d;
    }

    // Whether the tokens from i are an assignment's target and := or =.
    bool assignment_ahead() const
    {
        size_t k = i;
        if (at(k).t != T::ident && at(k).t != T::param) return false;
        k++;
        while (true) {
            if (at(k).t == T::op && at(k).text == "." && at(k + 1).t == T::ident) {
                k += 2;
                continue;
            }
            if (at(k).t == T::op && at(k).text == "[") {
                int depth = 0;
                for (; at(k).t != T::eof; k++) {
                    if (at(k).t == T::op && at(k).text == "[") depth++;
                    else if (at(k).t == T::op && at(k).text == "]" && --depth == 0) break;
                }
                k++;
                continue;
            }
            break;
        }
        return at(k).t == T::op && (at(k).text == ":=" || at(k).text == "=");
    }

    bool is_cursor(const std::string& n) const { return cursor_of(n) != nullptr; }
    // A bound cursor's arguments' names (the innermost block's of that name).
    const std::vector<std::string>* cursor_of(const std::string& n) const
    {
        for (size_t k = cursors.size(); k-- > 0;) {
            if (auto it = cursors[k].find(n); it != cursors[k].end()) return &it->second;
        }
        return nullptr;
    }

    // An SQL statement with its INTO taken out (make_execsql_stmt).
    Expected<StmtP> sql_stmt(Kind kind)
    {
        auto s = std::make_shared<Stmt>();
        s->kind = kind;
        s->pos = cur().pos;
        s->line = line_of(s->pos);
        const size_t from = i;
        const bool first_insert = kw("insert") || kw("merge") || kw("import");
        s->txn_command = kw("begin") || kw("start") || kw("commit") || kw("rollback") || kw("end") || kw("abort") || kw("savepoint")
                      || kw("release");
        // A BEGIN ATOMIC body's ';' are its own (CREATE FUNCTION's): up to its END
        // (a CASE's END inside it counted).
        int atomic = 0;
        LOGOS_TRY(size_t k, until([&](size_t j) {
            if (is_kw(j, "begin") && is_kw(j + 1, "atomic")) atomic++;
            else if (atomic > 0 && is_kw(j, "case")) atomic++;
            else if (atomic > 0 && is_kw(j, "end")) atomic--;
            return atomic == 0 && at(j).t == T::op && at(j).text == ";";
        }, ";", "SQL statement"));
        // The INTO clause: its tokens blanked in the text.
        std::string sql(src.substr(at(from).pos, at(k).pos - at(from).pos));
        const uint32_t base = at(from).pos;
        for (size_t j = from; j < k; j++) {
            if (!is_kw(j, "into")) continue;
            if (j > from && (is_kw(j - 1, "insert") || is_kw(j - 1, "merge"))) continue;
            if (first_insert && is_kw(from, "import")) continue;
            if (s->has_into) return sql_error_at("42601", "INTO specified more than once", at(j).pos);
            s->has_into = true;
            const size_t save = i;
            i = j + 1;
            if (kw("strict")) {
                s->strict = true;
                i++;
            }
            LOGOS_TRY(s->into, names());
            s->target_pos = names_pos;
            const size_t e = i;
            i = save;
            for (uint32_t b = at(j).pos; b < at(e - 1).end; b++) sql[b - base] = ' ';
            j = e - 1;
        }
        while (!sql.empty() && std::isspace(uint8_t(sql.back()))) sql.pop_back();
        s->query = Text{std::move(sql), base};
        i = k + 1;
        return s;
    }

    Expected<StmtP> stmt()
    {
        if (op(";")) {
            // An empty statement: pl_gram.y has none.
            return syntax_at(i);
        }
        std::string label;
        if (op("<<")) {
            if (at(i + 1).t != T::ident || !(at(i + 2).t == T::op && at(i + 2).text == ">>")) return syntax_at(i + 1);
            label = at(i + 1).text;
            i += 3;
        }
        const uint32_t pos = cur().pos;
        auto s = std::make_shared<Stmt>();
        s->pos = pos;
        s->line = line_of(pos);
        s->label = label;
        // An unreserved keyword followed by := is a variable's assignment (pl_scanner.c's lookahead).
        static constexpr std::string_view reserved[] = {"all", "begin", "by", "case", "declare", "else", "end", "for", "foreach",
                                                        "from", "if", "in", "into", "loop", "not", "null", "or", "then", "to",
                                                        "using", "when", "while"};
        const bool keyword_var = cur().t == T::ident && at(i + 1).t == T::op && at(i + 1).text == ":="
                              && std::ranges::none_of(reserved, [&](std::string_view w) { return kw(w); });
        if (label.empty() && keyword_var && !kw("return")) {
            s->kind = Kind::assign;
            const size_t from = i;
            s->target = {cur().text};
            i += 2;
            LOGOS_TRY(auto e, expr_until({}, {";"}, ";"));
            s->expr = std::move(e);
            s->assign_text = text(from, i).sql;
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        if (kw("begin") || kw("declare")) {
            s->kind = Kind::block;
            LOGOS_TRY(auto b, block(label, pos));
            s->block = std::move(b);
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        if (!label.empty() && !(kw("loop") || kw("while") || kw("for") || kw("foreach"))) return syntax_at(i);
        if (kw("if")) {
            s->kind = Kind::if_;
            i++;
            while (true) {
                LOGOS_TRY(auto c, expr_until({"then"}, {}, "THEN"));
                s->conds.push_back(std::move(c));
                i++;
                LOGOS_TRY(auto b, stmts());
                s->branches.push_back(std::move(b));
                if (kw("elsif") || kw("elseif")) {
                    i++;
                    continue;
                }
                break;
            }
            if (kw("else")) {
                i++;
                s->has_else = true;
                LOGOS_TRY(s->else_, stmts());
            }
            LOGOS_TRY_VOID(expect_kw("end"));
            LOGOS_TRY_VOID(expect_kw("if"));
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        if (kw("case")) {
            s->kind = Kind::case_;
            i++;
            if (!kw("when")) {
                LOGOS_TRY(auto e, expr_until({"when"}, {}, "WHEN"));
                s->expr = std::move(e);
            }
            while (kw("when")) {
                i++;
                LOGOS_TRY(auto c, expr_until({"then"}, {}, "THEN"));
                s->conds.push_back(std::move(c));
                i++;
                LOGOS_TRY(auto b, stmts());
                s->branches.push_back(std::move(b));
            }
            if (s->conds.empty()) return syntax_at(i);
            if (kw("else")) {
                i++;
                s->has_else = true;
                LOGOS_TRY(s->else_, stmts());
            }
            LOGOS_TRY_VOID(expect_kw("end"));
            LOGOS_TRY_VOID(expect_kw("case"));
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        auto loop_body = [&]() -> Expected<void> {
            LOGOS_TRY_VOID(expect_kw("loop"));
            LOGOS_TRY(s->body, stmts());
            LOGOS_TRY_VOID(expect_kw("end"));
            LOGOS_TRY_VOID(expect_kw("loop"));
            LOGOS_TRY_VOID(end_label(label));
            return end_semi();
        };
        if (kw("loop")) {
            s->kind = Kind::loop;
            LOGOS_TRY_VOID(loop_body());
            return s;
        }
        if (kw("while")) {
            s->kind = Kind::while_;
            i++;
            LOGOS_TRY(auto c, expr_until({"loop"}, {}, "LOOP"));
            s->expr = std::move(c);
            LOGOS_TRY_VOID(loop_body());
            return s;
        }
        if (kw("for")) {
            i++;
            LOGOS_TRY(s->vars, names());
            s->target_pos = names_pos;
            LOGOS_TRY_VOID(expect_kw("in"));
            if (kw("execute")) {
                s->kind = Kind::fore;
                i++;
                LOGOS_TRY(auto e, expr_until({"using", "loop"}, {}, "LOOP"));
                s->expr = std::move(e);
                if (kw("using")) {
                    i++;
                    LOGOS_TRY(s->using_, list_until({"loop"}, {}));
                }
                LOGOS_TRY_VOID(loop_body());
                return s;
            }
            if (kw("reverse")) {
                s->reverse = true;
                i++;
            }
            // An integer loop: ".." at depth 0 before LOOP.
            bool range = s->reverse;
            if (!range) {
                int depth = 0;
                for (size_t k = i; at(k).t != T::eof; k++) {
                    const Tok& t = at(k);
                    if (t.t == T::op && (t.text == "(" || t.text == "[")) depth++;
                    else if (t.t == T::op && (t.text == ")" || t.text == "]")) depth--;
                    else if (depth == 0 && t.t == T::op && t.text == "..") { range = true; break; }
                    else if (depth == 0 && is_kw(k, "loop")) break;
                }
            }
            if (range) {
                s->kind = Kind::fori;
                if (s->vars.size() != 1 || s->vars[0].size() != 1) {
                    return sql_error_at("42601", "integer FOR loop must have only one target variable", pos);
                }
                LOGOS_TRY(auto lo, expr_until({}, {".."}, ".."));
                s->lo = std::move(lo);
                i++;
                LOGOS_TRY(auto hi, expr_until({"by", "loop"}, {}, "LOOP"));
                s->hi = std::move(hi);
                if (kw("by")) {
                    i++;
                    LOGOS_TRY(auto by, expr_until({"loop"}, {}, "LOOP"));
                    s->by = std::move(by);
                }
                LOGOS_TRY_VOID(loop_body());
                return s;
            }
            if (cur().t == T::ident && is_cursor(cur().text) && (is_kw(i + 1, "loop") || (at(i + 1).t == T::op && at(i + 1).text == "("))) {
                s->kind = Kind::forc;
                s->cursor = cur().text;
                s->cursor_pos = cur().pos;
                i++;
                LOGOS_TRY_VOID(cursor_args(*s));
                LOGOS_TRY_VOID(loop_body());
                return s;
            }
            if (cur().t == T::ident && !cur().quoted && is_kw(i + 1, "loop")) {
                // A refcursor's name alone (pl_gram.y: only a bound cursor runs a loop).
                return sql_error_at("42601", "cursor FOR loop must use a bound cursor variable", cur().pos);
            }
            s->kind = Kind::fors;
            LOGOS_TRY(auto q, expr_until({"loop"}, {}, "LOOP"));
            s->query = std::move(q);
            LOGOS_TRY_VOID(loop_body());
            return s;
        }
        if (kw("foreach")) {
            s->kind = Kind::foreach;
            i++;
            LOGOS_TRY(s->vars, names());
            s->target_pos = names_pos;
            if (kw("slice")) {
                i++;
                if (cur().t != T::number) return syntax_at(i);
                s->slice = std::atoi(cur().text.c_str());
                i++;
            }
            LOGOS_TRY_VOID(expect_kw("in"));
            LOGOS_TRY_VOID(expect_kw("array"));
            LOGOS_TRY(auto e, expr_until({"loop"}, {}, "LOOP"));
            s->expr = std::move(e);
            LOGOS_TRY_VOID(loop_body());
            return s;
        }
        if (kw("exit") || kw("continue")) {
            s->kind = kw("exit") ? Kind::exit : Kind::continue_;
            i++;
            if (cur().t == T::ident && !kw("when")) {
                s->label = cur().text;
                s->label_pos = cur().pos;
                i++;
            }
            if (kw("when")) {
                i++;
                LOGOS_TRY(auto c, expr_until({}, {";"}, ";"));
                s->expr = std::move(c);
            }
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        if (kw("return")) {
            i++;
            if (kw("next")) {
                s->kind = Kind::return_next;
                i++;
                if (!op(";")) {
                    LOGOS_TRY(auto e, expr_until({}, {";"}, ";"));
                    s->expr = std::move(e);
                }
                LOGOS_TRY_VOID(end_semi());
                return s;
            }
            if (kw("query")) {
                s->kind = Kind::return_query;
                i++;
                if (kw("execute")) {
                    s->dynamic = true;
                    i++;
                    LOGOS_TRY(auto e, expr_until({"using"}, {";"}, ";"));
                    s->expr = std::move(e);
                    if (kw("using")) {
                        i++;
                        LOGOS_TRY(s->using_, list_until({}, {";"}));
                    }
                }
                else {
                    LOGOS_TRY(auto q, expr_until({}, {";"}, ";", "SQL statement"));
                    s->query = std::move(q);
                }
                LOGOS_TRY_VOID(end_semi());
                return s;
            }
            s->kind = Kind::return_;
            if (!op(";")) {
                LOGOS_TRY(auto e, expr_until({}, {";"}, ";"));
                s->expr = std::move(e);
            }
            else {
                s->expr.pos = cur().pos;   // "missing expression at or near ;"
            }
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        if (kw("raise")) {
            s->kind = Kind::raise;
            i++;
            static constexpr std::string_view levels[] = {"debug", "log", "info", "notice", "warning", "exception"};
            for (auto l: levels) {
                if (kw(l)) {
                    s->level = std::string(l);
                    i++;
                    break;
                }
            }
            if (s->level.empty()) s->level = "exception";
            if (cur().t == T::string) {
                s->format = cur().text;
                const uint32_t fpos = cur().pos;
                i++;
                if (op(",")) {
                    i++;
                    LOGOS_TRY(s->params, list_until({"using"}, {";"}));
                }
                // pl_gram.y: the placeholders against the parameters.
                size_t holes = 0;
                for (size_t k = 0; k < s->format->size(); k++) {
                    if ((*s->format)[k] != '%') continue;
                    if (k + 1 < s->format->size() && (*s->format)[k + 1] == '%') { k++; continue; }
                    holes++;
                }
                // pl_gram.y's: no position, the compilation's CONTEXT (the
                // function's name put in by the caller: CompileMark).
                if (holes != s->params.size()) {
                    return Unexpected(with_context(
                        sql_error("42601", holes > s->params.size() ? "too few parameters specified for RAISE" : "too many parameters specified for RAISE").error(),
                        std::format("compilation of PL/pgSQL function \"{}\" near line {}", CompileMark, line_of(fpos))));
                }
            }
            else if (kw("sqlstate") && at(i + 1).t == T::string) {
                s->condition = "SQLSTATE " + at(i + 1).text;
                i += 2;
            }
            else if (cur().t == T::ident && !kw("using")) {
                s->condition = cur().text;
                i++;
            }
            if (kw("using")) {
                i++;
                while (true) {
                    if (cur().t != T::ident) return syntax_at(i);
                    RaiseOption o;
                    o.name = cur().text;
                    static constexpr std::string_view opts[] = {"errcode", "message", "detail", "hint", "column",
                                                                "constraint", "datatype", "table", "schema"};
                    if (std::ranges::find(opts, o.name) == std::end(opts)) {
                        return sql_error_at("42601", std::format("unrecognized RAISE statement option \"{}\"", o.name), cur().pos);
                    }
                    i++;
                    if (!op("=") && !op(":=")) return syntax_at(i);
                    i++;
                    const size_t from = i;
                    LOGOS_TRY(size_t k, until([&](size_t j) { return at(j).t == T::op && (at(j).text == "," || at(j).text == ";"); }, ";"));
                    if (k == from) return syntax_at(k);
                    o.value = text(from, k);
                    i = k;
                    s->options.push_back(std::move(o));
                    if (!op(",")) break;
                    i++;
                }
            }
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        if (kw("assert")) {
            s->kind = Kind::assert_;
            i++;
            LOGOS_TRY(auto c, expr_until({}, {",", ";"}, ";"));
            s->expr = std::move(c);
            if (op(",")) {
                i++;
                LOGOS_TRY(auto m, expr_until({}, {";"}, ";"));
                s->message = std::move(m);
            }
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        if (kw("perform")) {
            // PERFORM q: SELECT q, its rows dropped.
            i++;
            LOGOS_TRY(auto r, sql_stmt(Kind::perform));
            auto p = std::make_shared<Stmt>(*r);
            p->pos = pos;
            p->line = line_of(pos);
            p->query.sql = "SELECT " + p->query.sql;
            p->query.pos -= 7;   // the text's places: "SELECT " before the body's
            return p;
        }
        if (kw("execute")) {
            s->kind = Kind::execute;
            i++;
            LOGOS_TRY(auto e, expr_until({"into", "using"}, {";"}, ";"));
            s->expr = std::move(e);
            while (kw("into") || kw("using")) {
                if (kw("into")) {
                    if (s->has_into) return sql_error_at("42601", "INTO specified more than once", cur().pos);
                    s->has_into = true;
                    i++;
                    if (kw("strict")) {
                        s->strict = true;
                        i++;
                    }
                    LOGOS_TRY(s->into, names());
                    s->target_pos = names_pos;
                }
                else {
                    i++;
                    LOGOS_TRY(s->using_, list_until({"into"}, {";"}));
                }
            }
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        if (kw("get") && (is_kw(i + 1, "diagnostics") || is_kw(i + 1, "current") || is_kw(i + 1, "stacked"))) {
            s->kind = Kind::getdiag;
            i++;
            if (kw("stacked")) { s->stacked = true; i++; }
            else if (kw("current")) i++;
            LOGOS_TRY_VOID(expect_kw("diagnostics"));
            while (true) {
                s->target_pos.push_back(cur().pos);
                LOGOS_TRY(auto t, name());
                if (!op("=") && !op(":=")) return syntax_at(i);
                i++;
                if (cur().t != T::ident) return syntax_at(i);
                std::string item = cur().text;
                i++;
                while (cur().t == T::ident && !op(",")) {   // PG_EXCEPTION_DETAIL etc. are one word; RETURNED_SQLSTATE
                    break;
                }
                s->diag.emplace_back(std::move(t), std::move(item));
                if (!op(",")) break;
                i++;
            }
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        if (kw("null")) {
            s->kind = Kind::null_;
            i++;
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        if (kw("open") || kw("fetch") || kw("move") || kw("close")) {
            // Cursors (F6), pl_gram.y's.
            s->kind = kw("open") ? Kind::open : kw("fetch") ? Kind::fetch : kw("move") ? Kind::move : Kind::close;
            i++;
            if (s->kind == Kind::open || s->kind == Kind::close) {
                if (cur().t != T::ident) return syntax_at(i);
                s->cursor = cur().text;
                s->cursor_pos = cur().pos;
                i++;
                if (s->kind == Kind::close) {
                    LOGOS_TRY_VOID(end_semi());
                    return s;
                }
                if (kw("no") && is_kw(i + 1, "scroll")) {
                    s->scroll = -1;
                    i += 2;
                }
                else if (kw("scroll")) {
                    s->scroll = 1;
                    i++;
                }
                if (is_cursor(s->cursor) && kw("for")) return syntax_at(i);
                if (!is_cursor(s->cursor) && !kw("for")) return syntax_at(i);
                if (kw("for")) {
                    i++;
                    if (kw("execute")) {
                        i++;
                        s->dynamic = true;
                        LOGOS_TRY(auto e, expr_until({"using"}, {";"}, ";"));
                        s->expr = std::move(e);
                        if (kw("using")) {
                            i++;
                            LOGOS_TRY(s->using_, list_until({}, {";"}));
                        }
                    }
                    else {
                        LOGOS_TRY(auto q, expr_until({}, {";"}, ";"));
                        s->query = std::move(q);
                    }
                }
                else {
                    LOGOS_TRY_VOID(cursor_args(*s));
                }
                LOGOS_TRY_VOID(end_semi());
                return s;
            }
            // FETCH [direction {FROM | IN}] cursor INTO target; MOVE [direction {FROM | IN}] cursor.
            const bool fetch = s->kind == Kind::fetch;
            LOGOS_TRY(size_t k, until([&](size_t j) { return (fetch && is_kw(j, "into")) || (at(j).t == T::op && at(j).text == ";"); },
                                      fetch ? "INTO" : ";"));
            if (k == i || at(k - 1).t != T::ident) return syntax_at(k);
            s->cursor = at(k - 1).text;
            s->cursor_pos = at(k - 1).pos;
            size_t end = k - 1;   // the direction's tokens: i .. end
            if (end > i) {
                if (!is_kw(end - 1, "from") && !is_kw(end - 1, "in")) return syntax_at(end - 1);
                end--;
            }
            s->direction = "next";
            if (end > i) {
                const std::string w = at(i).t == T::ident && !at(i).quoted ? at(i).text : std::string();
                if (w == "next" || w == "prior" || w == "first" || w == "last") {
                    if (end != i + 1) return syntax_at(i + 1);
                    s->direction = w;
                }
                else if (w == "absolute" || w == "relative") {
                    if (end == i + 1) return syntax_at(end);
                    s->direction = w;
                    s->count = text(i + 1, end);
                }
                else if (w == "forward" || w == "backward") {
                    s->direction = w;
                    if (end == i + 2 && is_kw(i + 1, "all")) s->count_all = true;
                    else if (end > i + 1) s->count = text(i + 1, end);
                }
                else {
                    s->direction = "forward";
                    s->count = text(i, end);
                }
            }
            // pl_gram.y: FORWARD n, BACKWARD n, ALL and a bare count move over rows.
            if (fetch && (s->count_all || ((s->direction == "forward" || s->direction == "backward") && !s->count.empty()))) {
                return sql_error_at("42601", "FETCH statement cannot return multiple rows", pos);
            }
            i = k;
            if (fetch) {
                i++;
                s->has_into = true;
                LOGOS_TRY(s->into, names());
                s->target_pos = names_pos;
            }
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        if ((kw("commit") || kw("rollback")) && (at(i + 1).t == T::op && at(i + 1).text == ";" || is_kw(i + 1, "and"))) {
            s->kind = kw("commit") ? Kind::commit : Kind::rollback;
            LOGOS_TRY(size_t k, until([&](size_t j) { return at(j).t == T::op && at(j).text == ";"; }, ";"));
            s->query = text(i, k);
            i = k + 1;
            return s;
        }
        if (kw("call") || kw("do")) {
            LOGOS_TRY(auto r, sql_stmt(Kind::call));
            return r;
        }
        if (assignment_ahead()) {
            s->kind = Kind::assign;
            const size_t from = i;
            if (cur().t == T::param) {
                s->target = {cur().text};
                i++;
            }
            else {
                s->target = {cur().text};
                i++;
            }
            while (true) {
                if (op(".") && at(i + 1).t == T::ident) {
                    s->target.push_back(at(i + 1).text);
                    i += 2;
                    continue;
                }
                if (op("[")) {
                    i++;
                    LOGOS_TRY(auto sub, expr_until({}, {"]", ":"}, "]"));
                    s->subscripts.push_back(std::move(sub));
                    Text hi;
                    if (op(":")) {
                        i++;
                        LOGOS_TRY(hi, expr_until({}, {"]"}, "]"));
                    }
                    s->uppers.push_back(std::move(hi));
                    i++;
                    continue;
                }
                break;
            }
            i++;   // := or =
            LOGOS_TRY(auto e, expr_until({}, {";"}, ";"));
            s->expr = std::move(e);
            s->assign_text = text(from, i).sql;
            LOGOS_TRY_VOID(end_semi());
            return s;
        }
        if (cur().t != T::ident) return syntax_at(i);
        return sql_stmt(Kind::sql);
    }
};

}

namespace {

void texts_of(const Stmts& ss, const std::function<void (const Text&, bool)>& fn);

void texts_of_block(const Block& b, const std::function<void (const Text&, bool)>& fn)
{
    for (const auto& d: b.decls) {
        if (d.def) fn(*d.def, true);
    }
    texts_of(b.body, fn);
    for (const auto& h: b.handlers) texts_of(h.body, fn);
}

void texts_of(const Stmts& ss, const std::function<void (const Text&, bool)>& fn)
{
    for (const auto& sp: ss) {
        const Stmt& s = *sp;
        auto e = [&](const Text& t) { if (!t.empty()) fn(t, true); };
        auto q = [&](const Text& t) { if (!t.empty()) fn(t, false); };
        switch (s.kind) {
            case Kind::block: texts_of_block(*s.block, fn); break;
            case Kind::case_:
                e(s.expr);   // its WHENs' lists are checked as the operand's comparison when run
                break;
            case Kind::sql: case Kind::perform: case Kind::call: q(s.query); break;
            case Kind::fors: case Kind::return_query: q(s.query); e(s.expr); break;
            case Kind::open: case Kind::fetch: case Kind::move: case Kind::close: case Kind::commit: case Kind::rollback:
            case Kind::forc:
                break;
            default:
                e(s.expr);
                break;
        }
        if (s.kind != Kind::case_) {
            for (const auto& c: s.conds) e(c);
        }
        for (const auto& t: s.subscripts) e(t);
        for (const auto& t: s.uppers) {
            if (!t.sql.empty()) e(t);
        }
        e(s.lo);
        e(s.hi);
        e(s.by);
        for (const auto& t: s.using_) e(t);
        for (const auto& t: s.params) e(t);
        for (const auto& o: s.options) e(o.value);
        if (s.message) e(*s.message);
        for (const auto& b: s.branches) texts_of(b, fn);
        texts_of(s.else_, fn);
        texts_of(s.body, fn);
    }
}

}

namespace {

// pl_gram.y's checks of EXIT and CONTINUE against the labels around them.
struct LabelScope {
    std::string label;
    bool loop;
    std::vector<std::pair<std::string, bool>> vars;   // a block's declared: name, CONSTANT
};

// check_assignable: a CONSTANT variable is no target.
Expected<void> check_target(const Name& n, uint32_t pos, const std::vector<LabelScope>& sc)
{
    for (size_t k = sc.size(); k-- > 0;) {
        for (size_t v = sc[k].vars.size(); v-- > 0;) {
            const auto& [name, constant] = sc[k].vars[v];
            const bool hit = (n.size() >= 1 && n[0] == name) || (n.size() >= 2 && n[0] == sc[k].label && n[1] == name);
            if (!hit) continue;
            if (constant) return sql_error_at("22005", std::format("variable \"{}\" is declared CONSTANT", name), pos);
            return {};
        }
    }
    return {};
}

Expected<void> check_exits(const Stmts& ss, std::vector<LabelScope>& sc);

Expected<void> check_exits_block(const Block& b, std::vector<LabelScope>& sc)
{
    sc.push_back({b.label, false, {}});
    for (const auto& d: b.decls) sc.back().vars.emplace_back(d.name, d.constant);
    LOGOS_TRY_VOID(check_exits(b.body, sc));
    for (const auto& h: b.handlers) {
        LOGOS_TRY_VOID(check_exits(h.body, sc));
    }
    sc.pop_back();
    return {};
}

Expected<void> check_exits(const Stmts& ss, std::vector<LabelScope>& sc)
{
    for (const auto& sp: ss) {
        const Stmt& s = *sp;
        switch (s.kind) {
            case Kind::block: {
                LOGOS_TRY_VOID(check_exits_block(*s.block, sc));
                break;
            }
            case Kind::loop: case Kind::while_: case Kind::fori: case Kind::fors: case Kind::fore: case Kind::forc:
            case Kind::foreach: {
                for (size_t t = 0; t < s.vars.size() && s.kind != Kind::fori; t++) {
                    LOGOS_TRY_VOID(check_target(s.vars[t], t < s.target_pos.size() ? s.target_pos[t] : s.pos, sc));
                }
                sc.push_back({s.label, true, {}});
                // FOR i IN a..b: i a new variable of the loop.
                if (s.kind == Kind::fori && !s.vars.empty()) sc.back().vars.emplace_back(s.vars[0][0], false);
                LOGOS_TRY_VOID(check_exits(s.body, sc));
                sc.pop_back();
                break;
            }
            case Kind::exit: case Kind::continue_: {
                const bool cont = s.kind == Kind::continue_;
                if (s.label.empty()) {
                    if (!std::ranges::any_of(sc, [](const auto& l) { return l.loop; })) {
                        return sql_error_at("42601", cont ? "CONTINUE cannot be used outside a loop"
                                                          : "EXIT cannot be used outside a loop, unless it has a label", s.pos);
                    }
                    break;
                }
                auto it = std::find_if(sc.rbegin(), sc.rend(), [&](const auto& l) { return l.label == s.label; });
                if (it == sc.rend()) {
                    return sql_error_at("42601", std::format("there is no label \"{}\" attached to any block or loop enclosing this statement", s.label), s.label_pos);
                }
                if (cont && !it->loop) {
                    return sql_error_at("42601", std::format("block label \"{}\" cannot be used in CONTINUE", s.label), s.label_pos);
                }
                break;
            }
            case Kind::assign: {
                LOGOS_TRY_VOID(check_target(s.target, s.pos, sc));
                break;
            }
            default: break;
        }
        for (size_t t = 0; t < s.into.size(); t++) {
            LOGOS_TRY_VOID(check_target(s.into[t], t < s.target_pos.size() ? s.target_pos[t] : s.pos, sc));
        }
        for (size_t t = 0; t < s.diag.size(); t++) {
            LOGOS_TRY_VOID(check_target(s.diag[t].first, t < s.target_pos.size() ? s.target_pos[t] : s.pos, sc));
        }
        for (const auto& b: s.branches) {
            LOGOS_TRY_VOID(check_exits(b, sc));
        }
        LOGOS_TRY_VOID(check_exits(s.else_, sc));
        if (s.kind != Kind::loop && s.kind != Kind::while_ && s.kind != Kind::fori && s.kind != Kind::fors && s.kind != Kind::fore
            && s.kind != Kind::forc && s.kind != Kind::foreach) {
            LOGOS_TRY_VOID(check_exits(s.body, sc));
        }
    }
    return {};
}

}

namespace {
void stmts_of(const Stmts& ss, const std::function<void (const Stmt&)>& fn)
{
    for (const auto& sp: ss) {
        fn(*sp);
        if (sp->block) {
            stmts_of(sp->block->body, fn);
            for (const auto& h: sp->block->handlers) stmts_of(h.body, fn);
        }
        for (const auto& b: sp->branches) stmts_of(b, fn);
        stmts_of(sp->else_, fn);
        stmts_of(sp->body, fn);
    }
}
}

void for_each_stmt(const Function& f, const std::function<void (const Stmt&)>& fn)
{
    stmts_of(f.block->body, fn);
    for (const auto& h: f.block->handlers) stmts_of(h.body, fn);
}

void for_each_text(const Function& f, const std::function<void (const Text&, bool)>& fn)
{
    texts_of_block(*f.block, fn);
}

Expected<std::shared_ptr<const Function>> parse(std::string_view body)
{
    LOGOS_TRY(auto toks, lex(body));
    Parser p{body, std::move(toks)};
    p.line_starts.push_back(0);
    for (size_t k = 0; k < body.size(); k++) {
        if (body[k] == '\n') p.line_starts.push_back(uint32_t(k + 1));
    }
    auto f = std::make_shared<Function>();
    // #option lines.
    while (p.op("#")) {
        p.i++;
        if (p.kw("variable_conflict")) {
            p.i++;
            if (!(p.kw("error") || p.kw("use_variable") || p.kw("use_column"))) return p.syntax_at(p.i);
            f->variable_conflict = p.cur().text;
            p.i++;
        }
        else if (p.kw("print_strict_params")) {
            p.i++;
            if (!(p.kw("on") || p.kw("off"))) return p.syntax_at(p.i);
            f->print_strict_params = p.kw("on");
            p.i++;
        }
        else if (p.kw("option")) {
            p.i++;
            if (!p.kw("dump")) return p.syntax_at(p.i);
            p.i++;
        }
        else {
            return p.syntax_at(p.i);
        }
    }
    std::string label;
    if (p.op("<<")) {
        if (p.at(p.i + 1).t != T::ident || !(p.at(p.i + 2).t == T::op && p.at(p.i + 2).text == ">>")) return p.syntax_at(p.i + 1);
        label = p.at(p.i + 1).text;
        p.i += 3;
    }
    if (!p.kw("begin") && !p.kw("declare")) return p.syntax_at(p.i);
    LOGOS_TRY(auto b, p.block(label, p.cur().pos));
    // The block's end: an optional ';', nothing after it.
    if (p.op(";")) p.i++;
    if (p.cur().t != T::eof) return p.syntax_at(p.i);
    f->block = std::move(b);
    f->lines = int(p.line_starts.size());
    std::vector<LabelScope> sc;
    LOGOS_TRY_VOID(check_exits_block(*f->block, sc));
    return f;
}

}
