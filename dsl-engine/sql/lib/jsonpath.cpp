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

// jsonpath's input and output (docs/sql-json-design.md, J3.1). The parse is
// grammars/jsonpath.peg's; this reads its tree into the value (jsonpath.hpp's nodes)
// and gives PostgreSQL's errors. Where a parse fails, PostgreSQL's scanner
// (jsonpath_scan.l) is followed token by token up to the failing one, so that its
// lexical errors come first and a syntax error names the token flex's yytext holds.

#include "jsonpath.hpp"

#include "engine.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/json.hpp>
#include <memoria/sql/numeric.hpp>
#include <memoria/sql/text_pool.hpp>

#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jsonb_writ.hpp"

#if defined(LOGOS_WRIT_ORDERED_MAP) && defined(LOGOS_WRIT_VARIABLE_USER_DATATYPES)

#include "jsonpath_parser.hpp"
#include "tom_read.hpp"

namespace memoria::sql {

namespace {

using namespace jsonpath;
namespace lw = logos::writ;
namespace T = jsonpath_grammar::jsonpath_ast;
using jsonb_writ::Writer;
using tom::get;

// ---- PostgreSQL's scanner, as far as its errors go

// A scanner's error: the whole message.
struct LexError {
    std::string state;
    std::string message;
    std::string detail;

    Unexpected error() const
    {
        return detail.empty() ? sql_error(state, message) : sql_error_detail_hint(state, message, detail, {});
    }
};

// jsonpath_yyerror's: yytext, or the end of the input (nullopt).
LexError syntax(std::string_view message, std::optional<std::string_view> yytext)
{
    if (!yytext) return LexError{"42601", std::format("{} at end of jsonpath input", message), {}};
    return LexError{"42601", std::format("{} at or near \"{}\" of jsonpath input", message, *yytext), {}};
}

// The grammar's (42601) and the scanner's surrogates (22P02).
LexError invalid(std::string_view detail, std::string_view state = "22P02")
{
    return LexError{std::string(state), "invalid input syntax for type jsonpath", std::string(detail)};
}

bool is_special(char c) noexcept
{
    return c != 0 && std::strchr("?%$.[]{}()|&!=<>@#,*:-+/", c) != nullptr;
}

bool is_blank(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

// flex's {other}: not special, blank, a backslash or a quote.
bool is_other(char c) noexcept
{
    return c != 0 && !is_special(c) && !is_blank(c) && c != '\\' && c != '"';
}

bool is_hex(char c) noexcept
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int hex_value(char c) noexcept
{
    return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
}

void put_utf8(std::string& out, uint32_t cp)
{
    if (cp < 0x80) {
        out += char(cp);
    }
    else if (cp < 0x800) {
        out += char(0xC0 | (cp >> 6));
        out += char(0x80 | (cp & 0x3F));
    }
    else if (cp < 0x10000) {
        out += char(0xE0 | (cp >> 12));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
    }
    else {
        out += char(0xF0 | (cp >> 18));
        out += char(0x80 | ((cp >> 12) & 0x3F));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
    }
}

// addUnicodeChar's.
std::optional<LexError> add_char(std::string& out, uint32_t cp)
{
    if (cp == 0) return LexError{"22P05", "unsupported Unicode escape sequence", "\\u0000 cannot be converted to text."};
    if (cp > 0x10FFFF) return LexError{"22P05", std::format("invalid Unicode code point: {:04X}", cp), {}};
    put_utf8(out, cp);
    return std::nullopt;
}

// A quoted string's or a name's text from `i`, its escapes decoded: <xq>, <xvq> to
// the closing quote (not taken), <xnq> over {other} and escapes.
struct Scan {
    size_t end = 0;
    std::string text;
    std::optional<LexError> error;
};

Scan scan_text(std::string_view s, size_t i, bool quoted)
{
    Scan r;
    const size_t n = s.size();
    while (i < n) {
        const char c = s[i];
        if (c != '\\') {
            if (quoted ? c == '"' : !is_other(c)) break;
            r.text += c;
            i++;
            continue;
        }
        if (i + 1 >= n || s[i + 1] == '\n') {
            r.error = syntax("unexpected end after backslash", "\\");
            return r;
        }
        const char e = s[i + 1];
        switch (e) {
            case 'b': r.text += '\b'; i += 2; continue;
            case 'f': r.text += '\f'; i += 2; continue;
            case 'n': r.text += '\n'; i += 2; continue;
            case 'r': r.text += '\r'; i += 2; continue;
            case 't': r.text += '\t'; i += 2; continue;
            case 'v': r.text += '\v'; i += 2; continue;
            default: break;
        }
        if (e == 'x') {
            if (i + 3 < n && is_hex(s[i + 2]) && is_hex(s[i + 3])) {
                if (auto err = add_char(r.text, uint32_t(hex_value(s[i + 2]) << 4 | hex_value(s[i + 3])))) {
                    r.error = std::move(err);
                    return r;
                }
                i += 4;
                continue;
            }
            const size_t len = i + 2 < n && is_hex(s[i + 2]) ? 3 : 2;
            r.error = syntax("invalid hexadecimal character sequence", s.substr(i, len));
            return r;
        }
        if (e != 'u') {
            r.text += e;
            i += 2;
            continue;
        }
        // {unicode}+: a run of \u escapes, then its surrogate pairs (parseUnicode).
        std::vector<uint32_t> cps;
        size_t j = i;
        while (j + 1 < n && s[j] == '\\' && s[j + 1] == 'u') {
            size_t k = j + 2;
            uint32_t cp = 0;
            int digits = 0;
            bool ok;
            if (k < n && s[k] == '{') {
                k++;
                while (digits < 6 && k < n && is_hex(s[k])) {
                    cp = cp << 4 | uint32_t(hex_value(s[k++]));
                    digits++;
                }
                ok = digits > 0 && k < n && s[k] == '}';
                if (ok) k++;
            }
            else {
                while (digits < 4 && k < n && is_hex(s[k])) {
                    cp = cp << 4 | uint32_t(hex_value(s[k++]));
                    digits++;
                }
                ok = digits == 4;
            }
            if (!ok) {
                r.error = syntax("invalid Unicode escape sequence", s.substr(i, k - i));
                return r;
            }
            cps.push_back(cp);
            j = k;
        }
        int64_t hi = -1;
        for (uint32_t cp: cps) {
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (hi != -1) {
                    r.error = invalid("Unicode high surrogate must not follow a high surrogate.");
                    return r;
                }
                hi = cp;
                continue;
            }
            if (cp >= 0xDC00 && cp <= 0xDFFF) {
                if (hi == -1) {
                    r.error = invalid("Unicode low surrogate must follow a high surrogate.");
                    return r;
                }
                cp = 0x10000 + ((uint32_t(hi) - 0xD800) << 10) + (cp - 0xDC00);
                hi = -1;
            }
            else if (hi != -1) {
                r.error = invalid("Unicode low surrogate must follow a high surrogate.");
                return r;
            }
            if (auto err = add_char(r.text, cp)) {
                r.error = std::move(err);
                return r;
            }
        }
        if (hi != -1) {
            r.error = invalid("Unicode low surrogate must follow a high surrogate.");
            return r;
        }
        i = j;
    }
    r.end = i;
    return r;
}

// One token of PostgreSQL's scanner: where it is, the text yytext holds when the
// token is the parser's lookahead (nullopt: the end of the input), or its error.
struct Lexeme {
    size_t begin = 0;
    size_t end = 0;
    bool eof = false;
    std::optional<std::string> look;
    std::optional<LexError> error;
};

// Number shapes (jsonpath_scan.l's): their lengths at `i`, 0 for none.
size_t m_digits(std::string_view s, size_t i)
{
    if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return 0;
    size_t k = i + 1;
    while (k < s.size()) {
        if (std::isdigit(static_cast<unsigned char>(s[k]))) {
            k++;
        }
        else if (s[k] == '_' && k + 1 < s.size() && std::isdigit(static_cast<unsigned char>(s[k + 1]))) {
            k += 2;
        }
        else {
            break;
        }
    }
    return k - i;
}

size_t m_decinteger(std::string_view s, size_t i)
{
    if (i >= s.size()) return 0;
    if (s[i] == '0') return 1;
    return s[i] >= '1' && s[i] <= '9' ? m_digits(s, i) : 0;
}

size_t m_decimal(std::string_view s, size_t i)
{
    if (const size_t d = m_decinteger(s, i); d && i + d < s.size() && s[i + d] == '.') return d + 1 + m_digits(s, i + d + 1);
    if (i < s.size() && s[i] == '.') {
        const size_t f = m_digits(s, i + 1);
        return f ? f + 1 : 0;
    }
    return 0;
}

// ({decinteger}|{decimal})[Ee]: the length to the sign or the digits, 0 for none.
size_t m_exponent_start(std::string_view s, size_t i)
{
    const size_t base = std::max(m_decimal(s, i), m_decinteger(s, i));
    if (!base || i + base >= s.size() || (s[i + base] != 'e' && s[i + base] != 'E')) return 0;
    return base + 1;
}

size_t m_real(std::string_view s, size_t i)
{
    size_t e = m_exponent_start(s, i);
    if (!e) return 0;
    if (i + e < s.size() && (s[i + e] == '+' || s[i + e] == '-')) e++;
    const size_t d = m_digits(s, i + e);
    return d ? e + d : 0;
}

size_t m_realfail(std::string_view s, size_t i)
{
    const size_t e = m_exponent_start(s, i);
    return e && i + e < s.size() && (s[i + e] == '+' || s[i + e] == '-') ? e + 1 : 0;
}

size_t m_prefixed(std::string_view s, size_t i, char lower, bool (*digit)(char))
{
    if (i + 2 >= s.size() || s[i] != '0' || (s[i + 1] | 0x20) != lower || !digit(s[i + 2])) return 0;
    size_t k = i + 3;
    while (k < s.size()) {
        if (digit(s[k])) {
            k++;
        }
        else if (s[k] == '_' && k + 1 < s.size() && digit(s[k + 1])) {
            k += 2;
        }
        else {
            break;
        }
    }
    return k - i;
}

bool is_oct(char c) noexcept { return c >= '0' && c <= '7'; }
bool is_bin(char c) noexcept { return c == '0' || c == '1'; }

Lexeme lex(std::string_view s, size_t at)
{
    Lexeme l;
    const size_t n = s.size();
    for (;;) {
        while (at < n && is_blank(s[at])) at++;
        if (at + 1 < n && s[at] == '/' && s[at + 1] == '*') {
            const size_t e = s.find("*/", at + 2);
            if (e == std::string_view::npos) {
                l.begin = at;
                l.error = syntax("unexpected end of comment", std::nullopt);
                return l;
            }
            at = e + 2;
            continue;
        }
        break;
    }
    l.begin = at;
    if (at >= n) {
        l.end = at;
        l.eof = true;
        return l;
    }
    const auto token = [&](size_t len) {
        l.end = at + len;
        l.look = std::string(s.substr(at, len));
        return l;
    };
    const auto quoted = [&](size_t open) {
        auto sc = scan_text(s, at + open, true);
        if (sc.error) {
            l.error = std::move(sc.error);
            return l;
        }
        if (sc.end >= n) {
            l.error = syntax("unterminated quoted string", std::nullopt);
            return l;
        }
        l.end = sc.end + 1;
        l.look = "\"";   // the closing quote
        return l;
    };
    const char c = s[at];
    for (std::string_view op: {"&&", "||", "**", "<=", ">=", "==", "<>", "!="}) {
        if (s.substr(at).starts_with(op)) return token(2);
    }
    if (c == '$') {
        if (at + 1 < n && s[at + 1] == '"') return quoted(2);
        size_t k = at + 1;
        while (k < n && is_other(s[k])) k++;
        return token(k - at);
    }
    if (c == '"') return quoted(1);
    // flex's longest match, the earlier rule on a tie: real, decimal, decinteger,
    // hex, oct, bin, realfail, the three junks, {other}+.
    const bool numeric = std::isdigit(static_cast<unsigned char>(c)) || (c == '.' && m_decimal(s, at));
    if (numeric) {
        const size_t real = m_real(s, at), decimal = m_decimal(s, at), decint = m_decinteger(s, at);
        const size_t hex = m_prefixed(s, at, 'x', is_hex), oct = m_prefixed(s, at, 'o', is_oct), bin = m_prefixed(s, at, 'b', is_bin);
        const size_t realfail = m_realfail(s, at);
        const auto junk = [&](size_t len) { return len && at + len < n && is_other(s[at + len]) ? len + 1 : 0; };
        const size_t jdecint = junk(decint), jdecimal = junk(decimal), jreal = junk(real);
        size_t other = 0;
        while (at + other < n && is_other(s[at + other])) other++;
        const size_t lens[] = {real, decimal, decint, hex, oct, bin, realfail, jdecint, jdecimal, jreal, other};
        size_t best = 0;
        for (size_t r = 1; r < std::size(lens); r++) {
            if (lens[r] > lens[best]) best = r;
        }
        const size_t len = lens[best];
        if (best <= 5) return token(len);
        if (best == 6) {
            l.end = at + len;
            l.error = syntax("invalid numeric literal", s.substr(at, len));
            return l;
        }
        if (best <= 9) {
            l.end = at + len;
            l.error = syntax("trailing junk after numeric literal", s.substr(at, len));
            return l;
        }
    }
    else if (is_special(c)) {
        return token(1);
    }
    // A name (<xnq>): yytext is what ended it.
    auto sc = scan_text(s, at, false);
    if (sc.error) {
        l.error = std::move(sc.error);
        return l;
    }
    l.end = sc.end;
    if (sc.end >= n) return l;   // look: the end
    if (is_blank(s[sc.end])) {
        size_t k = sc.end;
        while (k < n && is_blank(s[k])) k++;
        l.look = std::string(s.substr(sc.end, k - sc.end));
    }
    else if (sc.end + 1 < n && s[sc.end] == '/' && s[sc.end + 1] == '*') {
        l.look = "/*";
    }
    // else yyless(0) on a special or a quote: yytext is empty, its first byte flex's
    // YY_END_OF_BUFFER_CHAR, and jsonpath_yyerror says "at end".
    return l;
}

// The error of a parse that fails at `offset`: the scanner's first error up to there,
// else a syntax error at the token there.
LexError fail_at(std::string_view s, size_t offset)
{
    size_t at = 0;
    for (;;) {
        auto l = lex(s, at);
        if (l.error) return std::move(*l.error);
        if (l.eof || l.begin >= offset) return syntax("syntax error", l.look);
        at = l.end;
    }
}

// ---- the tree to the value

class Reader {
public:
    Reader(std::string_view src, Writer& w): src_(src), w_(w) {}

    // A deferred error (flattenJsonPathParseItem's, after the parse): `@` outside a
    // filter, `last` outside a subscript.
    std::optional<LexError> deferred;

    Expected<lw::AnyVal> path(lw::AnyVal n)
    {
        const bool strict = !get(n, T::OP).is_null() && lower(tom::text(get(n, T::OP))) == "strict";
        LOGOS_TRY(auto e, item(get(n, T::VALUE)));
        LOGOS_TRY(auto root, materialize(e));
        const lw::AnyVal parts[] = {Writer::boolean(strict), root};
        return w_.array(parts);
    }

private:
    // A lowered item: its node, whether it is a predicate, its accessors (PostgreSQL's
    // `next`, made a seq node when the item is used).
    struct Item {
        lw::AnyVal v;
        bool pred = false;
        std::vector<lw::AnyVal> next;
        lw::AnyVal src;   // the tree's node: where a misplaced item ends
    };

    static std::string lower(std::string_view t)
    {
        std::string r(t);
        for (auto& c: r) c = char(std::tolower(static_cast<unsigned char>(c)));
        return r;
    }

    size_t end_of(lw::AnyVal n) const noexcept
    {
        const uint64_t sp = tom::span(n, T::SRC_SPAN);
        const size_t len = tom::span_length(sp);
        return len == size_t(-1) ? src_.size() : std::min(src_.size(), tom::span_start(sp) + len);
    }

    Unexpected misplaced(const Item& i) const
    {
        return fail_at(src_, end_of(i.src)).error();
    }

    Expected<lw::AnyVal> node(Jpi code, std::initializer_list<lw::AnyVal> args = {})
    {
        std::vector<lw::AnyVal> xs;
        xs.reserve(args.size() + 1);
        xs.push_back(lw::AnyVal::from_value(int32_t(code)));
        xs.insert(xs.end(), args.begin(), args.end());
        return w_.array(xs);
    }

    static Jpi code_of(lw::AnyVal v) noexcept
    {
        return Jpi(jsonb_writ::arr_of(v)->get(0).as_value<int32_t>());
    }

    Expected<lw::AnyVal> materialize(const Item& i)
    {
        if (i.next.empty()) return i.v;
        std::vector<lw::AnyVal> xs;
        xs.reserve(i.next.size() + 2);
        xs.push_back(lw::AnyVal::from_value(int32_t(Jpi::seq)));
        xs.push_back(i.v);
        xs.insert(xs.end(), i.next.begin(), i.next.end());
        return w_.array(xs);
    }

    Expected<lw::AnyVal> expr(lw::AnyVal n)
    {
        LOGOS_TRY(auto i, item(n));
        if (i.pred) return misplaced(i);
        return materialize(i);
    }

    Expected<lw::AnyVal> predicate(lw::AnyVal n)
    {
        LOGOS_TRY(auto i, item(n));
        if (!i.pred) return misplaced(i);
        return materialize(i);
    }

    Expected<lw::AnyVal> text_node(Jpi code, lw::AnyVal token, bool variable)
    {
        std::string_view t = tom::text(token);
        if (variable) t.remove_prefix(1);
        const bool quoted = !t.empty() && t[0] == '"';
        auto sc = scan_text(t, quoted ? 1 : 0, quoted);
        if (sc.error) return sc.error->error();
        LOGOS_TRY(auto s, w_.string(sc.text));
        return node(code, {s});
    }

    Expected<lw::AnyVal> number(std::string_view t)
    {
        TextPool pool;
        auto n = Numeric::parse(t, pool);
        if (!n) return syntax("syntax error", t).error();
        LOGOS_TRY(auto v, w_.number(*n));
        return node(Jpi::numeric, {v});
    }

    // An int_elem: NUM with its sign folded (makeItemUnary's).
    Expected<lw::AnyVal> signed_int(lw::AnyVal n)
    {
        const auto sign = get(n, T::OP);
        std::string t(tom::text(get(n, T::VALUE)));
        if (!sign.is_null() && tom::text(sign) == "-") t.insert(0, "-");
        return number(t);
    }

    Expected<lw::AnyVal> string_arg(lw::AnyVal n)
    {
        if (n.is_null()) return lw::AnyVal{};
        return text_node(Jpi::string, get(n, T::VALUE), false);
    }

    static std::optional<Jpi> comparison(std::string_view op)
    {
        if (op == "==") return Jpi::equal;
        if (op == "!=" || op == "<>") return Jpi::not_equal;
        if (op == "<") return Jpi::less;
        if (op == ">") return Jpi::greater;
        if (op == "<=") return Jpi::less_or_equal;
        if (op == ">=") return Jpi::greater_or_equal;
        return std::nullopt;
    }

    static std::optional<Jpi> arithmetic(std::string_view op)
    {
        if (op == "+") return Jpi::add;
        if (op == "-") return Jpi::sub;
        if (op == "*") return Jpi::mul;
        if (op == "/") return Jpi::div;
        if (op == "%") return Jpi::mod;
        return std::nullopt;
    }

    static std::optional<Jpi> method_of(std::string_view m)
    {
        static constexpr std::pair<std::string_view, Jpi> methods[] = {
            {"abs", Jpi::abs}, {"size", Jpi::size}, {"type", Jpi::type}, {"floor", Jpi::floor},
            {"double", Jpi::double_}, {"ceiling", Jpi::ceiling}, {"keyvalue", Jpi::keyvalue},
            {"bigint", Jpi::bigint}, {"boolean", Jpi::boolean_m}, {"date", Jpi::date},
            {"integer", Jpi::integer}, {"number", Jpi::number}, {"string", Jpi::string_func},
            {"lower", Jpi::str_lower}, {"upper", Jpi::str_upper}, {"initcap", Jpi::str_initcap},
            {"decimal", Jpi::decimal}, {"datetime", Jpi::datetime}, {"time", Jpi::time},
            {"time_tz", Jpi::time_tz}, {"timestamp", Jpi::timestamp}, {"timestamp_tz", Jpi::timestamp_tz},
            {"replace", Jpi::str_replace}, {"split_part", Jpi::str_split_part}, {"ltrim", Jpi::str_ltrim},
            {"rtrim", Jpi::str_rtrim}, {"btrim", Jpi::str_btrim},
        };
        for (const auto& [name, code]: methods) {
            if (name == m) return code;
        }
        return std::nullopt;
    }

    Expected<Item> item(lw::AnyVal n)
    {
        Item r;
        r.src = n;
        switch (tom::code(n)) {
            case T::PAREN: {
                LOGOS_TRY(auto i, item(get(n, T::VALUE)));
                i.src = n;
                return i;
            }
            case T::BINOP: {
                const auto op = tom::text(get(n, T::OP));
                if (op == "&&" || op == "||") {
                    LOGOS_TRY(auto a, predicate(get(n, T::LHS)));
                    LOGOS_TRY(auto b, predicate(get(n, T::RHS)));
                    LOGOS_TRY(r.v, node(op == "&&" ? Jpi::and_ : Jpi::or_, {a, b}));
                    r.pred = true;
                    return r;
                }
                const auto cmp = comparison(op);
                LOGOS_TRY(auto a, expr(get(n, T::LHS)));
                LOGOS_TRY(auto b, expr(get(n, T::RHS)));
                LOGOS_TRY(r.v, node(cmp ? *cmp : *arithmetic(op), {a, b}));
                r.pred = cmp.has_value();
                return r;
            }
            case T::UNARY: {
                const auto op = tom::text(get(n, T::OP));
                if (op == "!") {
                    // `!(x)`: x must be a predicate, the error after x (the delimited
                    // predicate's own parentheses).
                    auto arg = get(n, T::VALUE);
                    if (tom::code(arg) == T::PAREN) arg = get(arg, T::VALUE);
                    LOGOS_TRY(auto a, predicate(arg));
                    LOGOS_TRY(r.v, node(Jpi::not_, {a}));
                    r.pred = true;
                    return r;
                }
                LOGOS_TRY(auto a, item(get(n, T::VALUE)));
                if (a.pred) return misplaced(a);
                if (a.next.empty() && code_of(a.v) == Jpi::numeric) {
                    // makeItemUnary: a sign on a number is the number's.
                    if (op == "+") {
                        a.src = n;
                        return a;
                    }
                    LOGOS_TRY(r.v, w_.number(neg(jsonb_writ::num_of(jsonb_writ::arr_of(a.v)->get(1)))));
                    LOGOS_TRY(r.v, node(Jpi::numeric, {r.v}));
                    return r;
                }
                LOGOS_TRY(auto x, materialize(a));
                LOGOS_TRY(r.v, node(op == "+" ? Jpi::plus : Jpi::minus, {x}));
                return r;
            }
            case T::IS_UNKNOWN: {
                LOGOS_TRY(auto a, predicate(get(n, T::VALUE)));
                LOGOS_TRY(r.v, node(Jpi::is_unknown, {a}));
                r.pred = true;
                return r;
            }
            case T::EXISTS: {
                LOGOS_TRY(auto a, expr(get(n, T::VALUE)));
                LOGOS_TRY(r.v, node(Jpi::exists, {a}));
                r.pred = true;
                return r;
            }
            case T::STARTS_WITH: {
                LOGOS_TRY(auto a, expr(get(n, T::LHS)));
                const auto rhs = get(n, T::RHS);
                LOGOS_TRY(auto b, tom::code(rhs) == T::VAR ? text_node(Jpi::variable, get(rhs, T::VALUE), true)
                                                           : text_node(Jpi::string, get(rhs, T::VALUE), false));
                LOGOS_TRY(r.v, node(Jpi::starts_with, {a, b}));
                r.pred = true;
                return r;
            }
            case T::LIKE_REGEX: return like_regex(n);
            case T::CHAIN: return chain(n);
            case T::ROOT: { LOGOS_TRY(r.v, node(Jpi::root)); return r; }
            case T::CURRENT: {
                if (filters_ == 0 && !deferred) deferred = LexError{"42601", "@ is not allowed in root expressions", {}};
                LOGOS_TRY(r.v, node(Jpi::current));
                return r;
            }
            case T::LAST: {
                if (!subscript_ && !deferred) deferred = LexError{"42601", "LAST is allowed only in array subscripts", {}};
                LOGOS_TRY(r.v, node(Jpi::last));
                return r;
            }
            case T::STR: { LOGOS_TRY(r.v, text_node(Jpi::string, get(n, T::VALUE), false)); return r; }
            case T::NUM: { LOGOS_TRY(r.v, number(tom::text(get(n, T::VALUE)))); return r; }
            case T::NULL_LIT: { LOGOS_TRY(r.v, node(Jpi::null_)); return r; }
            case T::TRUE_LIT: { LOGOS_TRY(r.v, node(Jpi::boolean, {Writer::boolean(true)})); return r; }
            case T::FALSE_LIT: { LOGOS_TRY(r.v, node(Jpi::boolean, {Writer::boolean(false)})); return r; }
            case T::VAR: { LOGOS_TRY(r.v, text_node(Jpi::variable, get(n, T::VALUE), true)); return r; }
            default: break;
        }
        return sql_error("XX000", "an unknown jsonpath node");
    }

    Expected<Item> like_regex(lw::AnyVal n)
    {
        Item r;
        r.src = n;
        r.pred = true;
        LOGOS_TRY(auto a, expr(get(n, T::LHS)));
        LOGOS_TRY(auto pattern, text_node(Jpi::string, get(n, T::VALUE), false));
        int32_t flags = 0;
        if (const auto f = get(n, T::FLAGS); !f.is_null()) {
            auto sc = scan_text(tom::text(f), 1, true);
            if (sc.error) return sc.error->error();
            for (char c: sc.text) {
                switch (c) {
                    case 'i': flags |= RegexIcase; break;
                    case 's': flags |= RegexDotall; break;
                    case 'm': flags |= RegexMline; break;
                    case 'x': flags |= RegexWspace; break;
                    case 'q': flags |= RegexQuote; break;
                    default:
                        return invalid(std::format("Unrecognized flag character \"{}\" in LIKE_REGEX predicate.", c), "42601")
                            .error();
                }
            }
            // jspConvertRegexFlags: `q` makes `x` moot.
            if ((flags & RegexWspace) && !(flags & RegexQuote)) {
                return sql_error("0A000", "XQuery \"x\" flag (expanded regular expressions) is not implemented");
            }
        }
        // The pattern's string, not its node: [like_regex, expression, pattern, flags].
        const lw::AnyVal pat = jsonb_writ::arr_of(pattern)->get(1);
        // makeItemLikeRegex compiles the pattern to check it.
        LOGOS_TRY_VOID(check_regex(jsonb_writ::str_of(pat), like_regex_cflags(flags)));
        LOGOS_TRY(r.v, node(Jpi::like_regex, {a, pat, lw::AnyVal::from_value(flags)}));
        return r;
    }

    Expected<Item> chain(lw::AnyVal n)
    {
        LOGOS_TRY(auto head, item(get(n, T::VALUE)));
        const auto ops = tom::elements(get(n, T::ITEMS));
        if (ops.empty()) return head;
        // makeItemList: the accessors after the head's own.
        Item r = std::move(head);
        r.src = n;
        r.pred = false;
        for (auto op: ops) {
            LOGOS_TRY(auto a, accessor(op));
            r.next.push_back(a);
        }
        return r;
    }

    Expected<lw::AnyVal> any_level(lw::AnyVal t)
    {
        const auto s = tom::text(t);
        if (lower(s) == "last") return lw::AnyVal::from_value(int64_t(AnyLast));
        TextPool pool;
        LOGOS_TRY(auto v, Numeric::parse(s, pool));
        LOGOS_TRY(auto i, v.to_int64("integer"));
        if (i > INT32_MAX) return sql_error("22003", std::format("value \"{}\" is out of range for type integer", s));
        return lw::AnyVal::from_value(int64_t(i));
    }

    Expected<lw::AnyVal> accessor(lw::AnyVal n)
    {
        switch (tom::code(n)) {
            case T::KEY: return text_node(Jpi::key, get(n, T::VALUE), false);
            case T::ANY_KEY: return node(Jpi::any_key);
            case T::ANY_ARRAY: return node(Jpi::any_array);
            case T::ANY: {
                const auto lhs = get(n, T::LHS), rhs = get(n, T::RHS);
                if (lhs.is_null()) return node(Jpi::any, {lw::AnyVal::from_value(int64_t(0)), lw::AnyVal::from_value(int64_t(AnyLast))});
                LOGOS_TRY(auto first, any_level(lhs));
                if (rhs.is_null()) return node(Jpi::any, {first, first});
                LOGOS_TRY(auto last, any_level(rhs));
                return node(Jpi::any, {first, last});
            }
            case T::INDEX_ARRAY: {
                std::vector<lw::AnyVal> xs{lw::AnyVal::from_value(int32_t(Jpi::index_array))};
                const bool was = subscript_;
                subscript_ = true;
                for (auto s: tom::elements(get(n, T::ITEMS))) {
                    LOGOS_TRY(auto from, expr(get(s, T::LHS)));
                    lw::AnyVal to;
                    if (const auto t = get(s, T::RHS); !t.is_null()) {
                        LOGOS_TRY(to, expr(t));
                    }
                    xs.push_back(from);
                    xs.push_back(to);
                }
                subscript_ = was;
                return w_.array(xs);
            }
            case T::FILTER: {
                filters_++;
                LOGOS_TRY(auto a, predicate(get(n, T::VALUE)));
                filters_--;
                return node(Jpi::filter, {a});
            }
            case T::METHOD: return method(n);
            default: break;
        }
        return sql_error("XX000", "an unknown jsonpath accessor");
    }

    Expected<lw::AnyVal> method(lw::AnyVal n)
    {
        const auto m = method_of(lower(tom::text(get(n, T::OP))));
        if (!m) return sql_error("XX000", "an unknown jsonpath method");
        switch (*m) {
            case Jpi::decimal: {
                const auto args = tom::elements(get(n, T::ITEMS));
                if (args.size() > 2) return invalid(".decimal() can only have an optional precision[,scale].", "42601").error();
                lw::AnyVal p, s;
                if (args.size() > 0) {
                    LOGOS_TRY(p, signed_int(args[0]));
                }
                if (args.size() > 1) {
                    LOGOS_TRY(s, signed_int(args[1]));
                }
                return node(Jpi::decimal, {p, s});
            }
            case Jpi::datetime: case Jpi::str_ltrim: case Jpi::str_rtrim: case Jpi::str_btrim: {
                LOGOS_TRY(auto a, string_arg(get(n, T::VALUE)));
                return node(*m, {a});
            }
            case Jpi::time: case Jpi::time_tz: case Jpi::timestamp: case Jpi::timestamp_tz: {
                lw::AnyVal a;
                if (const auto v = get(n, T::VALUE); !v.is_null()) {
                    LOGOS_TRY(a, number(tom::text(get(v, T::VALUE))));
                }
                return node(*m, {a});
            }
            case Jpi::str_replace: {
                LOGOS_TRY(auto a, string_arg(get(n, T::LHS)));
                LOGOS_TRY(auto b, string_arg(get(n, T::RHS)));
                return node(*m, {a, b});
            }
            case Jpi::str_split_part: {
                LOGOS_TRY(auto a, string_arg(get(n, T::LHS)));
                LOGOS_TRY(auto b, signed_int(get(n, T::RHS)));
                return node(*m, {a, b});
            }
            default: return node(*m);
        }
    }

    std::string_view src_;
    Writer& w_;
    int filters_ = 0;
    bool subscript_ = false;
};

// ---- the value to text: printJsonPathItem

class Printer {
public:
    std::string out;

    void root(lw::AnyVal r)
    {
        const auto* a = jsonb_writ::arr_of(r);
        if (a->get(0).as_bool()) out += "strict ";
        item(a->get(1), false, true);
    }

private:
    static Jpi code_of(const lw::ObjectArray* a) noexcept { return Jpi(a->get(0).as_value<int32_t>()); }

    static int priority(Jpi t) noexcept
    {
        switch (t) {
            case Jpi::or_: return 0;
            case Jpi::and_: return 1;
            case Jpi::equal: case Jpi::not_equal: case Jpi::less: case Jpi::greater: case Jpi::less_or_equal:
            case Jpi::greater_or_equal: case Jpi::starts_with: return 2;
            case Jpi::add: case Jpi::sub: return 3;
            case Jpi::mul: case Jpi::div: case Jpi::mod: return 4;
            case Jpi::plus: case Jpi::minus: return 5;
            default: return 6;
        }
    }

    // The type an operand shows: a seq's first item's.
    static Jpi head_code(lw::AnyVal v) noexcept
    {
        const auto* a = jsonb_writ::arr_of(v);
        const Jpi c = code_of(a);
        return c == Jpi::seq ? code_of(jsonb_writ::arr_of(a->get(1))) : c;
    }

    static std::string_view op_name(Jpi t) noexcept
    {
        switch (t) {
            case Jpi::and_: return "&&";
            case Jpi::or_: return "||";
            case Jpi::equal: return "==";
            case Jpi::not_equal: return "!=";
            case Jpi::less: return "<";
            case Jpi::greater: return ">";
            case Jpi::less_or_equal: return "<=";
            case Jpi::greater_or_equal: return ">=";
            case Jpi::add: case Jpi::plus: return "+";
            case Jpi::sub: case Jpi::minus: return "-";
            case Jpi::mul: return "*";
            case Jpi::div: return "/";
            case Jpi::mod: return "%";
            case Jpi::starts_with: return "starts with";
            default: return "?";
        }
    }

    static std::string_view method_name(Jpi t) noexcept
    {
        switch (t) {
            case Jpi::type: return ".type()";
            case Jpi::size: return ".size()";
            case Jpi::abs: return ".abs()";
            case Jpi::floor: return ".floor()";
            case Jpi::ceiling: return ".ceiling()";
            case Jpi::double_: return ".double()";
            case Jpi::keyvalue: return ".keyvalue()";
            case Jpi::bigint: return ".bigint()";
            case Jpi::boolean_m: return ".boolean()";
            case Jpi::date: return ".date()";
            case Jpi::integer: return ".integer()";
            case Jpi::number: return ".number()";
            case Jpi::string_func: return ".string()";
            case Jpi::str_lower: return ".lower()";
            case Jpi::str_upper: return ".upper()";
            case Jpi::str_initcap: return ".initcap()";
            case Jpi::datetime: return ".datetime(";
            case Jpi::time: return ".time(";
            case Jpi::time_tz: return ".time_tz(";
            case Jpi::timestamp: return ".timestamp(";
            case Jpi::timestamp_tz: return ".timestamp_tz(";
            case Jpi::str_ltrim: return ".ltrim(";
            case Jpi::str_rtrim: return ".rtrim(";
            case Jpi::str_btrim: return ".btrim(";
            case Jpi::decimal: return ".decimal(";
            case Jpi::str_replace: return ".replace(";
            case Jpi::str_split_part: return ".split_part(";
            default: return {};
        }
    }

    void operand(lw::AnyVal v, Jpi parent)
    {
        item(v, false, priority(head_code(v)) <= priority(parent));
    }

    void item(lw::AnyVal v, bool in_key, bool brackets, bool has_next = false)
    {
        const auto* a = jsonb_writ::arr_of(v);
        const Jpi t = code_of(a);
        switch (t) {
            case Jpi::seq: {
                item(a->get(1), in_key, brackets, true);
                for (uint64_t i = 2; i < a->size(); i++) item(a->get(i), true, true);
                return;
            }
            case Jpi::null_: out += "null"; return;
            case Jpi::string: json_escape(out, jsonb_writ::str_of(a->get(1))); return;
            case Jpi::numeric:
                if (has_next) out += '(';
                out += jsonb_writ::num_of(a->get(1)).text();
                if (has_next) out += ')';
                return;
            case Jpi::boolean: out += a->get(1).as_bool() ? "true" : "false"; return;
            case Jpi::and_: case Jpi::or_: case Jpi::equal: case Jpi::not_equal: case Jpi::less: case Jpi::greater:
            case Jpi::less_or_equal: case Jpi::greater_or_equal: case Jpi::add: case Jpi::sub: case Jpi::mul:
            case Jpi::div: case Jpi::mod: case Jpi::starts_with:
                if (brackets) out += '(';
                operand(a->get(1), t);
                out += ' ';
                out += op_name(t);
                out += ' ';
                operand(a->get(2), t);
                if (brackets) out += ')';
                return;
            case Jpi::not_:
                out += "!(";
                item(a->get(1), false, false);
                out += ')';
                return;
            case Jpi::is_unknown:
                out += '(';
                item(a->get(1), false, false);
                out += ") is unknown";
                return;
            case Jpi::plus: case Jpi::minus:
                if (brackets) out += '(';
                out += t == Jpi::plus ? '+' : '-';
                operand(a->get(1), t);
                if (brackets) out += ')';
                return;
            case Jpi::any_array: out += "[*]"; return;
            case Jpi::any_key:
                if (in_key) out += '.';
                out += '*';
                return;
            case Jpi::index_array:
                out += '[';
                for (uint64_t i = 1; i + 1 < a->size(); i += 2) {
                    if (i > 1) out += ',';
                    item(a->get(i), false, false);
                    if (!a->get(i + 1).is_null()) {
                        out += " to ";
                        item(a->get(i + 1), false, false);
                    }
                }
                out += ']';
                return;
            case Jpi::any: {
                if (in_key) out += '.';
                const int64_t first = a->get(1).as_i56(), last = a->get(2).as_i56();
                if (first == 0 && last == AnyLast) {
                    out += "**";
                }
                else if (first == last) {
                    out += first == AnyLast ? std::string("**{last}") : std::format("**{{{}}}", first);
                }
                else if (first == AnyLast) {
                    out += std::format("**{{last to {}}}", last);
                }
                else if (last == AnyLast) {
                    out += std::format("**{{{} to last}}", first);
                }
                else {
                    out += std::format("**{{{} to {}}}", first, last);
                }
                return;
            }
            case Jpi::key:
                if (in_key) out += '.';
                json_escape(out, jsonb_writ::str_of(a->get(1)));
                return;
            case Jpi::current: out += '@'; return;
            case Jpi::root: out += '$'; return;
            case Jpi::last: out += "last"; return;
            case Jpi::variable:
                out += '$';
                json_escape(out, jsonb_writ::str_of(a->get(1)));
                return;
            case Jpi::filter:
                out += "?(";
                item(a->get(1), false, false);
                out += ')';
                return;
            case Jpi::exists:
                out += "exists (";
                item(a->get(1), false, false);
                out += ')';
                return;
            case Jpi::like_regex: {
                if (brackets) out += '(';
                operand(a->get(1), t);
                out += " like_regex ";
                json_escape(out, jsonb_writ::str_of(a->get(2)));
                const int64_t f = a->get(3).as_i56();
                if (f) {
                    out += " flag \"";
                    if (f & RegexIcase) out += 'i';
                    if (f & RegexDotall) out += 's';
                    if (f & RegexMline) out += 'm';
                    if (f & RegexWspace) out += 'x';
                    if (f & RegexQuote) out += 'q';
                    out += '"';
                }
                if (brackets) out += ')';
                return;
            }
            default: break;
        }
        // A method: its arguments, those present, by commas.
        out += method_name(t);
        if (out.back() != '(') return;
        bool first = true;
        for (uint64_t i = 1; i < a->size(); i++) {
            if (a->get(i).is_null()) continue;
            if (!first) out += ',';
            first = false;
            item(a->get(i), false, false);
        }
        out += ')';
    }
};

}

namespace {

// The parser, the reader, the printer and the executor recurse once a level:
// a parenthesis, a bracket, a prefix operator (! - +) and an operand of a
// chain of binary operators. Bounded before the parse (Q-R25: 2500 nested
// "!(" or 20000 minuses overflowed the stack), as SQL's check_nesting().
Expected<void> jsonpath_nesting(std::string_view src)
{
    constexpr int MaxNesting = 200;
    constexpr int MaxOperators = 4000;
    int depth = 0, prefix = 0, operators = 0;
    bool operand_next = true;
    const size_t n = src.size();
    for (size_t i = 0; i < n; i++) {
        const char c = src[i];
        if (c == '"') {
            i++;
            while (i < n && src[i] != '"') {
                if (src[i] == '\\') i++;
                i++;
            }
            operand_next = false;
            prefix = 0;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) i++;
            i++;
            continue;
        }
        if (c == '(' || c == '[' || c == '{') {
            depth++;
            operand_next = true;
        }
        else if (c == ')' || c == ']' || c == '}') {
            depth = std::max(0, depth - 1);
            operand_next = false;
            prefix = 0;
        }
        else if (std::strchr("+-*/%!<>=&|", c)) {
            if (operand_next && (c == '!' || c == '-' || c == '+')) prefix++;
            else operators++;
            operand_next = true;
        }
        else if (c == ',') {
            operand_next = true;
            prefix = 0;
        }
        else if (!std::isspace(static_cast<unsigned char>(c))) {
            operand_next = false;
            prefix = 0;
        }
        if (depth + prefix > MaxNesting || operators > MaxOperators) {
            return sql_error_detail("54001", "stack depth limit exceeded",
                                    operators > MaxOperators ? std::format("The jsonpath has more than {} operators.", MaxOperators)
                                                             : std::format("The jsonpath nests deeper than {} levels.", MaxNesting));
        }
    }
    return {};
}

}

Expected<std::string> jsonpath_in(std::string_view text)
{
    LOGOS_TRY_VOID(jsonpath_nesting(text));
    // Nothing but blanks and comments: PostgreSQL's empty path.
    if (auto l = lex(text, 0); l.error) {
        return l.error->error();
    }
    else if (l.eof) {
        return sql_error("22P02", std::format("invalid input syntax for type jsonpath: \"{}\"", text));
    }
    StackAnchor anchor;
    jsonpath_grammar::JsonpathParser p(text);
    auto doc = p.parse_path();
    if (!doc || doc.root().is_null() || !p.at_eof()) {
        const auto last = p.furthest_text();
        const size_t at = last.data() ? size_t(last.data() - text.data()) + last.size() : 0;
        return fail_at(text, at).error();
    }
    LOGOS_TRY(auto w, Writer::make(text.size() * 4));
    Reader r(text, w);
    LOGOS_TRY(auto root, r.path(doc.root()));
    if (r.deferred) return r.deferred->error();
    return w.image(root);
}

Expected<std::string> jsonpath_out(std::string_view image)
{
    std::vector<uint64_t> buffer;
    LOGOS_TRY(auto root, jsonb_writ::root_of(image, buffer));
    Printer p;
    p.root(root);
    return std::move(p.out);
}

}

#else

namespace memoria::sql {

Expected<std::string> jsonpath_in(std::string_view)
{
    return sql_error("0A000", "jsonpath needs a newer Logos (the ordered Writ map and variable-size user datatypes)");
}

Expected<std::string> jsonpath_out(std::string_view)
{
    return sql_error("0A000", "jsonpath needs a newer Logos (the ordered Writ map and variable-size user datatypes)");
}

}

#endif
