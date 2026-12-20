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

#include "engine.hpp"
#include <memoria/sql/json.hpp>
#include <memoria/sql/parser.hpp>

#include "sql_parser.hpp"

#include "tom_read.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <limits>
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

// A statement's names truncated while it is lowered (ident is static): their
// texts' addresses (one notice for each place), the notices' messages.
struct Truncations {
    std::set<const char*> at;
    std::vector<std::string> messages;
};
thread_local Truncations* tls_truncations = nullptr;

// PostgreSQL's NAMEDATALEN - 1, cut at a character's start (pg_mbcliplen).
constexpr size_t MaxIdentifier = 63;

class Lower {
public:
    // `source` parsed; `original` the text as given, of the same length
    // (blank_nested_comments' changes undone: statements' texts, strings' values).
    Lower(std::string_view source, std::string_view original): src_(source), orig_(original) {}

    // A recursion past the stack's budget (a chain of 20000 binary operators:
    // Q-R9): a placeholder, and parse_sql's 54001.
    bool too_deep = false;
    // A comparison of a comparison without parentheses: PostgreSQL's comparisons do
    // not associate (`a < b < c` is a syntax error at the second); the first such.
    std::optional<std::pair<Pos, std::string>> nonassoc;
    // An E'' string's escape that makes no valid text (Q-R35/Q-R36): its
    // place and message (with its SQLSTATE), the first such.
    struct LiteralError {
        std::string state, message, hint;
        std::optional<size_t> at;   // in the source; none: the message has no place (an encoding's)
    };
    mutable std::optional<LiteralError> literal_error;

    std::vector<StmtP> script(AnyVal root)
    {
        std::vector<StmtP> r;
        for (AnyVal s: items_of(root)) {
            Truncations tr;
            tls_truncations = &tr;
            r.push_back(stmt(s));
            tls_truncations = nullptr;
            if (r.back()) r.back()->truncated = std::move(tr.messages);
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

    // A token's position in node `n` (tokens keep none): its text found
    // after the node's first `skip` bytes; the node's when not found.
    Pos token_pos(AnyVal n, AnyVal t, size_t skip) const noexcept
    {
        const auto nt = text(n);
        const size_t off = nt.find(text_of(t), std::min(skip, nt.size()));
        return off == std::string_view::npos ? pos(n) : Pos(size_t(pos(n)) + off);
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

    // ---- GROUP BY's grouping sets (V6)

    using Sets = std::vector<std::vector<int>>;

    // An element's columns: a parenthesized list is one composite element.
    std::vector<int> group_cols(Query& q, AnyVal n)
    {
        auto e = expr(n);
        std::vector<int> r;
        if (e->kind == EK::row) {
            for (auto& a: e->args) {
                q.group.push_back(std::move(a));
                r.push_back(int(q.group.size() - 1));
            }
            return r;
        }
        q.group.push_back(std::move(e));
        r.push_back(int(q.group.size() - 1));
        return r;
    }

    Sets group_elem(Query& q, AnyVal n, bool& sets)
    {
        if (code_of(n) != T::GROUPING_SET) return Sets{group_cols(q, n)};
        sets = true;
        if (!has(n, T::OP)) return Sets{{}};
        const auto op = op_text(get(n, T::OP));
        Sets r;
        if (op == "sets") {
            for (AnyVal x: items_of(get(n, T::ITEMS))) {
                for (auto& s: group_elem(q, x, sets)) r.push_back(std::move(s));
            }
            return r;
        }
        std::vector<std::vector<int>> cs;
        for (AnyVal x: items_of(get(n, T::ITEMS))) cs.push_back(group_cols(q, x));
        if (op == "rollup") {
            // (c1..cn), (c1..cn-1), ..., ().
            for (size_t k = cs.size() + 1; k-- > 0;) {
                std::vector<int> s;
                for (size_t i = 0; i < k; i++) s.insert(s.end(), cs[i].begin(), cs[i].end());
                r.push_back(std::move(s));
            }
            return r;
        }
        // CUBE: every subset (at most 4096 sets are taken: the binder's 54001 past them).
        const size_t n_cs = std::min<size_t>(cs.size(), 13);
        for (size_t m = (size_t(1) << n_cs); m-- > 0;) {
            std::vector<int> s;
            for (size_t i = 0; i < n_cs; i++) {
                if (m >> (n_cs - 1 - i) & 1) s.insert(s.end(), cs[i].begin(), cs[i].end());
            }
            r.push_back(std::move(s));
        }
        return r;
    }

    void group_by(Query& q, AnyVal n)
    {
        if (n.is_null()) return;
        bool sets = false;
        Sets all{{}};
        for (AnyVal x: items_of(n)) {
            const Sets es = group_elem(q, x, sets);
            Sets next;
            for (const auto& a: all) {
                for (const auto& b: es) {
                    auto s = a;
                    s.insert(s.end(), b.begin(), b.end());
                    next.push_back(std::move(s));
                    if (next.size() > 4097) break;
                }
                if (next.size() > 4097) break;
            }
            all = std::move(next);
        }
        if (sets) q.grouping_sets = std::move(all);
    }

    // Where a node's text ends (its last operand's end, past spaces and closing
    // parentheses): the next token's position. Nodes made in a grammar loop have
    // spans of their own text only, not their left operand's.
    Pos end_of(AnyVal n, Pos fallback) const
    {
        switch (code_of(n)) {
            case T::BETWEEN: {
                const auto xs = items_of(get(n, T::ARGS));
                AnyVal last;
                for (AnyVal x: xs) last = x;
                return last.is_null() ? fallback : op_pos(last, fallback);
            }
            case T::LIKE: return op_pos(has(n, T::ESCAPE) ? get(n, T::ESCAPE) : get(n, T::RHS), fallback);
            case T::IN_LIST: {
                AnyVal last;
                for (AnyVal x: items_of(get(n, T::ARGS))) last = x;
                return last.is_null() ? fallback : op_pos(last, fallback);
            }
            case T::IN_QUERY: return op_pos(get(n, T::QUERY), fallback);
            case T::BINOP: return op_pos(get(n, T::RHS), fallback);
            default: return op_pos(n, fallback);
        }
    }

    // The token at a position: a word upper-cased, or an operator's characters.
    std::string token_at(Pos at) const
    {
        std::string w;
        size_t i = at;
        if (i < src_.size() && std::isalpha(static_cast<unsigned char>(src_[i]))) {
            for (; i < src_.size() && (std::isalnum(static_cast<unsigned char>(src_[i])) || src_[i] == '_'); i++) {
                w += char(std::toupper(static_cast<unsigned char>(src_[i])));
            }
            return w;
        }
        for (; i < src_.size() && std::strchr("<>=!~+-*/%^&|#@?", src_[i]); i++) w += src_[i];
        return w;
    }

    void nonassoc_at(Pos at)
    {
        if (!nonassoc) nonassoc.emplace(at, token_at(at));
    }

    bool is_cmp_quantified(AnyVal n) const
    {
        return code_of(n) == T::QUANTIFIED && is_cmp(op_text(get(n, T::OP)));
    }

    static bool is_cmp(std::string_view op) noexcept
    {
        return op == "=" || op == "<>" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">=";
    }

    bool is_cmp_node(AnyVal n) const
    {
        return code_of(n) == T::BINOP && is_cmp(op_text(get(n, T::OP)));
    }

    std::string_view text(AnyVal n) const noexcept
    {
        const uint64_t s = tom::span(n, T::SRC_SPAN);
        const size_t at = std::min(tom::span_start(s), orig_.size());
        return orig_.substr(at, std::min(tom::span_length(s), orig_.size() - at));
    }

    // A string literal's (LIT_STR) value; a dollar-quoted one's from the
    // original text (a $tag$ string was parsed masked).
    std::string str_value(AnyVal lit) const
    {
        const auto t = text_of(get(lit, T::VALUE));
        if (t.starts_with("$$")) {
            const auto o = text(lit);
            if (o.size() == t.size() && o.starts_with('$') && !o.starts_with("$$")) {
                const size_t tag = o.find('$', 1) + 1;
                return std::string(o.substr(tag, o.size() - 2 * tag));
            }
        }
        StringError err;
        auto v = string_value(t, &err);
        if (!err.message.empty() && !literal_error) {
            std::optional<size_t> at;
            if (err.at) at = size_t(pos(lit)) + *err.at;
            literal_error = LiteralError{std::move(err.state), std::move(err.message), std::move(err.hint), at};
        }
        return v;
    }

    // A string constant's value: '...' with '' for a quote, or E'...' with
    // PostgreSQL's backslash escapes (\b \f \n \r \t, \o \oo \ooo octal,
    // \xh \xhh hexadecimal, \uXXXX \UXXXXXXXX code points; another
    // character escaped is itself).
    // `err`: an escape's error, PostgreSQL's scan.l's (a surrogate pair
    // combined; NUL, a lone surrogate, a code point past U+10FFFF, a short
    // \u, bytes that are not UTF-8 refused; Q-R36: they were taken as bytes).
    struct StringError {
        std::string state, message, hint;
        std::optional<size_t> at;   // in the literal's text
    };
    static std::string string_value(std::string_view t, StringError* err = nullptr)
    {
        const std::string_view whole = t;
        if (t.starts_with("$$")) return std::string(t.substr(2, t.size() - 4));   // dollar-quoted: as written
        const bool esc = !t.empty() && (t[0] == 'e' || t[0] == 'E');
        if (esc) t.remove_prefix(1);
        const bool uni = t.size() > 1 && (t[0] == 'u' || t[0] == 'U') && t[1] == '&';
        if (uni) t.remove_prefix(2);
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
        // scan.l's: the message names the text at `at` (to `len`) unless `len` is 0.
        auto fail = [&](const char* state, const char* m, size_t at, size_t len, const char* hint = "") {
            if (!err || !err->message.empty()) return;
            at += size_t(t.data() - whole.data());
            err->state = state;
            err->message = len ? std::format("{} at or near \"{}\"", m, whole.substr(at, len)) : std::string(m);
            err->hint = hint;
            err->at = at;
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
            if (uni && c == '\\') {
                // U&'...': \\ a backslash, \XXXX or \+XXXXXX a code point (a surrogate pair combined).
                const size_t at = i;
                if (i + 1 < t.size() - 1 && t[i + 1] == '\\') {
                    s.push_back('\\');
                    i++;
                    continue;
                }
                const bool plus = i + 1 < t.size() - 1 && t[i + 1] == '+';
                if (plus) i++;
                auto [v, k] = digits(i, plus ? 6 : 4, 16);
                if (k != (plus ? 6u : 4u)) {
                    fail("42601", "invalid Unicode escape", at, 0,
                         "Unicode escapes must be \\XXXX or \\+XXXXXX.");
                    continue;
                }
                if (v >= 0xD800 && v <= 0xDBFF) {
                    size_t j = i;
                    uint32_t lo = 0;
                    if (j + 2 < t.size() - 1 && t[j + 1] == '\\') {
                        j++;
                        auto [w, kk] = digits(j, 4, 16);
                        if (kk == 4) lo = w;
                    }
                    if (lo < 0xDC00 || lo > 0xDFFF) {
                        fail("42601", "invalid Unicode surrogate pair", at, 0);
                        continue;
                    }
                    i = j;
                    v = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
                }
                else if ((v >= 0xDC00 && v <= 0xDFFF) || v > 0x10FFFF || v == 0) {
                    fail("42601", v == 0 || v > 0x10FFFF ? "invalid Unicode escape value" : "invalid Unicode surrogate pair", at, 0);
                    continue;
                }
                utf8(v);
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
                case 'v': s.push_back('\v'); break;   // PostgreSQL 16's (Q-R23)
                case 'x': {
                    auto [v, k] = digits(i, 2, 16);
                    if (k == 0) s.push_back('x');
                    else s.push_back(char(v));
                    break;
                }
                case 'u':
                case 'U': {
                    const size_t want = e == 'u' ? 4 : 8;
                    const size_t from = i - 1;   // the backslash
                    auto [v, k] = digits(i, want, 16);
                    if (k < want) {
                        fail("22025", "invalid Unicode escape", from, 0, "Unicode escapes must be \\uXXXX or \\UXXXXXXXX.");
                        break;
                    }
                    if (v >= 0xD800 && v <= 0xDBFF) {
                        // A high surrogate: its low one must follow, \u or \U.
                        uint32_t lo = 0;
                        if (i + 2 < t.size() - 1 && t[i + 1] == '\\' && (t[i + 2] == 'u' || t[i + 2] == 'U')) {
                            size_t j = i + 2;
                            auto [w, kk] = digits(j, t[i + 2] == 'u' ? 4 : 8, 16);
                            if (kk == (t[i + 2] == 'u' ? 4u : 8u) && w >= 0xDC00 && w <= 0xDFFF) {
                                lo = w;
                                i = j;
                            }
                        }
                        if (!lo) {
                            // At what follows the high half.
                            size_t len = 1;
                            if (i + 2 < t.size() - 1 && t[i + 1] == '\\' && (t[i + 2] == 'u' || t[i + 2] == 'U')) {
                                len = std::min<size_t>(t[i + 2] == 'u' ? 6 : 10, t.size() - 1 - (i + 1));
                            }
                            else if (i + 1 < t.size()) {
                                const auto b = uint8_t(t[i + 1]);
                                len = b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : 4;
                            }
                            fail("42601", "invalid Unicode surrogate pair", i + 1, len);
                            break;
                        }
                        v = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    else if (v >= 0xDC00 && v <= 0xDFFF) {
                        fail("42601", "invalid Unicode surrogate pair", from, want + 2);
                        break;
                    }
                    if (v == 0 || v > 0x10FFFF) {
                        fail("42601", "invalid Unicode escape value", from, want + 2);
                        break;
                    }
                    utf8(v);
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
        if (esc && err && err->message.empty()) {
            // The bytes made: UTF-8 without NUL (pg_verify_mbstr's message).
            for (size_t k = 0; k < s.size();) {
                const auto b = uint8_t(s[k]);
                const size_t n = b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 0;
                bool ok = b != 0 && n != 0 && k + n <= s.size() && !(n == 2 && b < 0xC2);
                for (size_t m = 1; ok && m < n; m++) ok = (uint8_t(s[k + m]) & 0xC0) == 0x80;
                if (ok && n == 3) {
                    const uint32_t c = ((b & 0x0F) << 12) | ((uint8_t(s[k + 1]) & 0x3F) << 6);
                    ok = c >= 0x800 && !(c >= 0xD800 && c <= 0xDFFF);
                }
                if (ok && n == 4) {
                    const uint32_t c = ((b & 0x07) << 18) | ((uint8_t(s[k + 1]) & 0x3F) << 12);
                    ok = c >= 0x10000 && c <= 0x10FFFF;
                }
                if (!ok) {
                    std::string bytes;
                    for (size_t m = 0; m < std::max<size_t>(n, 1) && k + m < s.size(); m++) {
                        bytes += std::format("{}0x{:02x}", m ? " " : "", uint8_t(s[k + m]));
                    }
                    err->state = "22021";
                    err->message = std::format("invalid byte sequence for encoding \"UTF8\": {}", bytes);
                    break;
                }
                k += n;
            }
        }
        return s;
    }

    // A name: an IDENTIFIER node or a token; unquoted names in lower case.
    // A setting's name: a word, or a custom one's "class.name".
    // G7: a role as written: CURRENT_USER, CURRENT_ROLE, SESSION_USER, PUBLIC
    // unquoted marked ("\x01current_user", ...).
    static std::string role_spec(AnyVal n)
    {
        if (code_of(n) == T::ROLE_SPEC) n = get(n, T::VALUE);
        const auto t = text_of(code_of(n) == T::IDENTIFIER ? get(n, T::VALUE) : n);
        auto r = ident(n);
        if (t.empty() || t.front() != '"') {
            if (r == "current_user" || r == "current_role") return "\x01current_user";
            if (r == "session_user") return "\x01session_user";
            if (r == "public") return "\x01public";
        }
        return r;
    }

    RoleOpt role_opt(AnyVal o)
    {
        RoleOpt x;
        x.pos = pos(o);
        x.word = lower(text_of(get(o, T::OP)));
        if (x.word == "encrypted") x.word = "password";
        x.null = has(o, T::NEG);
        if (has(o, T::VALUE)) {
            const AnyVal v = get(o, T::VALUE);
            switch (code_of(v)) {
                case T::LIT_STR: x.value = str_value(v); break;
                case T::LIST: x.value = (has(v, T::OP) ? "-" : "") + std::string(text_of(get(v, T::VALUE))); break;   // a signed number
                default: x.value = lower(std::string(text_of(code_of(v) == T::IDENTIFIER ? get(v, T::VALUE) : v))); break;
            }
        }
        for (AnyVal r: items_of(get(o, T::ITEMS))) x.roles.push_back(role_spec(r));
        return x;
    }

    static std::string guc_name(AnyVal n)
    {
        if (code_of(n) != T::LIST) return ident(n);
        std::string r;
        for (AnyVal v: items_of(n)) r += (r.empty() ? "" : ".") + ident(v);
        return r;
    }

    static std::string ident(AnyVal n)
    {
        if (code_of(n) == T::IDENTIFIER) n = get(n, T::VALUE);
        const auto t = text_of(n);
        std::string r;
        if (t.size() >= 2 && t.front() == '"') {
            for (size_t i = 1; i + 1 < t.size(); i++) {
                r.push_back(t[i]);
                if (t[i] == '"') i++;
            }
        }
        else {
            r = lower(t);
        }
        return truncate(t.data(), std::move(r));
    }

    // A name longer than 63 bytes: its first 63 (a character not split), and
    // a NOTICE (Q-R26: kept whole; LISTEN took a channel NOTIFY refused).
    static std::string truncate(const char* at, std::string r)
    {
        if (r.size() <= MaxIdentifier) return r;
        size_t n = MaxIdentifier;
        while (n > 0 && (uint8_t(r[n]) & 0xC0) == 0x80) n--;
        std::string cut = r.substr(0, n);
        if (tls_truncations && tls_truncations->at.insert(at).second) {
            tls_truncations->messages.push_back(std::format("identifier \"{}\" will be truncated to \"{}\"", r, cut));
        }
        return cut;
    }

    static std::vector<std::string> names(AnyVal list)
    {
        std::vector<std::string> r;
        for (AnyVal n: items_of(list)) r.push_back(ident(n));
        return r;
    }

    static bool flag(AnyVal n, uint8_t key) noexcept { return has(n, key); }

    // ---- types

    // An interval's fields (Q-R35): the type's name gains them ("interval day
    // to second"), SECOND's precision is its modifier.
    void interval_fields(TypeName& t, AnyVal f)
    {
        if (f.is_null()) return;
        t.name += " " + lower(text_of(get(f, T::OP)));
        AnyVal mods = get(f, T::MODS);
        if (!mods.is_null()) t.m1 = int32_t(std::stol(std::string(text_of(get(mods, T::LHS)))));
    }

    TypeName type(AnyVal n)
    {
        if (code_of(n) == T::ARRAY_TYPE) {
            TypeName t = type(get(n, T::TYPE));
            t.name += "[]";
            return t;
        }
        TypeName t;
        t.pos = pos(n);
        AnyVal nm = get(n, T::NAME);
        t.name = code_of(nm) == T::IDENTIFIER ? ident(nm) : std::string(text_of(nm));
        // G9: "char" quoted (or qualified) is PostgreSQL's one-byte type, char
        // bare is char(1).
        if (t.name == "char" && (has(n, T::SCHEMA) || (code_of(nm) == T::IDENTIFIER && text_of(get(nm, T::VALUE)).starts_with('"')))) {
            t.name = "\"char\"";
        }
        if (has(n, T::SCHEMA)) {
            // pg_catalog.int4: the engine's types are pg_catalog's.
            const auto schema = ident(get(n, T::SCHEMA));
            if (schema != "pg_catalog") t.name = schema + "." + t.name;
        }
        if (!get(n, T::OP).is_null()) t.name += " varying";   // PB3: bit varying
        AnyVal tz = get(n, T::TZ);
        if (!tz.is_null() && lower(text_of(get(tz, T::OP))) == "with") {
            t.name += " with time zone";
        }
        AnyVal mods = get(n, T::MODS);
        if (!mods.is_null()) {
            t.m1 = int32_t(std::stol(std::string(text_of(get(mods, T::LHS)))));
            AnyVal m2 = get(mods, T::RHS);
            if (!m2.is_null()) {
                t.m2 = int32_t(std::stol(std::string(text_of(get(m2, T::VALUE)))));
                if (!get(m2, T::NEG).is_null()) t.m2 = -t.m2;
            }
        }
        interval_fields(t, get(n, T::RHS));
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

    // G12: an assignment's subscript ([i] or [lo:hi]): EK::subscript of its bounds.
    // H-R3: `base` with its field path[k] assigned `value` (the binder's
    // "\x01field_set"); a deeper path's: (base).path[k] with the rest assigned.
    ExprP field_assignment(ExprP base, const std::vector<std::string>& path, size_t k, ExprP value, Pos at)
    {
        auto e = node(EK::func, at);
        e->op = "\x01field_set";
        e->text = path[k];
        if (k + 1 < path.size()) {
            auto sel = node(EK::field, at);
            sel->text = path[k];
            sel->args = {base};
            value = field_assignment(sel, path, k + 1, std::move(value), at);
        }
        e->args = {std::move(base), std::move(value)};
        return e;
    }

    ExprP subscript_spec(AnyVal n)
    {
        auto e = node(EK::subscript, pos(n));
        e->args.push_back(opt_expr(get(n, T::LHS)));
        if (has(n, T::OP)) {
            e->star = true;
            e->args.push_back(opt_expr(get(n, T::RHS)));
        }
        return e;
    }

    // A drop_kind's word: "materialized view" (G11) or the keyword's, lower case.
    std::string kind_word(AnyVal k)
    {
        if (code_of(k) == T::WORD) return "materialized view";
        return lower(text_of(k));
    }

    // G10: WITH (storage parameters): (name, value as PostgreSQL's
    // reloptions show it: a string's value, a number's text, a word lowercased).
    void rel_options(Stmt& s, AnyVal list)
    {
        if (list.is_null()) return;
        s.reloptions_pos = pos(list);
        for (AnyVal o: items_of(list)) {
            std::string name = ident(get(o, T::NAME));
            if (has(o, T::SCHEMA)) name = ident(get(o, T::SCHEMA)) + "." + name;
            std::string value;
            if (has(o, T::VALUE)) {
                AnyVal v = get(o, T::VALUE);
                if (code_of(v) == T::LIT_STR) value = str_value(v);
                else if (code_of(v) == T::LIST) value =   // signed_number
                    (has(v, T::OP) ? std::string(text_of(get(v, T::OP))) : "") + std::string(text_of(get(v, T::VALUE)));
                else value = ident(v);
            }
            s.reloptions.emplace_back(std::move(name), std::move(value));
        }
    }

    // A call's arguments (call_args): named ones' names, the VARIADIC one's index.
    std::vector<ExprP> call_args(AnyVal list, std::vector<std::string>& names, std::vector<Pos>& name_pos, int& variadic)
    {
        std::vector<ExprP> r;
        for (AnyVal x: items_of(list)) {
            if (code_of(x) == T::NAMED_ARG) {
                names.resize(r.size());
                name_pos.resize(r.size());
                names.push_back(ident(get(x, T::NAME)));
                name_pos.push_back(pos(x));
                r.push_back(expr(get(x, T::VALUE)));
                continue;
            }
            if (code_of(x) == T::VARIADIC_ARG) {
                variadic = int(r.size());
                x = get(x, T::VALUE);
            }
            if (!names.empty()) {
                names.push_back("");
                name_pos.push_back(pos(x));
            }
            r.push_back(expr(x));
        }
        return r;
    }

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
        if (code_of(tok) == T::QMARK_OP) {
            // jsonb's ?, ?| and ?&: a QMARK and its PIPE or AMP.
            return has(tok, T::OP) ? "?" + std::string(text_of(get(tok, T::OP))) : std::string("?");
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
        if (too_deep || stack_too_deep()) [[unlikely]] {
            too_deep = true;
            return node(EK::literal, p);
        }
        switch (code_of(n)) {
        case T::LIT_INT: return literal(Lit::integer, p, std::string(text_of(get(n, T::VALUE))));
        case T::LIT_DEC: return literal(Lit::decimal, p, std::string(text_of(get(n, T::VALUE))));
        case T::LIT_STR: {
            return literal(Lit::string, p, str_value(n));
        }
        case T::LIT_BIT: {
            // PB3: B'0101', X'1F' as bit_in's input ("b0101", "x1F").
            const auto t = text_of(get(n, T::VALUE));
            return literal(Lit::bitstr, p, std::string(1, char(std::tolower(static_cast<unsigned char>(t[0])))) + std::string(t.substr(2, t.size() - 3)));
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
            if (!qualified && (name == "current_date" || name == "current_timestamp" || name == "localtimestamp" || name == "localtime"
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
            e->star = has(n, T::STAR);   // x.*: x's whole row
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
            if (is_cmp(op) && is_cmp_node(get(n, T::LHS)) && !nonassoc) {
                // After the inner comparison's right side: the left's span ends past it.
                nonassoc.emplace(op_pos(get(get(n, T::LHS), T::RHS), a->pos), op);
            }
            // `a = b < ANY (...)`: the quantified comparison's operator meets this one
            // (gram.y's comparisons do not associate).
            if (is_cmp(op) && is_cmp_quantified(get(n, T::RHS))) nonassoc_at(op_pos(get(get(n, T::RHS), T::LHS), a->pos));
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
            // IS DISTINCT FROM's errors at its IS, as PostgreSQL's.
            auto e = node(EK::is, has(n, T::RHS) ? op_pos(get(n, T::LHS), a->pos) : a->pos);
            auto what = op_text(get(n, T::OP));
            {
                // IS DISTINCT FROM's right side ends before another IS (gram.y's
                // %nonassoc IS): `a IS DISTINCT FROM b IS NULL` is a syntax error.
                AnyVal l = get(n, T::LHS);
                if (code_of(l) == T::IS && has(l, T::RHS) && !nonassoc) {
                    const Pos at = op_pos(l, a->pos);
                    std::string word;
                    for (size_t i = at; i < src_.size() && std::isalpha(static_cast<unsigned char>(src_[i])); i++) word += char(std::toupper(src_[i]));
                    nonassoc.emplace(at, word);
                }
            }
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
                // op ANY | ALL (an array); at the operator, as gram.y's @2
                // (Q-R22: at the left operand).
                auto e = node(EK::any_array, op_pos(get(n, T::LHS), a->pos));
                e->op = op_text(get(n, T::OP));
                // [NOT] LIKE | ILIKE ANY (...): the operators ~~, ~~*, !~~, !~~*.
                if (e->op == "like" || e->op == "ilike") {
                    e->op = std::string(has(n, T::NEG) ? "!" : "") + (e->op == "like" ? "~~" : "~~*");
                }
                e->text = op_text(get(n, T::ALL)) == "all" ? "all" : "any";
                e->args.push_back(std::move(a));
                e->args.push_back(expr(get(n, T::RHS)));
                return e;
            }
            auto e = node(EK::in_query, op_pos(get(n, T::LHS), a->pos));
            e->op = op_text(get(n, T::OP));
            e->text = op_text(get(n, T::ALL)) == "all" ? "all" : "any";
            e->args.push_back(std::move(a));
            e->query = query(get(n, T::QUERY));
            return e;
        }
        case T::BETWEEN: case T::IN_QUERY: case T::IN_LIST: case T::LIKE: {
            auto a = expr(get(n, T::LHS));
            const int32_t c = code_of(n);
            // BETWEEN and LIKE do not associate with each other or IN: `a LIKE b NOT IN
            // (...)`. An IN ends at its ')', which binds tighter: `a IN (b) BETWEEN ...` is one.
            if (code_of(get(n, T::LHS)) == T::BETWEEN || code_of(get(n, T::LHS)) == T::LIKE) {
                nonassoc_at(end_of(get(n, T::LHS), a->pos));
            }
            if (c == T::BETWEEN) {
                // The lower bound is a b_expr: no ANY or ALL.
                AnyVal lo;
                for (AnyVal x: items_of(get(n, T::ARGS))) {
                    lo = x;
                    break;
                }
                if (!lo.is_null() && code_of(lo) == T::QUANTIFIED) {
                    Pos at = op_pos(get(lo, T::LHS), a->pos);
                    while (at < src_.size() && std::strchr("<>=! \t\n\r", src_[at])) at++;
                    nonassoc_at(at);
                }
            }
            // BETWEEN's, IN (query)'s and LIKE's errors at the keyword (gram.y's
            // @2; Q-R22: an IN's and a LIKE's at the left operand).
            auto e = node(c == T::BETWEEN ? EK::between : c == T::IN_QUERY ? EK::in_query : c == T::IN_LIST ? EK::in_list : EK::like,
                          c != T::IN_LIST ? op_pos(get(n, T::LHS), a->pos) : a->pos);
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
            else if (op_text(get(n, T::OP)) == "similar") {
                // gram.y's: a [NOT] SIMILAR TO p [ESCAPE e] is a ~ similar_to_escape(p[, e]).
                auto e2 = node(EK::binary, e->pos);
                e2->op = e->negated ? "!~" : "~";
                e2->args.push_back(std::move(e->args[0]));
                std::vector<ExprP> fa;
                fa.push_back(expr(get(n, T::RHS)));
                if (has(n, T::ESCAPE)) fa.push_back(expr(get(n, T::ESCAPE)));
                e2->args.push_back(func("similar_to_escape", e->pos, std::move(fa)));
                return e2;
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
            e->op_pos = has(n, T::OP) ? op_pos(get(n, T::VALUE), p) : p;   // ::, after the operand
            e->type = type(get(n, T::TYPE));
            interval_fields(e->type, get(n, T::RHS));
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
            if (xs.size() == 1) {
                xs[0]->parens = true;
                return xs[0];
            }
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
            if (has(n, T::OP)) e->star = true;   // (x).*: the select list's (G3c)
            else e->text = ident(get(n, T::NAME));
            return e;
        }
        case T::AT_TIME_ZONE: {
            // G9: timezone(zone, x), AT LOCAL's timezone(x) (PostgreSQL's
            // rewrite), at AT.
            auto base = expr(get(n, T::VALUE));
            const Pos at = op_pos(get(n, T::VALUE), base->pos);
            std::vector<ExprP> args;
            if (has(n, T::RHS)) args.push_back(expr(get(n, T::RHS)));
            args.push_back(std::move(base));
            auto e = func("timezone", at, std::move(args));
            e->qual = "pg_catalog";   // its errors name pg_catalog.timezone
            return e;
        }
        case T::COLLATE: {
            auto base = expr(get(n, T::VALUE));
            // At COLLATE, PostgreSQL's errors' position.
            auto e = node(EK::collate, op_pos(get(n, T::VALUE), base->pos));
            e->args.push_back(std::move(base));
            e->text = collation_text(get(n, T::NAME));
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
        case T::JSON_CTOR: return json_ctor(n, p);
        case T::JSON_FUNC: return json_func(n, p);
        case T::IS_JSON: {
            auto a = expr(get(n, T::LHS));
            auto e = node(EK::is_json, a->pos);
            e->negated = has(n, T::NEG);
            e->json = std::make_shared<JsonClause>();
            e->json->form = has(n, T::KIND) ? lower(text_of(get(n, T::KIND))) : "value";
            if (has(n, T::UNIQUE)) e->json->unique = lower(text_of(get(get(n, T::UNIQUE), T::VALUE))) == "with";
            e->args.push_back(std::move(a));
            return e;
        }
        case T::FUNC: return call(n, p);
        default: return literal(Lit::null, p, "NULL");   // not an expression: the grammar's bug
        }
    }

    // SQL/JSON's constructors (J4.1): EK::json_ctor, the binder makes them.
    JsonFormat json_format(AnyVal f)
    {
        JsonFormat r;
        if (f.is_null()) return r;
        r.json = true;
        r.pos = pos(f);
        if (has(f, T::VALUE)) {
            r.encoding = lower(ident(get(f, T::VALUE)));
            r.enc_pos = pos(get(f, T::VALUE));
        }
        return r;
    }

    // JSON_EXISTS, JSON_VALUE, JSON_QUERY (J4.2).
    // JSON_TABLE (J4.3): a FROM's function json_table, gram.y's checks.
    TableRefP json_table(AnyVal n)
    {
        auto t = std::make_shared<TableRef>();
        t->pos = pos(n);
        t->kind = TableRef::K::function;
        t->name = "json_table";
        auto jt = std::make_shared<JsonTable>();
        AnyVal ctx = get(n, T::VALUE);
        jt->context = expr(get(ctx, T::VALUE));
        jt->format = json_format(get(ctx, T::FORMAT));
        jt->path = expr(get(n, T::RHS));
        if (has(n, T::NAME)) {
            jt->path_name = ident(get(n, T::NAME));
            jt->name_pos = pos(get(n, T::NAME));
        }
        for (AnyVal a: items_of(get(n, T::ARGS))) {
            AnyVal v = get(a, T::RHS);
            jt->passing.push_back(expr(get(v, T::VALUE)));
            jt->formats.push_back(json_format(get(v, T::FORMAT)));
            jt->names.push_back(ident(get(a, T::LHS)));
        }
        if (has(n, T::LHS)) {
            AnyVal b = get(get(n, T::LHS), T::RHS);
            jt->on_error.pos = pos(b);
            jt->on_error.kind = lower(text_of(get(b, T::OP)));
            if (jt->on_error.kind == "empty") jt->on_error.kind = "empty_array";
            if (jt->on_error.kind == "default") jt->on_error.def = 0;
        }
        jt->cols = json_table_cols(get(n, T::COLS), *jt);
        alias(*t, get(n, T::ALIAS));
        t->jtable = std::move(jt);
        return t;
    }

    std::vector<JsonTableCol> json_table_cols(AnyVal list, const JsonTable& jt)
    {
        std::vector<JsonTableCol> r;
        for (AnyVal c: items_of(list)) {
            JsonTableCol col;
            const auto op = has(c, T::OP) ? lower(text_of(get(c, T::OP))) : std::string{};
            if (op == "nested") {
                col.kind = JsonTableCol::K::nested;
                if (has(c, T::NAME)) {
                    col.name = ident(get(c, T::NAME));
                    col.pos = pos(get(c, T::NAME));
                }
                auto pe = expr(get(c, T::RHS));
                col.path = pe->text;
                col.path_pos = pe->pos;
                col.cols = json_table_cols(get(c, T::COLS), jt);
                r.push_back(std::move(col));
                continue;
            }
            col.name = ident(get(c, T::NAME));
            col.pos = pos(c);
            if (op == "ordinality") {
                col.kind = JsonTableCol::K::ordinality;
                r.push_back(std::move(col));
                continue;
            }
            col.kind = op == "exists" ? JsonTableCol::K::exists : JsonTableCol::K::value;
            // The column's function: its args[0] (the row's item) none.
            auto e = node(EK::json_ctor, col.pos);
            auto j = std::make_shared<JsonClause>();
            j->column = col.name;
            const auto fmt = json_format(get(c, T::FORMAT));
            j->form = op == "exists" ? "json_exists" : fmt.json ? "json_query" : "json_value";
            e->args.push_back(nullptr);
            j->formats.push_back(JsonFormat{});
            if (has(c, T::RHS)) e->args.push_back(expr(get(c, T::RHS)));
            else {
                // transformJsonTableColumn's default: '$."name"'.
                std::string path = "$.";
                json_escape(path, col.name);
                e->args.push_back(literal(Lit::string, col.pos, std::move(path)));
            }
            j->formats.push_back(JsonFormat{});
            for (size_t i = 0; i < jt.names.size(); i++) {
                e->args.push_back(nullptr);
                j->formats.push_back(jt.formats[i]);
                j->names.push_back(jt.names[i]);
            }
            j->returning = true;
            j->ret = type(get(c, T::TYPE));
            j->ret_pos = pos(get(c, T::TYPE));
            j->ret_format = fmt;
            if (has(c, T::KIND)) {
                const auto w = lower(text_of(get(get(c, T::KIND), T::VALUE)));
                j->wrapper = w == "without" ? 0 : w == "conditional" ? 2 : 1;
            }
            if (has(c, T::QUOTES)) j->quotes = lower(text_of(get(get(c, T::QUOTES), T::VALUE))) == "omit" ? 1 : 0;
            json_behaviors(get(c, T::LHS), *e, *j);
            e->json = std::move(j);
            col.fn = std::move(e);
            r.push_back(std::move(col));
        }
        return r;
    }

    void json_behaviors(AnyVal bs, Expr& e, JsonClause& j)
    {
        auto behavior = [&](AnyVal b, JsonClause::Behavior& out) {
            if (b.is_null()) return;
            out.pos = pos(b);
            out.kind = lower(text_of(get(b, T::OP)));
            if (out.kind == "empty") {
                out.kind = has(b, T::KIND) && lower(text_of(get(b, T::KIND))) == "object" ? "empty_object" : "empty_array";
            }
            if (out.kind == "default") {
                out.def = int(e.args.size());
                e.args.push_back(expr(get(b, T::VALUE)));
                j.formats.push_back(JsonFormat{});
            }
        };
        if (bs.is_null()) return;
        behavior(get(bs, T::LHS), j.on_empty);
        behavior(get(bs, T::RHS), j.on_error);
    }

    ExprP json_func(AnyVal n, Pos p)
    {
        auto e = node(EK::json_ctor, p);
        auto j = std::make_shared<JsonClause>();
        j->form = lower(text_of(get(n, T::OP)));
        AnyVal ctx = get(n, T::VALUE);
        e->args.push_back(expr(get(ctx, T::VALUE)));
        j->formats.push_back(json_format(get(ctx, T::FORMAT)));
        e->args.push_back(expr(get(n, T::RHS)));
        j->formats.push_back(JsonFormat{});
        for (AnyVal a: items_of(get(n, T::ARGS))) {
            AnyVal v = get(a, T::RHS);
            e->args.push_back(expr(get(v, T::VALUE)));
            j->formats.push_back(json_format(get(v, T::FORMAT)));
            j->names.push_back(ident(get(a, T::LHS)));
        }
        if (has(n, T::RETURNING)) {
            AnyVal r = get(n, T::RETURNING);
            j->returning = true;
            j->ret = type(get(r, T::TYPE));
            j->ret_pos = pos(get(r, T::TYPE));
            j->ret_format = json_format(get(r, T::FORMAT));
        }
        if (has(n, T::KIND)) {
            const auto w = lower(text_of(get(get(n, T::KIND), T::VALUE)));
            j->wrapper = w == "without" ? 0 : w == "conditional" ? 2 : 1;
        }
        if (has(n, T::QUOTES)) j->quotes = lower(text_of(get(get(n, T::QUOTES), T::VALUE))) == "omit" ? 1 : 0;
        json_behaviors(get(n, T::LHS), *e, *j);
        e->json = std::move(j);
        return e;
    }

    ExprP json_ctor(AnyVal n, Pos p)
    {
        auto e = node(EK::json_ctor, p);
        auto j = std::make_shared<JsonClause>();
        j->form = lower(text_of(get(n, T::OP)));
        auto arg = [&](AnyVal a) {
            if (code_of(a) == T::JSON_ARG) {
                e->args.push_back(expr(get(a, T::VALUE)));
                j->formats.push_back(json_format(get(a, T::FORMAT)));
            }
            else {
                e->args.push_back(expr(a));
                j->formats.push_back(JsonFormat{});
            }
        };
        auto kv = [&](AnyVal a) {
            e->args.push_back(expr(get(a, T::LHS)));
            j->formats.push_back(JsonFormat{});
            arg(get(a, T::RHS));
        };
        AnyVal args = get(n, T::ARGS);
        if (!args.is_null()) {
            if (code_of(args) == T::JSON_KV) kv(args);
            else if (code_of(args) == T::LIST) {
                for (AnyVal a: items_of(args)) {
                    if (code_of(a) == T::JSON_KV) kv(a);
                    else arg(a);
                }
            }
            else arg(args);
        }
        if (has(n, T::QUERY)) e->query = query(get(n, T::QUERY));
        j->format = json_format(get(n, T::FORMAT));
        if (has(n, T::NULLS)) j->absent = lower(text_of(get(get(n, T::NULLS), T::VALUE))) == "absent";
        if (has(n, T::UNIQUE)) j->unique = lower(text_of(get(get(n, T::UNIQUE), T::VALUE))) == "with";
        if (has(n, T::RETURNING)) {
            AnyVal r = get(n, T::RETURNING);
            j->returning = true;
            j->ret = type(get(r, T::TYPE));
            j->ret_pos = pos(get(r, T::TYPE));
            j->ret_format = json_format(get(r, T::FORMAT));
        }
        e->agg_order = order(get(n, T::ORDER));
        e->filter = opt_expr(get(n, T::FILTER));
        if (has(n, T::OVER)) e->over = window(get(n, T::OVER));
        e->json = std::move(j);
        return e;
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
        if (name == "collation" && schema.empty()) name = "pg_collation_for";   // G15: COLLATION FOR (x)
        std::vector<std::string> arg_names;
        std::vector<Pos> arg_name_pos;
        int variadic = -1;
        auto args = call_args(get(n, T::ARGS), arg_names, arg_name_pos, variadic);
        AnyVal tail = get(n, T::TAIL);
        if (!tail.is_null()) {
            // SQL's forms: substring(s FROM a FOR b) as substring(s, a, b), position(a IN s)
            // as strpos(s, a).
            const auto kw = lower(text_of(get(tail, T::OP)));
            auto a = expr(get(tail, T::LHS));
            if (kw == "placing" && name == "overlay" && args.size() == 1) {
                // PB3: overlay(s, r, a[, b]).
                args.push_back(std::move(a));
                args.push_back(expr(get(tail, T::RHS)));
                if (has(tail, T::VALUE)) args.push_back(expr(get(tail, T::VALUE)));
                return func("overlay", p, std::move(args));
            }
            if (kw == "in" && name == "position" && args.size() == 1) {
                return func("position", p, {std::move(a), std::move(args[0])});   // PostgreSQL's position(text, text): strpos
            }
            if (kw != "in" && name == "substring" && args.size() == 1) {
                if (kw == "from" || kw == "similar") {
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
        if (name == "normalize" && schema.empty() && args.size() == 2 && args[1]->kind == EK::column && args[1]->qual.empty()) {
            // G15: NORMALIZE(s, form): the form a word (gram.y's unicode_normal_form).
            const std::string f = lower(args[1]->text);
            if (f == "nfc" || f == "nfd" || f == "nfkc" || f == "nfkd") args[1] = literal(Lit::string, args[1]->pos, f);
        }
        auto e = func(std::move(name), p, std::move(args));
        e->arg_names = std::move(arg_names);
        e->arg_name_pos = std::move(arg_name_pos);
        e->variadic = variadic;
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
        w->pos = pos(n);
        if (has(n, T::TARGET)) {
            w->ref = ident(get(n, T::TARGET));
            w->bare = true;
            return w;
        }
        if (has(n, T::NAME)) w->ref = ident(get(n, T::NAME));
        w->partition = exprs(get(n, T::PARTITION));
        w->order = order(get(n, T::ORDER));
        AnyVal f = get(n, T::FRAME);
        if (!f.is_null()) {
            const auto mode = lower(text_of(get(f, T::OP)));
            w->mode = mode == "rows" ? FrameMode::rows : mode == "range" ? FrameMode::range : FrameMode::groups;
            w->start = bound(get(f, T::LHS));
            if (has(f, T::RHS)) {
                w->end = bound(get(f, T::RHS));
                w->between = true;
            }
            if (has(f, T::KIND)) {   // EXCLUDE's
                const auto x = lower(text_of(get(get(f, T::KIND), T::VALUE)));
                w->exclude = x == "current" ? 'c' : x == "group" ? 'g' : x == "ties" ? 't' : 0;
            }
        }
        return w;
    }

    FrameBound bound(AnyVal n)
    {
        const auto op = lower(text_of(get(n, T::OP)));
        const bool preceding = lower(text_of(get(n, T::KIND))) == "preceding";
        const uint32_t at = uint32_t(pos(n));
        if (op == "current") return FrameBound{BoundKind::current, nullptr, at};
        if (op == "unbounded") {
            return FrameBound{preceding ? BoundKind::unbounded_preceding : BoundKind::unbounded_following, nullptr, at};
        }
        return FrameBound{preceding ? BoundKind::preceding : BoundKind::following, expr(get(n, T::VALUE)), at};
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
        // X-R10: a chain of 20000 UNIONs recursed here, unchecked, past the stack.
        if (too_deep || stack_too_deep()) [[unlikely]] {
            too_deep = true;
            auto q = std::make_shared<Query>();
            q->pos = pos(n);
            return q;
        }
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

    // A WITH clause's CTEs; a data-modifying statement's as a statement (G6).
    std::vector<Cte> ctes(AnyVal with)
    {
        std::vector<Cte> r;
        for (AnyVal c: items_of(get(with, T::ITEMS))) {
            const AnyVal body = get(c, T::QUERY);
            const auto k = code_of(body);
            Cte x{ident(get(c, T::NAME)), names(get(c, T::COLS)), nullptr, nullptr, pos(c)};
            if (k == T::INSERT || k == T::UPDATE || k == T::DELETE || k == T::MERGE) x.dml = stmt(body);
            else x.query = query(body);
            r.push_back(std::move(x));
        }
        return r;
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
            q->with = ctes(with);
        }
        q->order = order(get(n, T::ORDER));
        for (AnyVal l: limits) {
            switch (code_of(l)) {
            case T::OFFSET_N: q->offset = expr(get(l, T::VALUE)); break;
            case T::FETCH_ONE: q->limit = literal(Lit::integer, pos(l), "1"); q->with_ties = false; break;
            case T::FETCH_TIES:
                q->limit = has(l, T::VALUE) ? expr(get(l, T::VALUE)) : literal(Lit::integer, pos(l), "1");
                q->with_ties = true;
                break;
            default: q->limit = opt_expr(get(l, T::VALUE)); q->with_ties = false; break;   // LIMIT ALL: none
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
        // TABLE name: SELECT *; SELECT with no items (G2): no columns.
        if (has(n, T::STAR)) q->items.push_back(SelectItem{nullptr, {}, true, {}});
        else q->items = select_items(get(n, T::ITEMS));
        for (AnyVal t: items_of(get(n, T::FROM))) q->from.push_back(table(t));
        q->where = opt_expr(get(n, T::WHERE));
        group_by(*q, get(n, T::GROUP));
        q->having = opt_expr(get(n, T::HAVING));
        for (AnyVal wn: items_of(get(n, T::TARGET))) {
            auto w = window(get(wn, T::VALUE));   // its place: its '(' (PostgreSQL's)
            q->windows.emplace_back(ident(get(wn, T::NAME)), std::move(w));
        }
        return q;
    }

    std::vector<SelectItem> select_items(AnyVal list)
    {
        std::vector<SelectItem> r;
        for (AnyVal i: items_of(list)) {
            if (code_of(i) == T::STAR_ITEM) {
                std::string q = has(i, T::QUAL) ? ident(get(i, T::QUAL)) : std::string{};
                if (has(i, T::SCHEMA)) q = ident(get(i, T::SCHEMA)) + "." + q;
                r.push_back(SelectItem{nullptr, {}, true, std::move(q), pos(i)});
            }
            else if (AnyVal v = get(i, T::VALUE); code_of(v) == T::COLUMN && has(v, T::STAR)) {
                // t.*: its columns (PostgreSQL's target list expansion).
                r.push_back(SelectItem{nullptr, {}, true, ident(get(v, T::NAME)), pos(i)});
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
        if (has(a, T::NAME)) t.alias = ident(get(a, T::NAME));
        t.col_aliases = names(get(a, T::COLS));
        if (has(a, T::ITEMS)) {
            t.has_col_defs = true;
            for (AnyVal c: items_of(get(a, T::ITEMS))) {
                if (!t.col_defs_pos) t.col_defs_pos = pos(c);
                TableRef::ColDef d;
                d.name = ident(get(c, T::NAME));
                d.type = type(get(c, T::TYPE));
                if (has(c, T::RHS)) {
                    d.type.collation = collation_text(get(get(c, T::RHS), T::NAME));
                    d.type.coll_pos = pos(get(c, T::RHS));
                }
                t.col_defs.push_back(std::move(d));
            }
        }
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
        case T::JSON_TABLE: return json_table(n);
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
                t->args = call_args(get(get(n, T::ARGS), T::ARGS), t->arg_names, t->arg_name_pos, t->variadic);
            }
            t->ordinality = has(n, T::OP);
            t->only = has(n, T::KIND);   // P1b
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

    // COPY (docs/sql-copy-design.md): gram.y's CopyStmt, its options as DefElems.
    StmtP copy_stmt(AnyVal n)
    {
        auto s = make(SK::copy, n);
        auto c = std::make_shared<CopyDef>();
        c->from = lower(text_of(get(n, T::OP))) == "from";
        c->program = has(n, T::KIND);
        const AnyVal target = get(n, T::VALUE);
        if (code_of(target) == T::LIT_STR) c->file = str_value(target);
        else c->stdio = true;
        if (has(n, T::QUERY)) {
            s->inner = stmt(get(n, T::QUERY));
            // The query form's error is at its TO (gram.y's @5); the table form's has none
            // (@8, copy_delimiter, empty).
            Pos at = end_of(get(n, T::QUERY), s->pos);
            while (at < src_.size() && (std::isspace(static_cast<unsigned char>(src_[at])) || src_[at] == ')')) at++;
            c->program_stdio_pos = at;
        }
        else {
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            for (AnyVal x: items_of(get(n, T::COLS))) s->cols.push_back(ident(x));
            if (has(n, T::WHERE)) {
                c->where_pos = pos(get(n, T::WHERE));
                s->where = expr(get(get(n, T::WHERE), T::VALUE));
            }
        }
        // A name or keyword: a quoted one as written (Q-R21: its quotes were kept).
        auto word = [&](AnyVal v) { return ident(v); };
        auto arg = [&](CopyOpt& o, AnyVal v) {
            if (v.is_null()) return;
            if (code_of(v) == T::LIT_STR) {
                o.arg = CopyOpt::Arg::string;
                o.value = str_value(v);
            }
            else if (code_of(v) == T::LIST && has(v, T::VALUE)) {   // a signed number
                o.arg = CopyOpt::Arg::number;
                o.value = (has(v, T::OP) ? "-" : "") + std::string(text_of(get(v, T::VALUE)));
            }
            else if (code_of(v) == T::LIST) {
                o.arg = CopyOpt::Arg::list;
                for (AnyVal x: items_of(v)) o.list.push_back(code_of(x) == T::LIT_STR ? str_value(x) : word(x));
            }
            else if (text_of(v) == "*") {
                o.arg = CopyOpt::Arg::star;
            }
            else {
                o.arg = CopyOpt::Arg::word;
                o.value = word(v);
            }
        };
        auto old = [&](AnyVal o) {
            CopyOpt x;
            x.pos = pos(o);
            const auto w = lower(text_of(get(o, T::OP)));
            if (w == "binary" || w == "csv" || w == "json") {
                x.name = "format";
                x.arg = CopyOpt::Arg::string;
                x.value = w;
            }
            else if (w == "delimiters") {
                x.name = "delimiter";
                x.pos = pos(get(o, T::OP));
                arg(x, get(o, T::VALUE));
            }
            else if (w == "force") {
                const auto k = lower(text_of(get(o, T::NAME)));
                x.name = k == "quote" ? "force_quote" : k == "not" ? "force_not_null" : "force_null";
                const AnyVal v = get(o, T::VALUE);
                if (code_of(v) == T::LIST) {
                    x.arg = CopyOpt::Arg::list;
                    for (AnyVal i: items_of(v)) x.list.push_back(ident(i));
                }
                else {
                    x.arg = CopyOpt::Arg::star;
                }
            }
            else {
                x.name = w;
                arg(x, get(o, T::VALUE));
            }
            c->opts.push_back(std::move(x));
        };
        if (has(n, T::FORMAT)) old(get(n, T::FORMAT));
        if (has(n, T::TAIL)) old(get(n, T::TAIL));
        for (AnyVal o: items_of(get(n, T::ITEMS))) {
            if (has(o, T::OP)) {
                old(o);
                continue;
            }
            CopyOpt x;
            x.pos = pos(o);
            x.name = word(get(o, T::NAME));
            arg(x, get(o, T::VALUE));
            c->opts.push_back(std::move(x));
        }
        s->copy = std::move(c);
        return s;
    }

    // An ALTER TABLE's action (T-h; G2: one of several).
    void alter_action(Stmt& st, AnyVal a)
    {
        Stmt* s = &st;
        switch (code_of(a)) {
            case T::ALTER_PARTITION: {
                // P1d (E3): ATTACH PARTITION name FOR VALUES ... | DETACH PARTITION name [CONCURRENTLY | FINALIZE].
                s->alter_op = lower(text_of(get(a, T::OP)));
                std::tie(s->part_child_schema, s->part_child) = qname(get(a, T::NAME));
                if (has(a, T::VALUE)) s->part_bound = part_bound(get(a, T::VALUE));
                if (has(a, T::KIND)) s->part_detach = lower(text_of(get(a, T::KIND)));
                break;
            }
            case T::ADD_COLUMN: {
                s->alter_op = "add";
                s->column_if = has(a, T::IF_EXISTS);
                Constraints cs;
                s->columns.push_back(column(cs, get(a, T::VALUE), s->name));
                s->unique_keys = std::move(cs.keys);
                s->key_names = std::move(cs.key_names);
                s->key_includes = std::move(cs.includes);
                s->checks = std::move(cs.checks);
                s->has_pk = cs.has_pk;
                s->fkeys = std::move(cs.fkeys);
                break;
            }
            case T::ADD_CONSTRAINT: {
                // FK1: ADD [CONSTRAINT name] PRIMARY KEY | UNIQUE | CHECK | FOREIGN KEY.
                s->alter_op = "add_constraint";
                Constraints cs;
                table_constraint(cs, get(a, T::VALUE));
                if (has(a, T::NAME)) cs.name_last(ident(get(a, T::NAME)));
                for (auto& f: cs.fkeys) f.not_valid = f.not_valid || has(a, T::NEG);
                if (has(a, T::NEG) && cs.fkeys.empty() && cs.checks.empty()) {
                    // gram.y's processCASbits: at NOT VALID.
                    const auto at = text(a);
                    size_t off = size_t(pos(get(a, T::VALUE)) - pos(a)) + text(get(a, T::VALUE)).size();
                    while (off < at.size() && std::isspace(uint8_t(at[off]))) off++;
                    lowering_error("0A000", std::format("{} constraints cannot be marked NOT VALID", cs.has_pk ? "PRIMARY KEY" : "UNIQUE"),
                                   Pos(size_t(pos(a)) + off));
                }
                s->unique_keys = std::move(cs.keys);
                s->key_names = std::move(cs.key_names);
                s->key_includes = std::move(cs.includes);
                s->checks = std::move(cs.checks);
                s->has_pk = cs.has_pk;
                s->fkeys = std::move(cs.fkeys);
                s->constraint_text = std::string(text(get(a, T::VALUE)));
                s->not_valid = has(a, T::NEG);
                break;
            }
            case T::DROP_CONSTRAINT:
                s->alter_op = "drop_constraint";
                s->column_if = has(a, T::IF_EXISTS);
                s->column = ident(get(a, T::NAME));
                s->cascade = has(a, T::OP) && lower(text_of(get(a, T::OP))) == "cascade";
                break;
            case T::VALIDATE_CONSTRAINT:
                s->alter_op = "validate_constraint";
                s->column = ident(get(a, T::NAME));
                break;
            case T::ALTER_CONSTRAINT: {
                // FK3: its deferrability (PostgreSQL's: an attribute not
                // given is NOT DEFERRABLE, INITIALLY IMMEDIATE).
                s->alter_op = "alter_constraint";
                s->column = ident(get(a, T::NAME));
                FkDef f;
                f.pos = pos(a);
                CasSeen seen;
                for (AnyVal o: items_of(get(a, T::ITEMS))) {
                    const auto op = lower(text_of(get(o, T::OP)));
                    if (op == "valid") lowering_error("0A000", "constraints cannot be altered to be NOT VALID", pos(o));
                    if (op == "inherit") s->alter_op = "alter_constraint_inherit";
                    else cas_attr(f, o, seen, true);
                }
                if (f.deferred) f.deferrable = true;
                s->fkeys.push_back(std::move(f));
                break;
            }
            case T::ROW_SECURITY:
                // G16: ENABLE | DISABLE | [NO] FORCE ROW LEVEL SECURITY: target
                // "enable", "disable", "force", "no_force".
                s->alter_op = "row_security";
                s->target = lower(text_of(get(a, T::OP)));
                if (has(a, T::NEG)) s->target = "no_force";
                break;
            case T::SET_REL_OPTIONS:
                // SET | RESET (storage parameters): alter_op "set_reloptions" or
                // "reset_reloptions"; RESET's names only (gram.y's error).
                s->alter_op = lower(text_of(get(a, T::OP))) + "_reloptions";
                rel_options(*s, get(a, T::WITH));
                if (s->alter_op == "reset_reloptions") {
                    for (AnyVal o: items_of(get(a, T::WITH))) {
                        // PostgreSQL's message has no place.
                        if (has(o, T::VALUE) && !literal_error) {
                            literal_error = LiteralError{"42601", "RESET must not include values for parameters", {}, std::nullopt};
                        }
                    }
                }
                break;
            case T::ENABLE_TRIGGER: {
                // F5: ENABLE [ALWAYS | REPLICA] | DISABLE TRIGGER name | ALL | USER:
                // target the state, pg_trigger's tgenabled ('O', 'D', 'A', 'R');
                // column the trigger (empty: all of them).
                s->alter_op = "enable_trigger";
                const bool enable = lower(text_of(get(a, T::OP))) == "enable";
                const auto k = has(a, T::KIND) ? lower(text_of(get(a, T::KIND))) : std::string();
                s->target = !enable ? "D" : k == "always" ? "A" : k == "replica" ? "R" : "O";
                if (has(a, T::NAME)) {
                    s->column = ident(get(a, T::NAME));
                    if (s->column == "user" && text_of(get(get(a, T::NAME), T::VALUE)).front() != '"') s->column.clear();
                }
                break;
            }
            case T::DROP_COLUMN:
                s->alter_op = "drop";
                s->column_if = has(a, T::IF_EXISTS);
                s->column = ident(get(a, T::NAME));
                s->cascade = has(a, T::OP) && lower(text_of(get(a, T::OP))) == "cascade";
                break;
            case T::ALTER_COLUMN_TYPE: {
                // G2: the new type in a column's definition (columns[0]).
                s->alter_op = "type";
                s->column = ident(get(a, T::NAME));
                s->column_pos = pos(get(a, T::NAME));
                ColumnDef c;
                c.name = s->column;
                c.type = type(get(a, T::TYPE));
                if (has(a, T::RHS)) {   // G15
                    c.type.collation = collation_text(get(get(a, T::RHS), T::NAME));
                    c.type.coll_pos = pos(get(a, T::RHS));
                }
                s->type_pos = pos(get(a, T::TYPE));
                s->columns.push_back(std::move(c));
                s->using_expr = opt_expr(get(a, T::VALUE));
                break;
            }
            case T::ALTER_NOT_NULL:
                // G2: SET | DROP NOT NULL.
                s->alter_op = lower(text_of(get(a, T::OP))) == "set" ? "set_not_null" : "drop_not_null";
                // H-R7: SET STATISTICS n (the planner's; none here).
                if (lower(text_of(get(a, T::OP))) == "statistics") s->alter_op = "set_statistics";
                s->column = ident(get(a, T::NAME));
                break;
            case T::ALTER_GEN_EXPR:
                // G4: DROP EXPRESSION [IF EXISTS], SET EXPRESSION AS (expr).
                s->column = ident(get(a, T::NAME));
                if (has(a, T::VALUE)) {
                    s->alter_op = "set_expression";
                    s->default_ = expr(get(a, T::VALUE));
                }
                else {
                    s->alter_op = "drop_expression";
                    s->if_exists = has(a, T::IF_EXISTS);
                }
                break;
            case T::ALTER_DEFAULT:
                s->alter_op = "default";
                s->column = ident(get(a, T::NAME));
                if (has(a, T::VALUE)) s->default_ = expr(get(a, T::VALUE));
                break;
            case T::ALTER_IDENTITY: {
                // SQ3: ADD GENERATED ... AS IDENTITY [(options)], DROP IDENTITY
                // [IF EXISTS], SET GENERATED | SET option | RESTART together.
                s->column = ident(get(a, T::NAME));
                const auto op = has(a, T::OP) ? lower(text_of(get(a, T::OP))) : std::string();
                if (op == "add") {
                    s->alter_op = "identity_add";
                    const AnyVal c = get(a, T::VALUE);
                    s->identity = identity_kind(c);
                    for (AnyVal o: items_of(get(c, T::ITEMS))) s->seq.push_back(seq_opt(o));
                }
                else if (op == "drop") {
                    s->alter_op = "identity_drop";
                    s->column_if = has(a, T::IF_EXISTS);
                }
                else {
                    s->alter_op = "identity_set";
                    for (AnyVal o: items_of(get(a, T::ITEMS))) {
                        if (code_of(o) == T::IDENTITY_COL) s->identity = identity_kind(o);
                        else s->seq.push_back(seq_opt(o));
                    }
                }
                break;
            }
            default:
                s->alter_op = has(a, T::OP) ? "rename_constraint" : "rename";   // H-R2
                s->column = ident(get(a, T::NAME));
                s->target = ident(get(a, T::TARGET));
                break;
        }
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
            if (has(n, T::NAME)) {   // G13: EXPLAIN EXECUTE name(args)
                s->exec_name = ident(get(n, T::NAME));
                if (has(n, T::ARGS)) s->args = exprs(get(n, T::ARGS));
            }
            else {
                s->query = query(get(n, T::QUERY));
            }
            return s;
        }
        case T::MAINTENANCE: {
            auto s = make(SK::maintenance, n);
            s->object_kind = lower(text_of(get(n, T::OP)));
            if (s->object_kind == "analyse") s->object_kind = "analyze";
            if (s->object_kind == "reindex") {
                // PB5: CONCURRENTLY, as a word or an option (its Boolean value);
                // VERBOSE and TABLESPACE taken, another option 42601 at its place
                // (values' "!name", reloptions_pos).
                s->target = lower(text_of(get(n, T::VALUE)));
                s->concurrently = has(n, T::KIND);
                for (AnyVal o: items_of(get(n, T::ITEMS))) {
                    const std::string name = lower(text_of(get(o, T::NAME)));
                    std::string v = has(o, T::VALUE) ? lower(text_of(get(o, T::VALUE))) : "true";
                    if (v.size() >= 2 && v.front() == '\'') v = lower(string_value(v));
                    if (name == "concurrently") {
                        if (v == "true" || v == "on" || v == "1") s->concurrently = true;
                        else if (v == "false" || v == "off" || v == "0") s->concurrently = false;
                        else if (s->values.empty()) {
                            s->values.push_back("!" + name + "=" + v);
                            s->reloptions_pos = pos(o);
                        }
                    }
                    else if (name != "verbose" && name != "tablespace" && s->values.empty()) {
                        s->values.push_back("!" + name);
                        s->reloptions_pos = pos(o);
                    }
                }
            }
            if (has(n, T::NAME)) {
                // REINDEX TABLE | INDEX name: the relation; SCHEMA, DATABASE, SYSTEM: not one.
                const auto k = lower(text_of(get(n, T::VALUE)));
                s->target = k;
                if (k == "schema" || k == "database" || k == "system") s->name = ident(get(n, T::NAME));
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
        case T::COPY: return copy_stmt(n);
        case T::SET_CONSTRAINTS: {
            auto s = make(SK::set_constraints, n);
            if (has(n, T::OP)) s->object_kind = "all";
            else qnames(get(n, T::COLS), *s);
            s->target = lower(text_of(get(n, T::VALUE)));
            return s;
        }
        case T::SET_TRANSACTION: {
            auto s = make(SK::set_transaction, n);
            if (has(n, T::VALUE)) {   // X2: SET TRANSACTION SNAPSHOT 'id'
                s->object_kind = "snapshot";
                s->target = str_value(get(n, T::VALUE));
                return s;
            }
            s->or_replace = has(n, T::OP);
            s->values = txn_modes(get(n, T::ITEMS));
            return s;
        }
        case T::CREATE_TABLE: return create_table(n);
        case T::CREATE_INDEX: {
            auto s = make(SK::create_index, n);
            s->unique = has(n, T::UNIQUE);
            s->only = has(n, T::ALL);   // P1c2a: ON ONLY
            s->concurrently = has(n, T::VALUE);
            s->if_not_exists = has(n, T::IF_EXISTS);
            if (has(n, T::NAME)) s->name = ident(get(n, T::NAME));
            std::tie(s->table_schema, s->table) = qname(get(n, T::TABLE));
            // USING method; an opclass: identifiers, a quoted one's case kept
            // (Q-R25: "gin" was ""gin"", "JSONB_OPS" jsonb_ops); pg_catalog's
            // qualified, another schema's none (42704 of its name).
            if (has(n, T::OP)) s->object_kind = ident(get(n, T::OP));
            for (AnyVal c: items_of(get(n, T::COLS))) {
                // G10: an expression's key: its `cols` entry empty.
                if (has(c, T::RHS)) {
                    // G15: a key's COLLATE: the column's or the expression's under it.
                    ExprP base;
                    if (has(c, T::VALUE)) base = expr(get(c, T::VALUE));
                    else {
                        base = node(EK::column, pos(get(c, T::NAME)));
                        base->text = ident(get(c, T::NAME));
                    }
                    auto e = node(EK::collate, base->pos);   // PostgreSQL's error points at the key
                    e->args.push_back(std::move(base));
                    e->text = collation_text(get(get(c, T::RHS), T::NAME));
                    s->cols.emplace_back();
                    s->index_exprs.push_back(std::move(e));
                    s->index_pos.resize(s->index_exprs.size() - 1);
                    s->index_pos.push_back(pos(c));
                }
                else if (has(c, T::VALUE)) {
                    s->cols.emplace_back();
                    s->index_exprs.push_back(expr(get(c, T::VALUE)));
                    s->index_pos.resize(s->index_exprs.size() - 1);
                    s->index_pos.push_back(pos(c));
                }
                else {
                    s->cols.push_back(ident(get(c, T::NAME)));
                    s->index_exprs.push_back(nullptr);
                    s->index_pos.resize(s->index_exprs.size() - 1);   // H-R7: a column's errors' place
                    s->index_pos.push_back(pos(c));
                }
                // PostgreSQL's indoption: DESC 1, NULLS FIRST 2 (DESC's default).
                const bool desc = has(c, T::DESC) && lower(text_of(get(c, T::DESC))) == "desc";
                bool nulls_first = desc;
                if (has(c, T::NULLS)) nulls_first = lower(text_of(get(get(c, T::NULLS), T::OP))) == "first";
                s->index_options.push_back(int16_t((desc ? 1 : 0) | (nulls_first ? 2 : 0)));
                s->index_order_written.push_back(uint8_t((has(c, T::DESC) ? 1 : 0) | (has(c, T::NULLS) ? 2 : 0)));
                std::string oc;
                if (has(c, T::OP)) {
                    const AnyVal o = get(c, T::OP);
                    oc = ident(get(o, T::NAME));
                    if (has(o, T::SCHEMA)) {
                        const auto schema = ident(get(o, T::SCHEMA));
                        if (schema != "pg_catalog") oc = schema + "." + oc;
                    }
                    if (has(o, T::WITH)) {
                        // R2: its parameters, as reloptions are lowered.
                        Stmt params;
                        rel_options(params, get(o, T::WITH));
                        s->opclass_params.resize(s->opclasses.size() + 1);
                        s->opclass_params.back() = std::move(params.reloptions);
                    }
                }
                s->opclasses.push_back(std::move(oc));
            }
            rel_options(*s, get(n, T::WITH));
            s->where = opt_expr(get(n, T::WHERE));
            s->nulls_not_distinct = has(n, T::NULLS) && has(get(n, T::NULLS), T::NEG);   // H-R7
            for (AnyVal c: items_of(get(n, T::TAIL))) {   // PB4: INCLUDE's (the grammar's TAIL)
                s->index_include.push_back(has(c, T::NAME) ? ident(get(c, T::NAME)) : std::string());
                s->index_include_pos.push_back(pos(c));
                s->index_include_bad.push_back(has(c, T::VALUE) ? 1 : has(c, T::RHS) ? 2 : has(c, T::OP) ? 3 : has(c, T::DESC) ? 4
                                               : has(c, T::NULLS) ? 5 : 0);
            }
            return s;
        }
        case T::CREATE_VIEW: {
            auto s = make(SK::create_view, n);
            s->or_replace = has(n, T::OP);
            s->temp = has(n, T::KIND);
            if (s->temp && lower(text_of(get(n, T::KIND))) == "unlogged" && !literal_error) {   // H-R8: gram.y's
                literal_error = LiteralError{"0A000", "views cannot be unlogged because they do not have storage", {}, std::nullopt};
            }
            s->name_pos = pos(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->cols = names(get(n, T::COLS));
            rel_options(*s, get(n, T::WITH));   // H-R5
            if (has(n, T::VALUE)) {   // P1a: WITH [CASCADED | LOCAL] CHECK OPTION, DefineView's check_option
                const auto w = lower(text_of(get(get(n, T::VALUE), T::VALUE)));
                s->reloptions.emplace_back("check_option", w == "local" ? "local" : "cascaded");
            }
            if (auto qt = text(get(n, T::QUERY)); qt.data()) {
                s->query_at = uint32_t(qt.data() - src_.data());
                s->query_end = uint32_t(s->query_at + qt.size());
            }
            s->query = query(get(n, T::QUERY));
            return s;
        }
        case T::ALTER_VIEW_OPTS: {   // H-R5
            auto s = make(SK::alter_view_opts, n);
            if (has(n, T::KIND)) s->object_kind = "index";   // H-R7: ALTER INDEX
            s->if_exists = has(n, T::IF_EXISTS);
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->alter_op = lower(text_of(get(n, T::OP)));
            if (s->alter_op == "attach") {   // P1c2a: ALTER INDEX ... ATTACH PARTITION
                std::tie(s->part_child_schema, s->part_child) = qname(get(n, T::TARGET));
                return s;
            }
            rel_options(*s, get(n, T::WITH));
            if (s->alter_op == "reset") {
                for (AnyVal o: items_of(get(n, T::WITH))) {
                    if (has(o, T::VALUE) && !literal_error) {
                        literal_error = LiteralError{"42601", "RESET must not include values for parameters", {}, std::nullopt};
                    }
                }
            }
            return s;
        }
        case T::CREATE_SEQUENCE:
        case T::ALTER_SEQUENCE: {
            const bool create = code_of(n) == T::CREATE_SEQUENCE;
            auto s = make(create ? SK::create_sequence : SK::alter_sequence, n);
            s->temp = has(n, T::KIND);
            if (create) s->if_not_exists = has(n, T::IF_EXISTS);
            else s->if_exists = has(n, T::IF_EXISTS);
            s->name_pos = pos(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            for (AnyVal o: items_of(get(n, T::ITEMS))) s->seq.push_back(seq_opt(o));
            return s;
        }
        case T::CREATE_ENUM: {
            auto s = make(SK::create_type, n);
            s->object_kind = "enum";
            s->name_pos = pos(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            for (AnyVal l: items_of(get(n, T::ITEMS))) s->values.push_back(str_value(l));
            return s;
        }
        case T::CREATE_RANGE: {
            // G14: the options as columns (NAME the option's, TYPE its value).
            auto s = make(SK::create_type, n);
            s->object_kind = "range";
            s->name_pos = pos(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            for (AnyVal a: items_of(get(n, T::ITEMS))) {
                ColumnDef c;
                c.name = ident(get(a, T::NAME));
                if (has(a, T::TYPE)) c.type = type(get(a, T::TYPE));
                else c.type.name = "\x01value";   // H-R9: a number or a string: no option takes one
                s->columns.push_back(std::move(c));
            }
            return s;
        }
        case T::CREATE_COMPOSITE: {
            auto s = make(SK::create_type, n);
            s->object_kind = "composite";
            s->name_pos = pos(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            for (AnyVal a: items_of(get(n, T::ITEMS))) {
                ColumnDef c;
                c.name = ident(get(a, T::NAME));
                c.type = type(get(a, T::TYPE));
                if (has(a, T::RHS)) {
                    // G15: an attribute's COLLATE
                    c.type.collation = collation_text(get(get(a, T::RHS), T::NAME));
                    c.type.coll_pos = pos(get(a, T::RHS));
                }
                s->columns.push_back(std::move(c));
            }
            return s;
        }
        case T::CREATE_DOMAIN: {
            auto s = make(SK::create_type, n);
            s->object_kind = "domain";
            s->name_pos = pos(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            ColumnDef c;
            c.type = type(get(n, T::TYPE));
            s->type_pos = pos(get(n, T::TYPE));
            bool null = false;
            for (AnyVal it: items_of(get(n, T::ITEMS))) {
                const auto op = std::string(text_of(get(it, T::OP)));
                if (op == "default") {
                    if (c.default_) lowering_error("42601", "multiple default expressions", pos(it));
                    c.default_ = expr(get(it, T::VALUE));
                }
                else if (op == "collate") {   // G15
                    if (!c.type.collation.empty()) lowering_error("42601", "multiple COLLATE clauses not allowed", pos(it));
                    c.type.collation = collation_text(get(it, T::NAME));
                    c.type.coll_pos = pos(it);
                }
                else if (op == "not_null" || op == "null") {
                    if ((op == "null" && c.not_null) || (op == "not_null" && null)) {
                        lowering_error("42601", "conflicting NULL/NOT NULL constraints", pos(it));
                    }
                    (op == "null" ? null : c.not_null) = true;
                }
                else {
                    CheckDef d;
                    if (has(it, T::NAME)) d.name = ident(get(it, T::NAME));
                    d.expr = expr(get(it, T::VALUE));
                    s->checks.push_back(std::move(d));
                }
            }
            s->columns.push_back(std::move(c));
            return s;
        }
        case T::ALTER_DOMAIN: {
            auto s = make(SK::alter_type, n);
            s->object_kind = "domain";
            s->name_pos = pos(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->alter_op = std::string(text_of(get(n, T::OP)));
            if (s->alter_op == "set_default") {
                ColumnDef c;
                c.default_ = expr(get(n, T::VALUE));
                s->columns.push_back(std::move(c));
            }
            else if (s->alter_op == "add") {
                AnyVal it = get(n, T::VALUE);
                CheckDef d;
                if (has(it, T::NAME)) d.name = ident(get(it, T::NAME));
                d.expr = expr(get(it, T::VALUE));
                s->checks.push_back(std::move(d));
                s->not_valid = has(it, T::NEG);
            }
            if (has(n, T::TARGET)) s->target = ident(get(n, T::TARGET));
            if (has(n, T::RHS)) s->values.push_back(ident(get(n, T::RHS)));
            s->if_exists = has(n, T::IF_EXISTS);
            s->cascade = has(n, T::KIND) && lower(text_of(get(n, T::KIND))) == "cascade";
            return s;
        }
        case T::ALTER_TYPE_ATTR: {
            // H-R3: the first command the statement's, the rest in `more`.
            std::shared_ptr<Stmt> first;
            if (has(n, T::OP)) {   // RENAME ATTRIBUTE
                auto s = make(SK::alter_type, n);
                s->name_pos = pos(get(n, T::NAME));
                std::tie(s->schema, s->name) = qname(get(n, T::NAME));
                s->alter_op = "rename_attribute";
                s->column = ident(get(n, T::VALUE));
                s->target = ident(get(n, T::TARGET));
                return s;
            }
            for (AnyVal a: items_of(get(n, T::ITEMS))) {
                auto s = make(SK::alter_type, n);
                s->name_pos = pos(get(n, T::NAME));
                std::tie(s->schema, s->name) = qname(get(n, T::NAME));
                const auto op = lower(text_of(get(a, T::OP)));
                s->alter_op = op + "_attribute";
                s->if_exists = has(a, T::IF_EXISTS);
                ColumnDef c;
                AnyVal attr = op == "add" ? get(a, T::VALUE) : a;
                c.name = ident(get(attr, T::NAME));
                if (op == "add" || op == "type") {
                    c.type = type(get(attr, T::TYPE));
                    if (has(attr, T::RHS)) {
                        c.type.collation = collation_text(get(get(attr, T::RHS), T::NAME));
                        c.type.coll_pos = pos(get(attr, T::RHS));
                    }
                }
                s->column = c.name;
                if (op == "rename") s->target = ident(get(a, T::TARGET));
                s->columns.push_back(std::move(c));
                if (!first) first = s;
                else first->more.push_back(std::move(s));
            }
            return first;
        }
        case T::ALTER_TYPE_VALUE: {
            auto s = make(SK::alter_type, n);
            s->name_pos = pos(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            const bool add = lower(text_of(get(n, T::OP))) == "add";
            s->alter_op = add ? "add_value" : "rename_value";
            s->values.push_back(str_value(get(n, T::VALUE)));
            if (add) {
                s->if_not_exists = has(n, T::IF_EXISTS);
                if (AnyVal k = get(n, T::KIND); !k.is_null()) {
                    s->column = lower(text_of(get(k, T::OP)));
                    s->target = str_value(get(k, T::VALUE));
                }
            }
            else {
                s->target = str_value(get(n, T::TARGET));
            }
            return s;
        }
        case T::DROP: {
            const auto k = kind_word(get(n, T::KIND));
            if (k == "materialized view") {   // G11
                auto s = make(SK::drop_table, n);
                s->matview = true;
                s->if_exists = has(n, T::IF_EXISTS);
                qnames(get(n, T::COLS), *s);
                s->cascade = has(n, T::OP) && lower(text_of(get(n, T::OP))) == "cascade";
                return s;
            }
            if (k == "type" || k == "domain") {
                auto s = make(SK::drop_type, n);
                s->object_kind = k;
                s->if_exists = has(n, T::IF_EXISTS);
                qnames(get(n, T::COLS), *s);
                s->cascade = has(n, T::OP) && lower(text_of(get(n, T::OP))) == "cascade";
                return s;
            }
            auto s = make(k == "table" ? SK::drop_table : k == "index" ? SK::drop_index : k == "sequence" ? SK::drop_sequence
                          : k == "schema" ? SK::drop_schema : SK::drop_view, n);
            s->if_exists = has(n, T::IF_EXISTS);
            qnames(get(n, T::COLS), *s);
            s->cascade = has(n, T::OP) && lower(text_of(get(n, T::OP))) == "cascade";
            s->concurrently = has(n, T::ALL);   // P1c2a: DROP INDEX CONCURRENTLY
            return s;
        }
        case T::ALTER_RENAME: {
            auto s = make(SK::rename, n);
            s->object_kind = kind_word(get(n, T::KIND));
            s->if_exists = has(n, T::IF_EXISTS);
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->target = ident(get(n, T::TARGET));
            return s;
        }
        case T::ALTER_TABLE: {
            auto s = make(SK::alter_table, n);
            s->matview = has(n, T::KIND);   // G11: ALTER MATERIALIZED VIEW ... RENAME COLUMN
            s->if_exists = has(n, T::IF_EXISTS);
            s->only = has(n, T::ALL);   // P1c2b: ALTER TABLE ONLY
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            alter_action(*s, get(n, T::VALUE));
            // G2: several actions, each an ALTER TABLE of its own in the table's SQL.
            const auto rest = tom::elements(get(n, T::ITEMS));
            if (!rest.empty()) {
                const auto head = "ALTER TABLE " + std::string(text(get(n, T::NAME))) + " ";
                s->alter_text = head + std::string(text(get(n, T::VALUE)));
                for (AnyVal a: rest) {
                    auto m = make(SK::alter_table, n);
                    m->if_exists = s->if_exists;
                    m->only = s->only;
                    m->schema = s->schema;
                    m->name = s->name;
                    alter_action(*m, a);
                    m->alter_text = head + std::string(text(a));
                    s->more.push_back(std::move(m));
                }
            }
            return s;
        }
        case T::CREATE_SCHEMA: {
            auto s = make(SK::create_schema, n);
            s->if_not_exists = has(n, T::IF_EXISTS);
            if (has(n, T::TARGET)) s->target = role_spec(get(n, T::TARGET));   // G7: AUTHORIZATION
            // CREATE SCHEMA AUTHORIZATION r: the schema named as the role.
            s->name = has(n, T::NAME) ? ident(get(n, T::NAME)) : s->target;
            if (!has(n, T::NAME) && s->name.starts_with('\x01')) s->name.clear();   // the engine's: the role's name
            // P1c4: its elements, as statements (gram.y's schema_stmt kinds).
            if (has(n, T::ITEMS)) {
                for (AnyVal e: items_of(get(n, T::ITEMS))) {
                    auto x = stmt(e);
                    if (!x) continue;
                    const bool ok = x->kind == SK::create_table || x->kind == SK::create_view || x->kind == SK::create_index
                        || x->kind == SK::create_sequence || x->kind == SK::create_trigger || x->kind == SK::grant_priv;
                    if (!ok && !literal_error) {
                        literal_error = LiteralError{"42601", "syntax error in CREATE SCHEMA element", {}, std::nullopt};
                    }
                    s->more.push_back(std::move(x));
                }
                if (s->if_not_exists && !s->more.empty() && !literal_error) {
                    literal_error = LiteralError{"0A000", "CREATE SCHEMA IF NOT EXISTS cannot include schema elements", {}, std::nullopt};
                }
            }
            return s;
        }
        case T::CREATE_ROLE: case T::ALTER_ROLE: case T::DROP_ROLE: {
            const auto k = code_of(n);
            auto s = make(k == T::CREATE_ROLE ? SK::create_role : k == T::ALTER_ROLE ? SK::alter_role : SK::drop_role, n);
            s->object_kind = lower(text_of(get(get(n, T::KIND), T::VALUE)));
            if (k == T::DROP_ROLE) {
                s->if_exists = has(n, T::IF_EXISTS);
                for (AnyVal r: items_of(get(n, T::ITEMS))) s->names.push_back(role_spec(r));
                return s;
            }
            // CL5: ALTER ROLE ALL ... SET: no name.
            if (k != T::ALTER_ROLE || !has(n, T::OP)) {
                s->name = k == T::CREATE_ROLE ? ident(get(n, T::NAME)) : role_spec(get(n, T::NAME));
                s->name_pos = pos(get(n, T::NAME));
            }
            if (has(n, T::TARGET)) {
                s->alter_op = "rename";
                s->target = ident(get(n, T::TARGET));
            }
            if (has(n, T::VALUE)) {
                s->alter_op = "set";
                s->inner = stmt(get(n, T::VALUE));
            }
            for (AnyVal o: items_of(get(n, T::ITEMS))) s->role_opts.push_back(role_opt(o));
            return s;
        }
        case T::GRANT_ROLE: case T::REVOKE_ROLE: {
            const bool grant = code_of(n) == T::GRANT_ROLE;
            auto s = make(grant ? SK::grant_role : SK::revoke_role, n);
            for (AnyVal r: items_of(get(n, T::COLS))) s->names.push_back(ident(r));
            for (AnyVal r: items_of(get(n, T::ITEMS))) s->values.push_back(role_spec(r));
            if (has(n, T::TARGET)) s->target = role_spec(get(n, T::TARGET));
            if (grant) {
                for (AnyVal o: items_of(get(n, T::VALUE))) s->role_opts.push_back(role_opt(o));
            }
            else {
                if (has(n, T::OP)) s->alter_op = lower(text_of(get(get(n, T::OP), T::VALUE)));
                s->cascade = has(n, T::KIND) && lower(text_of(get(n, T::KIND))) == "cascade";
            }
            return s;
        }
        case T::GRANT_PRIV: case T::REVOKE_PRIV: {
            const bool grant = code_of(n) == T::GRANT_PRIV;
            auto s = make(grant ? SK::grant_priv : SK::revoke_priv, n);
            for (AnyVal p: items_of(get(n, T::ITEMS))) {
                PrivSpec x;
                x.pos = pos(p);
                if (has(p, T::VALUE)) {
                    const AnyVal w = get(p, T::VALUE);
                    x.word = code_of(w) == T::WORD ? std::string(text_of(get(w, T::VALUE))) : ident(w);
                }
                else {
                    x.word = "all";
                }
                for (AnyVal c: items_of(get(p, T::COLS))) x.cols.push_back(ident(c));
                s->privs.push_back(std::move(x));
            }
            const AnyVal k = get(n, T::KIND);
            s->object_kind = has(k, T::OP) ? lower(text_of(get(k, T::OP))) : "table";
            if (has(k, T::NAME)) s->object_kind = "all " + s->object_kind;
            for (AnyVal o: items_of(get(k, T::ITEMS))) {
                if (code_of(o) == T::FN_SIG) {
                    s->fn_refs.push_back(fn_ref(o));
                }
                else if (code_of(o) == T::QNAME) {
                    auto [sc, nm] = qname(o);
                    s->schemas.push_back(std::move(sc));
                    s->names.push_back(std::move(nm));
                }
                else {
                    s->schemas.emplace_back();
                    s->names.push_back(ident(o));
                }
            }
            for (AnyVal r: items_of(get(n, T::VALUE))) s->values.push_back(role_spec(r));
            if (has(n, T::TARGET)) s->target = role_spec(get(n, T::TARGET));
            if (grant) s->grant_option = has(n, T::OP);
            else {
                if (has(n, T::OP)) s->alter_op = "grant option";
                s->cascade = has(n, T::NAME) && lower(text_of(get(n, T::NAME))) == "cascade";
            }
            return s;
        }
        case T::ALTER_DEFAULT_PRIVS: {
            auto s = make(SK::alter_default_privs, n);
            for (AnyVal o: items_of(get(n, T::ITEMS))) {
                const bool role = text_of(get(o, T::OP)) == "role";
                for (AnyVal r: items_of(get(o, T::ITEMS))) {
                    if (role) s->names.push_back(role_spec(r));
                    else s->schemas.push_back(ident(r));
                }
            }
            s->inner = stmt(get(n, T::VALUE));
            return s;
        }
        case T::REASSIGN_OWNED: case T::DROP_OWNED: {
            const bool re = code_of(n) == T::REASSIGN_OWNED;
            auto s = make(re ? SK::reassign_owned : SK::drop_owned, n);
            for (AnyVal r: items_of(get(n, T::ITEMS))) s->names.push_back(role_spec(r));
            if (re) s->target = role_spec(get(n, T::TARGET));
            else s->cascade = has(n, T::OP) && lower(text_of(get(n, T::OP))) == "cascade";
            return s;
        }
        case T::CREATE_MATVIEW: {
            if (has(n, T::KIND)) {   // H-R7: CREATE UNLOGGED MATERIALIZED VIEW
                const auto w = std::string(text_of(get(n, T::KIND)));
                if (lower(w) != "unlogged") {   // gram.y's: at MATERIALIZED
                    lowering_error("42601", std::format("syntax error at or near \"{}\"", text_of(get(n, T::OP))),
                                   token_pos(n, get(n, T::OP), 0));
                }
                else if (!literal_error) literal_error = LiteralError{"0A000", "materialized views cannot be unlogged", {}, std::nullopt};
                return make(SK::create_table, n);
            }
            // G11: a CREATE TABLE ... AS of a materialized view.
            auto s = make(SK::create_table, n);
            s->matview = true;
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->name_pos = pos(get(n, T::NAME));
            s->if_not_exists = has(n, T::IF_EXISTS);
            s->names = names(get(n, T::COLS));
            rel_options(*s, get(n, T::WITH));
            s->query = query(get(n, T::QUERY));
            s->no_data = has(n, T::OP) && lower(text_of(get(get(n, T::OP), T::VALUE))) == "no";
            return s;
        }
        case T::REFRESH_MATVIEW: {
            auto s = make(SK::refresh_matview, n);
            s->concurrently = has(n, T::OP);
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->name_pos = pos(get(n, T::NAME));
            s->no_data = has(n, T::VALUE) && lower(text_of(get(get(n, T::VALUE), T::VALUE))) == "no";
            return s;
        }
        case T::COMMENT_ON: {
            // G10: the object, then the text (NULL: none).
            auto s = make(SK::comment_on, n);
            const AnyVal t = get(n, T::OP);
            s->object_kind = lower(text_of(get(t, T::OP)));
            if (s->object_kind == "materialized") s->object_kind = "materialized view";   // G11
            if (has(t, T::DESC)) s->object_kind = "text search " + s->object_kind;      // FTS3
            if (has(t, T::COLS)) {
                s->names = names(get(t, T::COLS));
                s->name_pos = pos(get(t, T::COLS));
            }
            else if (has(t, T::VALUE)) {
                s->fn_refs.push_back(fn_ref(get(t, T::VALUE)));
            }
            else if (has(t, T::TABLE)) {
                s->name = ident(get(t, T::NAME));
                std::tie(s->table_schema, s->table) = qname(get(t, T::TABLE));
                s->name_pos = pos(get(t, T::TABLE));
                if (has(t, T::KIND)) s->alter_op = "domain";
            }
            else if (code_of(get(t, T::NAME)) == T::QNAME || s->object_kind == "table" || s->object_kind == "index"
                     || s->object_kind == "materialized view"
                     || s->object_kind == "view" || s->object_kind == "sequence" || s->object_kind == "type" || s->object_kind == "domain"
                     || s->object_kind == "collation" || s->object_kind.starts_with("text search ")) {
                std::tie(s->schema, s->name) = qname(get(t, T::NAME));
                s->name_pos = pos(get(t, T::NAME));
            }
            else {
                s->name = ident(get(t, T::NAME));
                s->name_pos = pos(get(t, T::NAME));
            }
            const AnyVal txt = get(n, T::RHS);
            if (code_of(txt) == T::LIT_STR) s->values.push_back(str_value(txt));
            return s;
        }
        case T::ALTER_OWNER: {
            auto s = make(SK::alter_owner, n);
            const AnyVal k = get(n, T::KIND);
            s->object_kind = (has(k, T::OP) ? "materialized " : "") + lower(text_of(get(k, T::VALUE)));
            s->if_exists = has(n, T::IF_EXISTS);
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->name_pos = pos(get(n, T::NAME));
            s->target = role_spec(get(n, T::TARGET));
            return s;
        }
        case T::CREATE_FUNCTION: {
            auto s = make(SK::create_function, n);
            s->or_replace = has(n, T::OP);
            s->name_pos = pos(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            auto f = std::make_shared<FnDef>();
            f->pos = pos(n);
            f->kind = lower(text_of(get(n, T::KIND))) == "procedure" ? 'p' : 'f';
            for (AnyVal a: items_of(get(n, T::COLS))) f->args.push_back(fn_arg(a));
            if (has(n, T::TYPE)) {
                AnyVal r = get(n, T::TYPE);
                f->has_returns = true;
                const auto op = has(r, T::OP) ? lower(text_of(get(r, T::OP))) : std::string();
                if (op == "table") {
                    f->returns_table = true;
                    f->setof = true;
                    for (AnyVal c: items_of(get(r, T::COLS))) f->table.push_back(fn_arg(c));
                }
                else {
                    f->setof = op == "setof";
                    f->ret = type(get(r, T::TYPE));
                    f->ret_pos = pos(get(r, T::TYPE));
                }
            }
            for (AnyVal o: items_of(get(n, T::ITEMS))) fn_opt(*f, o);
            s->fn = std::move(f);
            return s;
        }
        case T::DROP_FUNCTION: {
            auto s = make(SK::drop_function, n);
            s->object_kind = lower(text_of(get(n, T::KIND)));
            s->if_exists = has(n, T::IF_EXISTS);
            for (AnyVal r: items_of(get(n, T::ITEMS))) s->fn_refs.push_back(fn_ref(r));
            s->cascade = has(n, T::OP) && lower(text_of(get(n, T::OP))) == "cascade";
            return s;
        }
        case T::ALTER_FUNCTION: {
            auto s = make(SK::alter_function, n);
            s->object_kind = lower(text_of(get(n, T::KIND)));
            s->fn_refs.push_back(fn_ref(get(n, T::NAME)));
            if (has(n, T::OP)) {
                const auto op = lower(text_of(get(n, T::OP)));
                s->alter_op = op == "rename" ? "rename" : op == "schema" ? "schema" : "owner";
                // N-R9: OWNER TO CURRENT_USER | SESSION_USER (a role specification).
                s->target = s->alter_op == "owner" ? role_spec(get(n, T::TARGET)) : ident(get(n, T::TARGET));
            }
            else {
                s->alter_op = "options";
                auto f = std::make_shared<FnDef>();
                f->pos = pos(n);
                for (AnyVal o: items_of(get(n, T::ITEMS))) fn_opt(*f, o);
                s->fn = std::move(f);
            }
            return s;
        }
        case T::CREATE_TRIGGER: {
            auto s = make(SK::create_trigger, n);
            s->or_replace = has(n, T::OP);
            std::tie(s->schema, s->name) = qname(get(n, T::TABLE));
            s->name_pos = pos(get(n, T::TABLE));
            auto t = std::make_shared<TriggerDef>();
            t->pos = pos(n);
            t->name = ident(get(n, T::NAME));
            t->constraint = has(n, T::NEG);
            {
                AnyVal k = get(n, T::KIND);
                t->timing = code_of(k) == T::LIST ? 'i' : lower(text_of(k)) == "before" ? 'b' : 'a';
            }
            for (AnyVal e: items_of(get(n, T::ITEMS))) {
                const auto op = lower(text_of(get(e, T::OP)));
                const uint8_t bit = op == "insert" ? TrigInsert : op == "delete" ? TrigDelete : op == "update" ? TrigUpdate : TrigTruncate;
                // gram.y's TriggerEvents: an event twice, its yyerror's token
                // (UPDATE's reduced at the token after it, its lookahead).
                if (t->events & bit) {
                    const auto et = text(e);
                    size_t at = size_t(et.data() - src_.data()), len = et.size();
                    if (bit == TrigUpdate) {
                        at += et.size();
                        while (at < src_.size() && std::isspace(uint8_t(src_[at]))) at++;
                        len = 0;
                        while (at + len < src_.size() && (std::isalnum(uint8_t(src_[at + len])) || src_[at + len] == '_')) len++;
                        if (len == 0 && at < src_.size()) len = 1;
                    }
                    lowering_error("42601", std::format("duplicate trigger events specified at or near \"{}\"", src_.substr(at, len)), Pos(at));
                }
                t->events |= bit;
                for (AnyVal c: items_of(get(e, T::COLS))) t->update_cols.push_back(ident(c));
            }
            std::tie(t->fn_schema, t->fn_name) = qname(get(n, T::TARGET));
            t->from = has(n, T::FROM);
            t->attrs = !items_of(get(n, T::CONFLICT)).empty();
            if (has(n, T::WITH)) {
                t->referencing = true;
                t->referencing_pos = pos(get(n, T::WITH));
                for (AnyVal r: items_of(get(n, T::WITH))) {
                    t->refs.push_back(ast::TriggerDef::Ref{lower(text_of(get(r, T::OP))) == "old",
                                                           lower(text_of(get(r, T::VALUE))) == "table", ident(get(r, T::NAME))});
                }
            }
            if (has(n, T::ALL)) t->row = lower(text_of(get(get(n, T::ALL), T::VALUE))) == "row";
            if (has(n, T::WHERE)) {
                t->when = expr(get(n, T::WHERE));
                t->when_text = std::string(text(get(n, T::WHERE)));
                t->when_pos = pos(get(n, T::WHERE));
            }
            for (AnyVal a: items_of(get(n, T::ARGS))) {
                // CreateTrigger's: a string's value, a number's text, a word as a name.
                if (code_of(a) == T::LIT_STR) t->args.push_back(str_value(a));
                else t->args.push_back(ident(get(a, T::VALUE)));
            }
            s->trig = std::move(t);
            return s;
        }
        case T::DROP_TRIGGER: {
            auto s = make(SK::drop_trigger, n);
            s->if_exists = has(n, T::IF_EXISTS);
            s->column = ident(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::TABLE));
            s->name_pos = pos(get(n, T::TABLE));
            s->cascade = has(n, T::OP) && lower(text_of(get(n, T::OP))) == "cascade";
            return s;
        }
        case T::ALTER_TRIGGER: {
            auto s = make(SK::alter_trigger, n);
            s->column = ident(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::TABLE));
            s->name_pos = pos(get(n, T::TABLE));
            s->target = ident(get(n, T::TARGET));
            return s;
        }
        case T::CALL: {
            auto s = make(SK::call, n);
            s->call = expr(get(n, T::VALUE));
            return s;
        }
        case T::DO_BLOCK: {
            auto s = make(SK::do_block, n);
            auto f = std::make_shared<FnDef>();
            f->pos = pos(n);
            f->language = has(n, T::NAME) ? lower(fn_lang(get(n, T::NAME))) : "plpgsql";
            f->as.push_back(str_value(get(n, T::VALUE)));
            f->body_pos = pos(get(n, T::VALUE));
            s->fn = std::move(f);
            return s;
        }
        case T::SET_VAR: {
            auto s = make(SK::set, n);
            s->name = lower(guc_name(get(n, T::NAME)));
            if (s->name == "authorization") s->name = "session_authorization";   // G7: SET SESSION AUTHORIZATION
            if (has(n, T::TARGET)) s->target = ident(get(get(n, T::TARGET), T::VALUE));   // CL5: ALTER ROLE's IN DATABASE
            s->local = has(n, T::OP);
            const bool time_zone = s->name == "time";   // SET TIME ZONE
            if (time_zone) s->name = "timezone";
            for (AnyVal v: items_of(get(n, T::ITEMS))) {
                if (code_of(v) == T::DEFAULT_VALUE) {
                    s->values.clear();
                    break;
                }
                if (code_of(v) == T::LIT_STR) {
                    s->values.push_back(str_value(v));
                }
                else if (code_of(v) == T::LIT_INT || code_of(v) == T::LIT_DEC) {
                    // SET x = -3: PostgreSQL's NumericOnly, signed.
                    s->values.push_back((has(v, T::OP) ? "-" : "") + std::string(text_of(get(v, T::VALUE))));
                }
                else {
                    s->values.push_back(ident(v));
                }
            }
            // SET TIME ZONE LOCAL: the default.
            if (time_zone && s->values.size() == 1 && lower(s->values[0]) == "local" && code_of(items_of(get(n, T::ITEMS))[0]) != T::LIT_STR) {
                s->values.clear();
            }
            return s;
        }
        case T::POLICY_STMT: {
            // G16: CREATE / ALTER / DROP POLICY.
            auto s = make(SK::policy, n);
            s->alter_op = std::string(text_of(get(n, T::OP)));
            auto d = std::make_shared<PolicyDef>();
            d->name = ident(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::TABLE));
            s->name_pos = pos(get(n, T::TABLE));
            if (s->alter_op == "drop") {
                s->if_exists = has(n, T::IF_EXISTS);
                s->cascade = has(n, T::DESC) && lower(text_of(get(n, T::DESC))) == "cascade";
            }
            if (s->alter_op == "rename") s->target = ident(get(n, T::TARGET));
            if (has(n, T::KIND)) {
                const AnyVal w = get(get(n, T::KIND), T::VALUE);
                d->as_word = ident(w);
                d->as_pos = pos(w);
                if (d->as_word == "permissive") d->permissive = true;
                else if (d->as_word == "restrictive") d->permissive = false;
                else if (!literal_error) {
                    literal_error = LiteralError{"42601", std::format("unrecognized row security option \"{}\"", d->as_word),
                                                 "Only PERMISSIVE or RESTRICTIVE policies are supported currently.", size_t(pos(w))};
                }
            }
            if (has(n, T::VALUE)) {
                const auto c = lower(text_of(get(get(n, T::VALUE), T::VALUE)));
                d->cmd = c == "select" ? 'r' : c == "insert" ? 'a' : c == "update" ? 'w' : c == "delete" ? 'd' : '*';
            }
            if (has(n, T::ITEMS)) {
                std::vector<std::string> roles;
                for (AnyVal r: items_of(get(get(n, T::ITEMS), T::VALUE))) roles.push_back(role_spec(r));
                d->roles = std::move(roles);
            }
            if (has(n, T::WHERE)) {
                const AnyVal e = get(get(n, T::WHERE), T::VALUE);
                d->using_ = expr(e);
                d->using_text = std::string(text(e));
                d->using_pos = pos(e);
            }
            if (has(n, T::ELSE)) {
                const AnyVal e = get(get(n, T::ELSE), T::VALUE);
                d->check = expr(e);
                d->check_text = std::string(text(e));
                d->check_pos = pos(e);
            }
            s->policy = std::move(d);
            return s;
        }
        case T::COLLATION_STMT: {
            // G15: CREATE / ALTER / DROP COLLATION.
            const std::string op(text_of(get(n, T::OP)));
            if (op == "owner") {
                // ALTER COLLATION ... OWNER TO: the other objects' statement.
                auto s = make(SK::alter_owner, n);
                s->object_kind = "collation";
                std::tie(s->schema, s->name) = qname(get(n, T::NAME));
                s->name_pos = pos(get(n, T::NAME));
                s->target = role_spec(get(n, T::TARGET));
                return s;
            }
            auto s = make(SK::collation, n);
            s->alter_op = op;
            if (s->alter_op == "refresh_db") {
                s->name = ident(get(n, T::NAME));
                if (lower(text_of(get(n, T::TARGET))) != "version") lowering_error("42601", "syntax error at or near \"" + std::string(text_of(get(n, T::TARGET))) + "\"", pos(get(n, T::TARGET)));
                return s;
            }
            if (s->alter_op == "drop") {
                s->if_exists = has(n, T::IF_EXISTS);
                s->cascade = has(n, T::KIND) && lower(text_of(get(n, T::KIND))) == "cascade";
                for (AnyVal q: items_of(get(n, T::ITEMS))) {
                    auto [sc, nm] = qname(q);
                    s->schemas.push_back(std::move(sc));
                    s->names.push_back(std::move(nm));
                }
                return s;
            }
            s->if_not_exists = has(n, T::IF_EXISTS);
            s->name_pos = pos(get(n, T::NAME));
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            if (s->alter_op == "from") {
                std::tie(s->table_schema, s->table) = qname(get(n, T::TARGET));
                s->reloptions_pos = pos(get(n, T::TARGET));
            }
            else if (s->alter_op == "owner") {
                s->target = role_spec(get(n, T::TARGET));
            }
            else if (s->alter_op == "rename" || s->alter_op == "schema") {
                s->target = ident(get(n, T::TARGET));
            }
            else if (s->alter_op == "refresh") {
                if (lower(text_of(get(n, T::TARGET))) != "version") lowering_error("42601", "syntax error at or near \"" + std::string(text_of(get(n, T::TARGET))) + "\"", pos(get(n, T::TARGET)));
            }
            for (AnyVal o: items_of(get(n, T::ITEMS))) {
                std::string name = has(o, T::OP) ? std::string("from") : ident(get(o, T::NAME));
                std::string value;
                const AnyVal v = get(o, T::VALUE);
                switch (code_of(v)) {
                    case T::LIT_STR: value = str_value(v); break;
                    case T::WORD: value = lower(text_of(get(v, T::VALUE))); break;
                    case T::QNAME: value = ident(get(v, T::SCHEMA)) + "." + ident(get(v, T::NAME)); break;
                    case T::IDENTIFIER: value = ident(v); break;
                    default: value = (has(v, T::OP) ? "-" : "") + std::string(text_of(get(v, T::VALUE)));
                }
                s->reloptions.emplace_back(std::move(name), std::move(value));
                s->option_pos.push_back(pos(o));
            }
            return s;
        }
        case T::CHECKPOINT: return make(SK::checkpoint, n);
        case T::CREATE_DATABASE: case T::ALTER_DATABASE: {
            const bool create = code_of(n) == T::CREATE_DATABASE;
            auto s = make(create ? SK::create_database : SK::alter_database, n);
            s->name = ident(get(n, T::NAME));
            if (!create) {
                // CL5: RENAME TO (TARGET), SET / RESET (inner, a SET), SET
                // TABLESPACE (alter_op "tablespace", target), the options.
                if (has(n, T::KIND)) {
                    if (lower(text_of(get(n, T::OP))) != "tablespace") {
                        lowering_error("42601", "syntax error at or near \"" + std::string(text_of(get(n, T::OP))) + "\"", pos(get(n, T::OP)));
                    }
                    s->alter_op = "tablespace";
                    s->target = ident(get(n, T::KIND));
                    return s;
                }
                if (has(n, T::TARGET)) {
                    s->alter_op = "rename";
                    s->target = ident(get(n, T::TARGET));
                    return s;
                }
                if (has(n, T::VALUE)) {
                    s->alter_op = "set";
                    s->inner = stmt(get(n, T::VALUE));
                    if (!s->inner->target.empty()) lowering_error("42601", "syntax error at or near \"IN\"", pos(get(n, T::VALUE)));
                    return s;
                }
                s->alter_op = "options";
            }
            for (AnyVal o: items_of(get(n, T::ITEMS))) {
                DbOpt x;
                x.pos = pos(o);
                x.name = lower(text_of(get(o, T::NAME)));
                if (has(o, T::OP)) x.name += "_limit";   // CONNECTION LIMIT
                if (has(o, T::VALUE)) {
                    const AnyVal v = get(o, T::VALUE);
                    switch (code_of(v)) {
                        case T::LIT_STR: x.kind = 's'; x.value = str_value(v); break;
                        case T::IDENTIFIER: x.kind = 'w'; x.value = ident(v); break;
                        case T::WORD: {
                            x.value = lower(text_of(get(v, T::OP)));
                            x.kind = x.value == "default" ? 'd' : 'b';
                            break;
                        }
                        default: x.kind = 'n'; x.value = (has(v, T::OP) ? "-" : "") + std::string(text_of(get(v, T::VALUE)));
                    }
                }
                s->db_opts.push_back(std::move(x));
            }
            return s;
        }
        case T::DROP_DATABASE: {
            auto s = make(SK::drop_database, n);
            s->if_exists = has(n, T::IF_EXISTS);
            s->name = ident(get(n, T::NAME));
            if (has(n, T::ITEMS)) {
                for (AnyVal w: items_of(get(get(n, T::ITEMS), T::VALUE))) s->values.push_back(lower(ident(w)));
            }
            return s;
        }
        case T::NOTIFY: {
            const auto w = lower(text_of(get(n, T::OP)));
            auto s = make(w == "listen" ? SK::listen : w == "unlisten" ? SK::unlisten : SK::notify, n);
            if (has(n, T::NAME)) s->name = ident(get(n, T::NAME));
            if (has(n, T::VALUE)) s->values.push_back(str_value(get(n, T::VALUE)));
            return s;
        }
        case T::EXTENSION_STMT: {
            auto s = make(SK::extension, n);
            s->alter_op = std::string(text_of(get(n, T::OP)));
            auto version = [&](AnyVal v) {
                return code_of(v) == T::LIT_STR ? str_value(v) : ident(v);
            };
            if (s->alter_op == "drop") {
                s->if_exists = has(n, T::IF_EXISTS);
                s->cascade = has(n, T::KIND) && lower(text_of(get(n, T::KIND))) == "cascade";
                for (AnyVal q: items_of(get(n, T::ITEMS))) s->names.push_back(ident(q));
                return s;
            }
            s->name = ident(get(n, T::NAME));
            s->name_pos = pos(get(n, T::NAME));
            if (s->alter_op == "update") {
                if (has(n, T::VALUE)) s->values.push_back(version(get(get(n, T::VALUE), T::VALUE)));
                return s;
            }
            if (s->alter_op == "schema") {
                s->target = ident(get(n, T::TARGET));
                return s;
            }
            s->if_not_exists = has(n, T::IF_EXISTS);
            bool schema = false, ver = false;
            for (AnyVal o: items_of(get(n, T::ITEMS))) {
                const auto op = lower(text_of(get(o, T::OP)));
                bool& seen = op == "schema" ? schema : op == "version" ? ver : s->cascade;
                if (seen) lowering_error("42601", "conflicting or redundant options", pos(o));
                seen = true;
                if (op == "schema") s->target = ident(get(o, T::VALUE));
                else if (op == "version") s->values.push_back(version(get(o, T::VALUE)));
            }
            return s;
        }
        case T::TS_STMT: {
            // FTS3: text search's objects.
            auto s = make(SK::text_search, n);
            s->object_kind = lower(text_of(get(n, T::KIND)));
            const std::string op(text_of(get(n, T::OP)));
            auto defs = [&](AnyVal list) {
                for (AnyVal o: items_of(list)) {
                    std::string name = ident(get(o, T::NAME));
                    std::string value;
                    char kind = 0;
                    if (has(o, T::VALUE)) {
                        const AnyVal v = get(o, T::VALUE);
                        switch (code_of(v)) {
                            case T::LIT_STR: value = str_value(v); kind = 's'; break;
                            case T::WORD: value = lower(text_of(get(v, T::VALUE))); kind = 'k'; break;
                            case T::QNAME: value = ident(get(v, T::SCHEMA)) + "." + ident(get(v, T::NAME)); kind = 'q'; break;
                            case T::IDENTIFIER: value = ident(v); kind = 'n'; break;
                            default: {
                                value = (has(v, T::OP) ? "-" : "") + std::string(text_of(get(v, T::VALUE)));
                                kind = value.find_first_of(".eE") == std::string::npos ? 'i' : 'f';
                            }
                        }
                    }
                    s->reloptions.emplace_back(std::move(name), std::move(value));
                    s->option_kinds.push_back(kind);
                    s->option_pos.push_back(pos(o));
                }
            };
            auto qnames = [&](AnyVal list) {
                for (AnyVal q: items_of(list)) {
                    auto [sc, nm] = qname(q);
                    s->schemas.push_back(std::move(sc));
                    s->names.push_back(std::move(nm));
                }
            };
            if (op == "drop") {
                s->alter_op = "drop";
                s->if_exists = has(n, T::IF_EXISTS);
                s->cascade = has(n, T::DESC) && lower(text_of(get(n, T::DESC))) == "cascade";
                qnames(get(n, T::ITEMS));
                return s;
            }
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->name_pos = pos(get(n, T::NAME));
            if (op == "create") {
                s->alter_op = "create";
                defs(get(n, T::VALUE));
                return s;
            }
            const AnyVal a = get(n, T::VALUE);
            s->alter_op = std::string(text_of(get(a, T::OP)));
            if (s->alter_op == "owner") {
                // ALTER ... OWNER TO: the other objects' statement.
                auto o = make(SK::alter_owner, n);
                o->object_kind = "text search " + s->object_kind;
                o->schema = s->schema;
                o->name = s->name;
                o->name_pos = s->name_pos;
                o->target = role_spec(get(a, T::TARGET));
                return o;
            }
            if (s->alter_op == "rename" || s->alter_op == "schema") s->target = ident(get(a, T::TARGET));
            if (s->alter_op == "options") defs(get(a, T::ITEMS));
            if (has(a, T::COLS)) {
                s->cols = names(get(a, T::COLS));
                s->reloptions_pos = pos(get(a, T::COLS));
            }
            if (has(a, T::ITEMS) && s->alter_op != "options") qnames(get(a, T::ITEMS));
            if (s->alter_op == "replace") {
                // REPLACE old WITH new: old in table, new the one name.
                std::tie(s->table_schema, s->table) = qname(get(a, T::VALUE));
                auto [sc, nm] = qname(get(a, T::RHS));
                s->schemas.push_back(std::move(sc));
                s->names.push_back(std::move(nm));
            }
            s->if_exists = has(a, T::IF_EXISTS);
            return s;
        }
        case T::LOCK_TABLE: {
            auto s = make(SK::lock_table, n);
            for (AnyVal i: items_of(get(n, T::COLS))) {
                auto [sch, nm] = qname(get(i, T::VALUE));
                s->schemas.push_back(std::move(sch));
                s->names.push_back(std::move(nm));
            }
            s->alter_op = "access exclusive";
            if (has(n, T::OP)) {
                const AnyVal w = get(get(n, T::OP), T::VALUE);
                std::string mode;
                for (auto f: {T::VALUE, T::OP, T::NAME}) {
                    if (has(w, f)) mode += (mode.empty() ? "" : " ") + lower(text_of(get(w, f)));
                }
                s->alter_op = mode;
            }
            return s;
        }
        case T::DISCARD: {
            auto s = make(SK::discard, n);
            s->object_kind = lower(text_of(get(n, T::OP)));
            if (s->object_kind == "temporary") s->object_kind = "temp";
            return s;
        }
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
            s->name = lower(guc_name(get(n, T::NAME)));
            if (s->name == "time") s->name = "timezone";   // SHOW TIME ZONE
            return s;
        }
        case T::INSERT: {
            auto s = make(SK::insert, n);
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->name_pos = pos(get(n, T::NAME));
            if (has(n, T::ALIAS)) s->alias = ident(get(n, T::ALIAS));
            for (AnyVal c: items_of(get(n, T::COLS))) {   // G12: a column's subscripts
                s->col_pos.push_back(pos(c));   // H-R3: the target's errors at it
                if (code_of(c) == T::SET_ITEM && has(c, T::TARGET)) {   // H-R3: a field's
                    s->cols.push_back(ident(get(c, T::NAME)));
                    s->col_fields.resize(s->cols.size());
                    for (AnyVal f: items_of(get(c, T::TARGET))) s->col_fields.back().push_back(ident(f));
                }
                else if (code_of(c) == T::SET_ITEM) {
                    s->cols.push_back(ident(get(c, T::NAME)));
                    s->col_subs.resize(s->cols.size());
                    for (AnyVal sub: items_of(get(c, T::ARGS))) {
                        s->col_subs.back().push_back(subscript_spec(sub));
                        s->col_subs.back().back()->pos = pos(get(c, T::NAME));   // the assignment's errors at the column
                    }
                }
                else {
                    s->cols.push_back(ident(c));
                }
            }
            if (!s->col_subs.empty()) s->col_subs.resize(s->cols.size());
            if (!s->col_fields.empty()) s->col_fields.resize(s->cols.size());
            if (has(n, T::KIND)) {
                // OVERRIDING SYSTEM | USER VALUE (SQ3): gram.y's own words.
                const AnyVal w = get(n, T::KIND);
                // OVERRIDING VALUE: no word (gram.y's error at VALUE).
                const AnyVal at = has(w, T::VALUE) ? get(w, T::VALUE) : get(w, T::OP);
                const auto word = has(w, T::VALUE) ? lower(ident(at)) : std::string();
                if (word == "system") s->overriding = 's';
                else if (word == "user") s->overriding = 'u';
                else lowering_error("42601", std::format("syntax error at or near \"{}\"", text_of(at)), token_pos(w, at, std::string_view("overriding").size()));
            }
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
            s->only = has(n, T::KIND);   // P1b
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->name_pos = pos(get(n, T::NAME));
            if (has(n, T::ALIAS)) s->alias = ident(get(n, T::ALIAS));
            s->sets = sets(get(n, T::SETS));
            s->set_pos = set_pos_;
            for (AnyVal t: items_of(get(n, T::FROM))) s->from.push_back(table(t));
            s->where = opt_expr(get(n, T::WHERE));
            s->returning = select_items(get(n, T::RETURNING));
            return s;
        }
        case T::DELETE: {
            auto s = make(SK::delete_, n);
            s->only = has(n, T::KIND);   // P1b
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->name_pos = pos(get(n, T::NAME));
            if (has(n, T::ALIAS)) s->alias = ident(get(n, T::ALIAS));
            for (AnyVal t: items_of(get(n, T::FROM))) s->from.push_back(table(t));
            s->where = opt_expr(get(n, T::WHERE));
            s->returning = select_items(get(n, T::RETURNING));
            return s;
        }
        case T::MERGE: {
            // G6: transformMergeStmt's shape; the checks of the clauses' order are its.
            auto s = make(SK::merge, n);
            std::tie(s->schema, s->name) = qname(get(n, T::NAME));
            s->name_pos = pos(get(n, T::NAME));
            if (has(n, T::ALIAS)) s->alias = ident(get(n, T::ALIAS));
            s->from.push_back(table(get(n, T::FROM)));
            s->where = expr(get(n, T::WHERE));
            for (AnyVal w: items_of(get(n, T::ITEMS))) {
                MergeWhen m;
                m.pos = pos(w);
                const AnyVal k = get(w, T::OP);
                const auto word = lower(text_of(get(k, T::VALUE)));
                m.match = word == "matched" && !has(k, T::OP) ? 'm' : word == "source" ? 's' : 't';
                if (has(w, T::WHERE)) m.cond = expr(get(get(w, T::WHERE), T::VALUE));
                const AnyVal a = get(w, T::VALUE);
                switch (code_of(a)) {
                case T::DO_UPDATE:
                    m.action = 'u';
                    m.sets = sets(get(a, T::SETS));
                    m.set_pos = set_pos_;
                    break;
                case T::MERGE_DELETE: m.action = 'd'; break;
                case T::DO_NOTHING: m.action = 'n'; break;
                default: {
                    m.action = 'i';
                    m.cols = names(get(a, T::COLS));
                    for (AnyVal c: items_of(get(a, T::COLS))) m.col_pos.push_back(pos(c));
                    if (has(a, T::KIND)) {
                        const AnyVal ov = get(a, T::KIND);
                        const AnyVal at = has(ov, T::VALUE) ? get(ov, T::VALUE) : get(ov, T::OP);
                        const auto ow = has(ov, T::VALUE) ? lower(ident(at)) : std::string();
                        if (ow == "system") m.overriding = 's';
                        else if (ow == "user") m.overriding = 'u';
                        else lowering_error("42601", std::format("syntax error at or near \"{}\"", text_of(at)), token_pos(ov, at, std::string_view("overriding").size()));
                    }
                    if (has(a, T::VALUE)) {
                        for (AnyVal v: items_of(get(a, T::VALUE))) m.values.push_back(expr(v));
                    }
                    else {
                        m.default_values = true;
                    }
                    break;
                }
                }
                if (m.match != 't' && m.action == 'i') {
                    lowering_error("42601", "syntax error at or near \"INSERT\"", pos(a));
                }
                if (m.match == 't' && (m.action == 'u' || m.action == 'd')) {
                    lowering_error("42601", std::format("syntax error at or near \"{}\"", m.action == 'u' ? "UPDATE" : "DELETE"), pos(a));
                }
                s->merge_whens.push_back(std::move(m));
            }
            s->returning = select_items(get(n, T::RETURNING));
            return s;
        }
        case T::DML_WITH: {
            auto s = stmt(get(n, T::VALUE));
            const AnyVal with = get(n, T::WITH);
            s->with_recursive = has(with, T::RECURSIVE);
            s->with = ctes(with);
            s->pos = pos(n);
            s->text = std::string(text(n));
            return s;
        }
        case T::BEGIN: {
            auto s = make(SK::begin, n);
            s->values = txn_modes(get(n, T::ITEMS));
            return s;
        }
        case T::COMMIT: {
            auto s = make(SK::commit, n);
            // PREPARE TRANSACTION, COMMIT PREPARED, ROLLBACK PREPARED: the
            // command's first word, the transaction's identifier.
            if (has(n, T::VALUE)) {
                s->object_kind = lower(text_of(get(n, T::OP)));
                s->target = str_value(get(n, T::VALUE));
            }
            return s;
        }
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
            for (AnyVal i: items_of(get(n, T::COLS))) {
                const bool only = code_of(i) == T::TABLE_REF;   // P1b: ONLY name
                auto [sch, nm] = qname(only ? get(i, T::NAME) : i);
                s->schemas.push_back(std::move(sch));
                s->names.push_back(std::move(nm));
                s->only_names.push_back(only);
            }
            // RESTART IDENTITY: the tables' owned sequences restarted (SQ2).
            if (has(n, T::OP)) {
                s->restart_identity = lower(text_of(get(get(n, T::OP), T::OP))) == "restart";
            }
            // FK1: CASCADE truncates the tables that reference them too.
            s->cascade = has(n, T::VALUE) && lower(text_of(get(n, T::VALUE))) == "cascade";
            return s;
        }
        default: {
            auto s = make(SK::select, n);
            s->query = query(n);
            return s;
        }
        }
    }

    // A ROW(...) as written (not a parenthesized expression).
    bool row_explicit(AnyVal v) { return code_of(v) == T::ROW; }

    // The SET list's assignments and their positions (set_pos_, a column's).
    std::vector<uint32_t> set_pos_;
    std::vector<std::pair<std::string, ExprP>> sets(AnyVal list)
    {
        std::vector<std::pair<std::string, ExprP>> r;
        set_pos_.clear();
        for (AnyVal i: items_of(list)) {
            if (has(i, T::COLS)) {
                // H-R1: SET (a, b) = ROW(x, y) | (x, y) | (SELECT ...): a column
                // each; the sub-SELECT's columns by "\x01multiassign" (its
                // column's number, the count), one subquery for them all.
                // Errors the binder's: "\x01set_error".
                std::vector<std::string> cols;
                std::vector<uint32_t> at;
                for (AnyVal c: items_of(get(i, T::COLS))) {
                    cols.push_back(ident(c));
                    at.push_back(pos(c));
                }
                auto value = expr(get(i, T::VALUE));
                auto fail = [&](const char* m) {
                    auto e = node(EK::func, value->pos);
                    e->op = "\x01set_error";
                    e->text = m;
                    r.emplace_back(cols[0], e);
                    set_pos_.push_back(at[0]);
                };
                if (value->kind == EK::row && !(cols.size() == 1 && !row_explicit(get(i, T::VALUE)))) {
                    if (value->args.size() != cols.size()) {
                        value->pos = pos(get(i, T::VALUE));
                        fail("number of columns does not match number of values");
                        continue;
                    }
                    for (size_t k = 0; k < cols.size(); k++) {
                        r.emplace_back(cols[k], value->args[k]);
                        set_pos_.push_back(at[k]);
                    }
                }
                else if (value->kind == EK::subquery) {
                    for (size_t k = 0; k < cols.size(); k++) {
                        // At its column's expression (a coercion's error), as PostgreSQL's.
                        uint32_t at_k = value->pos;
                        if (value->query && k < value->query->items.size() && value->query->items[k].expr) at_k = value->query->items[k].expr->pos;
                        auto e = node(EK::func, at_k);
                        e->op = "\x01multiassign";
                        e->text = std::format("{}/{}", k, cols.size());
                        e->args = {value};
                        r.emplace_back(cols[k], e);
                        set_pos_.push_back(at[k]);
                    }
                }
                else {
                    fail("source for a multiple-column UPDATE item must be a sub-SELECT or ROW() expression");
                }
                continue;
            }
            set_pos_.push_back(pos(get(i, T::NAME)));
            auto name = ident(get(i, T::NAME));
            auto value = expr(get(i, T::VALUE));
            if (has(i, T::ARGS)) {
                // G12: SET a[i][j] = v, a[lo:hi] = array: the binder's "\x01array_set"
                // (base, value, then each subscript: EK::subscript, args {lo[, hi]},
                // star a slice's); a column's assignments one after another.
                auto prev = std::ranges::find_if(r, [&](const auto& x) { return x.first == name; });
                auto e = node(EK::func, pos(get(i, T::NAME)));
                e->op = "\x01array_set";
                ExprP base;
                if (prev != r.end()) base = prev->second;
                else {
                    base = node(EK::column, pos(get(i, T::NAME)));
                    base->text = name;
                }
                e->args = {base, value};
                for (AnyVal sub: items_of(get(i, T::ARGS))) {
                    e->args.push_back(subscript_spec(sub));
                    e->args.back()->pos = pos(get(i, T::NAME));   // the assignment's errors at the column
                }
                if (prev != r.end()) prev->second = e;
                else r.emplace_back(std::move(name), e);
                continue;
            }
            if (has(i, T::TARGET)) {
                // G3c: SET c.f = v, c's value with its field f replaced (the
                // binder's "\x01field_set"); a column's fields set one after another.
                // H-R3: SET c.f.g = v: c's f replaced by (c).f with its g replaced.
                auto prev = std::ranges::find_if(r, [&](const auto& x) {
                    return x.first == name && x.second->kind == EK::func && x.second->op == "\x01field_set";
                });
                ExprP base;
                if (prev != r.end()) base = prev->second;
                else {
                    base = node(EK::column, pos(get(i, T::NAME)));
                    base->text = name;
                }
                std::vector<std::string> path;
                for (AnyVal f: items_of(get(i, T::TARGET))) path.push_back(ident(f));
                auto e = field_assignment(base, path, 0, value, pos(get(i, T::NAME)));
                if (prev != r.end()) {
                    prev->second = e;
                    continue;
                }
                r.emplace_back(std::move(name), e);
                continue;
            }
            r.emplace_back(std::move(name), std::move(value));
        }
        return r;
    }

    std::shared_ptr<OnConflict> on_conflict(AnyVal n)
    {
        auto c = std::make_shared<OnConflict>();
        AnyVal t = get(n, T::TARGET);
        if (code_of(t) == T::CONFLICT_COLS) {
            for (AnyVal k: items_of(get(t, T::COLS))) {
                ExprP x;
                if (has(k, T::VALUE)) x = expr(get(k, T::VALUE));
                if (has(k, T::RHS)) {   // COLLATE: the key's expression under it
                    ExprP base = x;
                    if (!base) {
                        base = node(EK::column, pos(get(k, T::NAME)));
                        base->text = ident(get(k, T::NAME));
                    }
                    x = node(EK::collate, base->pos);
                    x->args.push_back(std::move(base));
                    x->text = collation_text(get(get(k, T::RHS), T::NAME));
                }
                c->cols.push_back(x ? std::string() : ident(get(k, T::NAME)));
                c->exprs.push_back(std::move(x));
            }
            if (std::ranges::all_of(c->exprs, [](const ExprP& x) { return !x; })) c->exprs.clear();
            c->index_where = opt_expr(get(t, T::WHERE));
        }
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
        std::vector<std::vector<std::string>> includes;   // PB4: the keys' INCLUDE columns
        std::vector<CheckDef> checks;
        bool has_pk{}, multiple_pk{};
        Pos multiple_pk_pos{};   // H-R4: the second PRIMARY KEY's
        std::vector<FkDef> fkeys;
        int last{};   // 1: a key (last_key), 2: the last check, 3: the last foreign key
        size_t last_key{};

        void key(bool primary, std::vector<std::string> cols, std::string name, Pos at = {}, std::vector<std::string> include = {})
        {
            if (primary) {
                if (has_pk && !multiple_pk) multiple_pk_pos = at;
                multiple_pk |= has_pk;
                keys.insert(keys.begin(), std::move(cols));
                key_names.insert(key_names.begin(), std::move(name));
                includes.insert(includes.begin(), std::move(include));
                has_pk = true;
                last_key = 0;
            }
            else {
                keys.push_back(std::move(cols));
                key_names.push_back(std::move(name));
                includes.push_back(std::move(include));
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
            if (last == 3) fkeys.back().name = std::move(name);
        }
    };

    void table_constraint(Constraints& cs, AnyVal c)
    {
        // A key's column twice (Q-R37; transformIndexConstraint's 42701).
        if (code_of(c) == T::PRIMARY_KEY || code_of(c) == T::UNIQUE_KEY) {
            const auto cols = names(get(c, T::COLS));
            for (size_t i = 0; i < cols.size(); i++) {
                if (std::find(cols.begin(), cols.begin() + ptrdiff_t(i), cols[i]) != cols.begin() + ptrdiff_t(i)) {
                    lowering_error("42701", std::format("column \"{}\" appears twice in {} constraint", cols[i],
                                                        code_of(c) == T::PRIMARY_KEY ? "primary key" : "unique"), pos(c));
                    break;
                }
            }
        }
        switch (code_of(c)) {
        case T::PRIMARY_KEY: cs.key(true, names(get(c, T::COLS)), {}, pos(c), names(get(c, T::TAIL))); break;
        case T::UNIQUE_KEY: cs.key(false, names(get(c, T::COLS)), {}, {}, names(get(c, T::TAIL))); break;
        case T::CHECK: cs.check(expr(get(c, T::VALUE)), {}); break;
        case T::FOREIGN_KEY: {
            cs.fkeys.push_back(foreign_key(get(c, T::VALUE), names(get(c, T::COLS)), {}, true));
            cs.last = 3;
            break;
        }
        default: break;
        }
    }

    // ---- functions (docs/sql-functions-design.md, F1)

    // LANGUAGE's name: a word or a string ('plpgsql').
    std::string fn_lang(AnyVal n)
    {
        const auto t = text_of(n);
        if (t.starts_with('\'')) return string_value(t);
        return code_of(n) == T::IDENTIFIER ? ident(n) : std::string(t);
    }

    FnArgDef fn_arg(AnyVal a)
    {
        FnArgDef d;
        d.pos = pos(a);
        if (has(a, T::OP)) {
            const auto m = lower(text_of(get(a, T::OP)));
            d.mode = m == "out" ? 'o' : m == "inout" ? 'b' : m == "variadic" ? 'v' : 'i';
            d.mode_given = true;
        }
        if (has(a, T::NAME)) d.name = ident(get(a, T::NAME));
        d.type = type(get(a, T::TYPE));
        d.type_pos = pos(get(a, T::TYPE));
        if (has(a, T::VALUE)) {
            d.def = expr(get(a, T::VALUE));
            d.def_text = std::string(text(get(a, T::VALUE)));
        }
        return d;
    }

    FnRef fn_ref(AnyVal r)
    {
        FnRef f;
        f.pos = pos(r);
        std::tie(f.schema, f.name) = qname(get(r, T::NAME));
        f.has_args = has(r, T::OP);
        for (AnyVal a: items_of(get(r, T::COLS))) f.args.push_back(fn_arg(a));
        return f;
    }

    static double signed_number(std::string_view t, bool neg)
    {
        std::string v(t);
        std::erase(v, '_');
        return (neg ? -1 : 1) * std::strtod(v.c_str(), nullptr);
    }

    void fn_opt(FnDef& f, AnyVal o)
    {
        const auto op = lower(text_of(get(o, T::OP)));
        {
            // gram.y's compute_common_attribute: each kind of option once.
            const std::string group = op == "immutable" || op == "stable" || op == "volatile" ? "volatility"
                                    : op == "strict" || op == "null" || op == "called" ? "strict"
                                    : op == "definer" || op == "invoker" ? "security"
                                    : op == "set" || op == "reset" ? std::string() : op;
            if (!group.empty()) f.opt_pos.emplace(group, pos(o));
            if (!group.empty() && !f.seen.insert(group).second && !f.redundant) {
                f.redundant = true;
                f.redundant_pos = pos(o);
            }
        }
        if (op == "language") f.language = lower(fn_lang(get(o, T::VALUE)));
        else if (op == "as") {
            f.as.push_back(str_value(get(o, T::VALUE)));
            f.body_pos = pos(get(o, T::VALUE));
            if (has(o, T::RHS)) f.as.push_back(str_value(get(o, T::RHS)));
        }
        else if (op == "immutable") f.volatility = 'i';
        else if (op == "stable") f.volatility = 's';
        else if (op == "volatile") f.volatility = 'v';
        else if (op == "leakproof") f.leakproof = !has(o, T::NEG);
        else if (op == "strict" || op == "null") f.strict = true;
        else if (op == "called") f.strict = false;
        else if (op == "definer") f.definer = true;
        else if (op == "invoker") f.definer = false;
        else if (op == "parallel") f.parallel = lower(ident(get(o, T::VALUE)));
        else if (op == "cost" || op == "rows") {
            AnyVal v = get(o, T::VALUE);
            (op == "cost" ? f.cost : f.rows) = signed_number(text_of(get(v, T::VALUE)), has(v, T::OP));
        }
        else if (op == "support") f.support = std::get<1>(qname(get(o, T::VALUE)));
        else if (op == "window") f.window = true;
        else if (op == "set") {
            const auto name = lower(ident(get(o, T::NAME)));
            if (has(o, T::RHS)) {
                f.set.emplace_back(name, std::string("\x01current"));
            }
            else {
                std::string v;
                for (AnyVal x: items_of(get(o, T::ITEMS))) {
                    std::string one = code_of(x) == T::LIT_STR ? str_value(x)
                                    : code_of(x) == T::LIT_INT || code_of(x) == T::LIT_DEC
                                        ? (has(x, T::OP) ? "-" : "") + std::string(text_of(get(x, T::VALUE)))
                                    : code_of(x) == T::DEFAULT_VALUE ? std::string() : ident(x);
                    v += (v.empty() ? "" : ", ") + one;
                }
                f.set.emplace_back(name, std::move(v));
            }
        }
        else if (op == "reset") {
            f.set.emplace_back(lower(code_of(get(o, T::NAME)) == T::IDENTIFIER ? ident(get(o, T::NAME)) : std::string(text_of(get(o, T::NAME)))),
                               std::nullopt);
        }
        else if (op == "return") {
            f.return_expr = expr(get(o, T::VALUE));
            f.return_pos = pos(get(o, T::VALUE));
            f.return_text = std::string(text(get(o, T::VALUE)));
        }
        else if (op == "atomic") {
            f.has_atomic = true;
            {
                // The statements' text: between BEGIN ATOMIC and END.
                std::string t(text(o));
                std::string l = lower(t);
                size_t from = l.find("atomic");
                size_t to = l.rfind("end");
                if (from != std::string::npos && to != std::string::npos && to > from + 6) {
                    f.atomic_text = t.substr(from + 6, to - from - 6);
                    f.atomic_pos = Pos(size_t(pos(o)) + from + 6);
                }
            }
            for (AnyVal x: items_of(get(o, T::ITEMS))) {
                if (x.is_null()) continue;
                if (code_of(x) == T::FN_OPT) {
                    // RETURN expr: SELECT expr.
                    auto r = make(SK::select, x);
                    auto q = std::make_shared<Query>();
                    SelectItem it;
                    it.expr = expr(get(x, T::VALUE));
                    q->items.push_back(std::move(it));
                    r->query = std::move(q);
                    f.atomic.push_back(std::move(r));
                    continue;
                }
                if (auto st = stmt(x)) f.atomic.push_back(std::move(st));   // as script()
            }
        }
    }

    // A constraint's attributes, each clause against the ones before it, the
    // error at the later one. A column's (`table_form` false) are
    // parse_utilcmd.c's transformConstraintAttrs; a table constraint's and
    // ALTER CONSTRAINT's gram.y's ConstraintAttributeSpec (a repeat allowed, a
    // conflict "conflicting constraint properties").
    struct CasSeen {
        bool deferrability{}, initially{}, enforced{};
        bool deferrable{}, not_deferrable{}, immediate{}, deferred{}, enforce{}, not_enforce{};
    };
    void cas_attr(FkDef& f, AnyVal o, CasSeen& seen, bool table_form)
    {
        const auto op = lower(text_of(get(o, T::OP)));
        const bool neg = has(o, T::NEG);
        auto conflict = [&] { lowering_error("42601", "conflicting constraint properties", pos(o)); };
        if (op == "deferrable") {
            if (table_form) {
                (neg ? seen.not_deferrable : seen.deferrable) = true;
                if (seen.not_deferrable && seen.deferred) {
                    lowering_error("42601", "constraint declared INITIALLY DEFERRED must be DEFERRABLE", pos(o));
                }
                if (seen.deferrable && seen.not_deferrable) conflict();
            }
            else if (seen.deferrability) {
                lowering_error("42601", "multiple DEFERRABLE/NOT DEFERRABLE clauses not allowed", pos(o));
            }
            seen.deferrability = true;
            f.not_deferrable = neg;
            f.deferrable = !neg;
            f.alter_deferrability = true;
        }
        else if (op == "initially") {
            const bool later = lower(text_of(get(o, T::VALUE))) == "deferred";
            if (table_form) {
                (later ? seen.deferred : seen.immediate) = true;
                if (seen.not_deferrable && seen.deferred) {
                    lowering_error("42601", "constraint declared INITIALLY DEFERRED must be DEFERRABLE", pos(o));
                }
                if (seen.immediate && seen.deferred) conflict();
            }
            else if (seen.initially) {
                lowering_error("42601", "multiple INITIALLY IMMEDIATE/DEFERRED clauses not allowed", pos(o));
            }
            seen.initially = true;
            f.deferred = later;
            f.alter_deferrability = true;
        }
        else if (op == "enforced") {
            if (table_form) {
                (neg ? seen.not_enforce : seen.enforce) = true;
                if (seen.enforce && seen.not_enforce) conflict();
            }
            else if (seen.enforced) {
                lowering_error("42601", "multiple ENFORCED/NOT ENFORCED clauses not allowed", pos(o));
            }
            seen.enforced = true;
            f.not_enforced = neg;
            f.alter_enforceability = true;
        }
        else if (op == "valid") {
            f.not_valid = true;
        }
        if (!table_form && f.not_deferrable && f.deferred) {
            lowering_error("42601", "constraint declared INITIALLY DEFERRED must be DEFERRABLE", pos(o));
        }
    }

    // FK1: REFERENCES ... with its options, for the columns `cols`.
    FkDef foreign_key(AnyVal r, std::vector<std::string> cols, std::string name, bool table_form)
    {
        FkDef f;
        f.name = std::move(name);
        f.cols = std::move(cols);
        f.pos = pos(r);
        std::tie(f.schema, f.table) = qname(get(r, T::NAME));
        if (has(r, T::COLS)) f.parent_cols = names(get(r, T::COLS));
        CasSeen seen;
        for (AnyVal o: items_of(get(r, T::ITEMS))) {
            const auto op = lower(text_of(get(o, T::OP)));
            if (op == "delete" || op == "update") {
                const AnyVal a = get(o, T::VALUE);
                const auto w = lower(text_of(get(a, T::VALUE)));
                const char act = w == "cascade" ? 'c' : w == "restrict" ? 'r' : w == "null" ? 'n' : w == "default" ? 'd' : 'a';
                if (op == "delete") {
                    f.on_delete = act;
                    if (has(a, T::COLS)) f.delete_set_cols = names(get(a, T::COLS));
                }
                else {
                    f.on_update = act;
                    f.update_set_cols = has(a, T::COLS);
                    if (f.update_set_cols) {
                        lowering_error("0A000", std::format("a column list with {} is only supported for ON DELETE actions",
                                                            act == 'n' ? "SET NULL" : "SET DEFAULT"), pos(o));
                    }
                }
            }
            else if (op == "match") {
                const auto w = lower(text_of(get(o, T::VALUE)));
                f.match = w == "full" ? 'f' : w == "partial" ? 'p' : 's';
                if (f.match == 'p') lowering_error("0A000", "MATCH PARTIAL not yet implemented", pos(o));
            }
            else {
                cas_attr(f, o, seen, table_form);
            }
        }
        if (f.deferred) f.deferrable = true;
        return f;
    }

    // A statement's error found while it is lowered (PostgreSQL's parse
    // analysis: Q-R37), the first.
    void lowering_error(std::string state, std::string message, Pos at) const
    {
        if (!literal_error) literal_error = LiteralError{std::move(state), std::move(message), {}, size_t(at)};
    }

    // A sequence's option (SEQ_OPT): CREATE | ALTER SEQUENCE's, an identity's.
    SeqOpt seq_opt(AnyVal o)
    {
        SeqOpt x;
        x.pos = pos(o);
        x.name = lower(text_of(get(o, T::OP)));
        if (x.name == "owned") x.name = "owned_by";
        x.no = has(o, T::NEG);
        if (x.name == "as") {
            x.type = type(get(o, T::TYPE));
        }
        else if (x.name == "owned_by") {
            for (AnyVal i: items_of(get(o, T::VALUE))) x.names.push_back(ident(i));
        }
        else if (x.name == "sequence") {
            // SEQUENCE NAME qname (an identity's; gram.y's word NAME).
            const auto word = lower(text_of(get(o, T::NAME)));
            if (word != "name") lowering_error("42601", std::format("syntax error at or near \"{}\"", text_of(get(o, T::NAME))), pos(o));
            x.name = "sequence_name";
            auto [schema, name] = qname(get(o, T::VALUE));
            if (!schema.empty()) x.names.push_back(std::move(schema));
            x.names.push_back(std::move(name));
        }
        else if (has(o, T::VALUE)) {
            const AnyVal v = get(o, T::VALUE);
            x.has_value = true;
            x.value = (has(v, T::OP) ? "-" : "") + std::string(text_of(get(v, T::VALUE)));
        }
        return x;
    }

    // IDENTITY_COL's kind: ALWAYS 'a', BY DEFAULT 'd'.
    char identity_kind(AnyVal n)
    {
        return lower(text_of(get(n, T::OP))) == "always" ? 'a' : 'd';
    }

    // G15: a collation's name as written, a qualified one's "schema.name".
    std::string collation_text(AnyVal c)
    {
        if (code_of(c) == T::QNAME) return ident(get(c, T::SCHEMA)) + "." + ident(get(c, T::NAME));
        return ident(c);
    }

    // P1b: PARTITION BY strategy (keys).
    std::shared_ptr<PartSpecDef> part_spec(AnyVal n)
    {
        auto r = std::make_shared<PartSpecDef>();
        r->strategy = lower(ident(get(n, T::NAME)));
        r->pos = pos(get(n, T::NAME));
        for (AnyVal e: items_of(get(n, T::ITEMS))) {
            PartKeyDef k;
            k.pos = pos(e);
            if (has(e, T::VALUE)) k.expr = expr(get(e, T::VALUE));
            else k.col = ident(get(e, T::NAME));
            // "(column)": a column's key (ComputePartitionAttrs' simple Var).
            if (k.expr && k.expr->kind == EK::column && k.expr->qual.empty() && k.expr->args.empty()) {
                k.col = k.expr->text;
                k.expr = nullptr;
            }
            if (has(e, T::RHS)) k.collation = collation_text(get(get(e, T::RHS), T::NAME));
            if (has(e, T::OP)) {
                const auto [sch, nm] = qname(get(e, T::OP));
                k.opclass = sch.empty() ? nm : sch + "." + nm;
            }
            r->keys.push_back(std::move(k));
        }
        return r;
    }

    // P1b: FOR VALUES IN (...) | FROM (...) TO (...) | WITH (...) | DEFAULT.
    std::shared_ptr<PartBoundDef> part_bound(AnyVal n)
    {
        auto r = std::make_shared<PartBoundDef>();
        r->pos = token_pos(n, get(n, T::KIND), 0);   // IN, FROM, WITH, DEFAULT: PostgreSQL's location
        const auto k = lower(std::string(text_of(get(n, T::KIND))));
        r->kind = k == "in" ? 'l' : k == "from" ? 'r' : k == "with" ? 'h' : 'd';
        if (r->kind == 'h') {
            for (AnyVal e: items_of(get(n, T::ITEMS))) {
                AnyVal v = get(e, T::VALUE);
                const auto t = std::string(text_of(get(v, T::VALUE)));
                int64_t x = 0;
                for (char c: t) {
                    if (c < '0' || c > '9' || x > std::numeric_limits<int32_t>::max()) {
                        x = -3;
                        break;
                    }
                    x = x * 10 + (c - '0');
                }
                if (x > std::numeric_limits<int32_t>::max()) x = -3;   // N-R5: not an Iconst (PostgreSQL's grammar)
                if (has(v, T::OP)) x = -2;
                r->hash.emplace_back(lower(ident(get(e, T::NAME))), std::make_pair(x, x < -1 ? pos(v) : pos(e)));
                r->hash_text.push_back(t);
            }
            return r;
        }
        if (r->kind == 'd') return r;
        for (AnyVal e: items_of(get(n, T::ITEMS))) (r->kind == 'l' ? r->values : r->lower).push_back(expr(e));
        for (AnyVal e: items_of(get(n, T::COLS))) r->upper.push_back(expr(e));
        return r;
    }

    ColumnDef column(Constraints& cs, AnyVal n, std::string_view table)
    {
        ColumnDef c;
        c.name = ident(get(n, T::NAME));
        if (has(n, T::TYPE)) c.type = type(get(n, T::TYPE));
        else c.options_only = true;   // P1b: a partition's column options
        std::string cname;
        // NULL / NOT NULL (PRIMARY KEY's too) declared: 1 null, 2 not null.
        int nullness = 0;
        bool has_default = false;
        for (AnyVal k: items_of(get(n, T::ITEMS))) {
            const int32_t code = code_of(k);
            const int nn = code == T::NULLABLE ? 1 : code == T::NOT_NULL || code == T::PRIMARY_KEY ? 2 : 0;
            if (nn) {
                if (nullness && nullness != nn) {
                    lowering_error("42601", std::format("conflicting NULL/NOT NULL declarations for column \"{}\" of table \"{}\"",
                                                        c.name, table), pos(k));
                }
                nullness = nn;
            }
            if (code == T::DEFAULT_VALUE) {
                if (has_default) {
                    lowering_error("42601", std::format("multiple default values specified for column \"{}\" of table \"{}\"",
                                                        c.name, table), pos(k));
                }
                has_default = true;
            }
            if (code == T::NOT_NULL) {
                c.not_null = true;
                if (!cname.empty()) c.nn_name = cname;   // E3: CONSTRAINT name NOT NULL
            }
            if (code == T::COLL_CLAUSE) {
                if (!c.type.collation.empty()) {
                    lowering_error("42601", "multiple COLLATE clauses not allowed", pos(k));
                }
                c.type.collation = collation_text(get(k, T::NAME));
                c.type.coll_pos = pos(k);
            }
            if (code == T::PRIMARY_KEY) {
                c.primary = true;
                cs.key(true, {c.name}, std::move(cname), pos(k));
            }
            if (code == T::UNIQUE_KEY) {
                c.unique = true;
                cs.key(false, {c.name}, std::move(cname));
            }
            if (code == T::DEFAULT_VALUE) c.default_ = expr(get(k, T::VALUE));
            if (code == T::CHECK) cs.check(expr(get(k, T::VALUE)), std::move(cname));
            if (code == T::REFERENCES) {
                cs.fkeys.push_back(foreign_key(k, {c.name}, std::move(cname), false));
                cs.last = 3;
            }
            if (code == T::GENERATED_COL) {
                // G4: gram.y's checks of the column's clauses.
                if (c.generated) {
                    lowering_error("42601", std::format("multiple generation clauses specified for column \"{}\" of table \"{}\"",
                                                        c.name, table), pos(k));
                }
                if (has_default) {
                    lowering_error("42601", std::format("both default and generation expression specified for column \"{}\" of table \"{}\"",
                                                        c.name, table), pos(k));
                }
                if (c.identity) {
                    lowering_error("42601", std::format("both identity and generation expression specified for column \"{}\" of table \"{}\"",
                                                        c.name, table), pos(k));
                }
                c.generated = expr(get(k, T::VALUE));
                c.gen_kind = has(k, T::OP) && lower(text_of(get(k, T::OP))) == "stored" ? 's' : 'v';
            }
            if (code == T::DEFAULT_VALUE && c.generated) {
                lowering_error("42601", std::format("both default and generation expression specified for column \"{}\" of table \"{}\"",
                                                    c.name, table), pos(k));
            }
            if (code == T::IDENTITY_COL && c.generated) {
                lowering_error("42601", std::format("both identity and generation expression specified for column \"{}\" of table \"{}\"",
                                                    c.name, table), pos(k));
            }
            if ((code == T::IDENTITY_COL && has_default) || (code == T::DEFAULT_VALUE && c.identity)) {
                lowering_error("42601", std::format("both default and identity specified for column \"{}\" of table \"{}\"",
                                                    c.name, table), pos(k));
            }
            if (code == T::IDENTITY_COL) {
                if (c.identity) {
                    lowering_error("42601", std::format("multiple identity specifications for column \"{}\" of table \"{}\"",
                                                        c.name, table), pos(k));
                }
                c.identity = identity_kind(k);
                for (AnyVal o: items_of(get(k, T::ITEMS))) c.identity_opts.push_back(seq_opt(o));
            }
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
        s->temp = has(n, T::KIND);
        if (s->temp && lower(text_of(get(n, T::KIND))) == "unlogged") {   // H-R8
            s->temp = false;
            s->unlogged = true;
        }
        s->name_pos = pos(get(n, T::NAME));
        AnyVal body = get(n, T::BODY);
        // ON COMMIT: after the columns, before AS query.
        for (AnyVal at: {n, body}) {
            if (!has(at, T::OP)) continue;
            const auto w = lower(text_of(get(get(at, T::OP), T::VALUE)));
            s->on_commit = w == "preserve" ? 'p' : w == "delete" ? 'd' : 'x';
        }
        rel_options(*s, get(n, T::WITH));
        if (code_of(body) == T::TABLE_AS) {
            rel_options(*s, get(body, T::WITH));
            s->names = names(get(body, T::COLS));
            if (has(body, T::NAME)) {   // G13: AS EXECUTE name(args)
                s->exec_name = ident(get(body, T::NAME));
                if (has(body, T::ARGS)) s->args = exprs(get(body, T::ARGS));
            }
            else {
                s->query = query(get(body, T::QUERY));
            }
            s->no_data = has(body, T::VALUE) && lower(text_of(get(get(body, T::VALUE), T::VALUE))) == "no";
            return s;
        }
        // P1b: PARTITION BY; PARTITION OF parent FOR VALUES.
        if (has(n, T::PARTITION)) s->part_spec = part_spec(get(n, T::PARTITION));
        if (has(n, T::TARGET)) {
            std::tie(s->part_parent_schema, s->part_parent) = qname(get(n, T::TARGET));
            s->part_parent_pos = pos(get(n, T::TARGET));
            s->part_bound = part_bound(get(n, T::VALUE));
        }
        Constraints cs;
        for (AnyVal e: items_of(get(body, T::ITEMS))) {
            switch (code_of(e)) {
            case T::COLUMN_DEF: s->columns.push_back(column(cs, e, s->name)); break;
            case T::TABLE_LIKE: {
                TableLike l;
                std::tie(l.schema, l.name) = qname(get(e, T::NAME));
                l.at = s->columns.size();
                l.pos = pos(get(e, T::NAME));
                for (AnyVal o: items_of(get(e, T::ITEMS))) {
                    const bool inc = lower(ident(get(o, T::VALUE))) == "including";
                    const bool exc = lower(ident(get(o, T::VALUE))) == "excluding";
                    AnyVal w = get(o, T::NAME);
                    const std::string what = lower(code_of(w) == T::WORD ? std::string(text_of(get(w, T::VALUE))) : ident(w));
                    static const std::pair<std::string_view, uint32_t> words[] = {
                        {"defaults", LikeDefaults}, {"constraints", LikeConstraints}, {"indexes", LikeIndexes},
                        {"all", LikeDefaults | LikeConstraints | LikeIndexes | LikeIdentity | LikeGenerated}, {"comments", 0}, {"compression", 0},
                        {"generated", LikeGenerated}, {"identity", LikeIdentity}, {"statistics", 0}, {"storage", 0}};
                    const auto* f = std::ranges::find_if(words, [&](const auto& x) { return x.first == what; });
                    if ((!inc && !exc) || f == std::end(words)) {
                        if (l.bad_option.empty()) {
                            l.bad_option = inc || exc ? what : lower(ident(get(o, T::VALUE)));
                            // The option's last word (its node has no span of its own).
                            if (const auto t = text(o); t.data()) {
                                size_t k = inc || exc ? t.find_last_of(" \t\r\n") : std::string_view::npos;
                                k = k == std::string_view::npos ? 0 : k + 1;
                                l.bad_pos = Pos(size_t(t.data() - src_.data()) + k);
                            }
                        }
                        continue;
                    }
                    l.including = inc ? l.including | f->second : l.including & ~f->second;
                }
                s->likes.push_back(std::move(l));
                break;
            }
            case T::NAMED_CONSTRAINT:
                if (has(e, T::NEG)) {   // P1c1: a partition's CHECK added NOT VALID (its SQL's)
                    cs.check(expr(get(e, T::VALUE)), {});
                    cs.name_last(ident(get(e, T::NAME)));
                    cs.checks.back().not_valid = true;
                    break;
                }
                table_constraint(cs, get(e, T::VALUE));
                cs.name_last(ident(get(e, T::NAME)));
                break;
            default: table_constraint(cs, e); break;
            }
        }
        // A key of the same columns as one before it is one key (Q-R37;
        // transformIndexConstraints': PRIMARY KEY (a), UNIQUE (a) made two).
        if (!cs.multiple_pk) {
            for (size_t i = 1; i < cs.keys.size();) {
                bool dup = false;
                size_t j = 0;
                for (; j < i && !dup; j++) dup = cs.keys[j] == cs.keys[i] && cs.includes[j] == cs.includes[i];   // PB4: and INCLUDE's
                if (dup) {
                    // An unnamed one takes the later one's name.
                    if (cs.key_names[j - 1].empty()) cs.key_names[j - 1] = std::move(cs.key_names[i]);
                    else if (!cs.key_names[i].empty()) {
                        s->dup_keys.emplace_back(cs.key_names[i], cs.keys[i]);
                        s->dup_key_includes.push_back(cs.includes[i]);
                    }
                    cs.keys.erase(cs.keys.begin() + ptrdiff_t(i));
                    cs.key_names.erase(cs.key_names.begin() + ptrdiff_t(i));
                    cs.includes.erase(cs.includes.begin() + ptrdiff_t(i));
                }
                else {
                    i++;
                }
            }
        }
        s->unique_keys = std::move(cs.keys);
        s->key_names = std::move(cs.key_names);
        s->key_includes = std::move(cs.includes);
        s->fkeys = std::move(cs.fkeys);
        s->checks = std::move(cs.checks);
        s->has_pk = cs.has_pk;
        s->multiple_pk = cs.multiple_pk;
        s->multiple_pk_pos = cs.multiple_pk_pos;
        return s;
    }

    std::string_view src_;
    std::string_view orig_;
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

// The first literal or comment the text does not close, scan.l's lexer
// errors: its start and the message (none: nullopt).
std::optional<std::pair<size_t, const char*>> unterminated(std::string_view src)
{
    const size_t n = src.size();
    auto ident_char = [](char x) { return std::isalnum(uint8_t(x)) || x == '_' || x == '$' || uint8_t(x) >= 0x80; };
    for (size_t i = 0; i < n;) {
        const char c = src[i];
        if (c == '\'' || c == '"') {
            const bool escapes = c == '\'' && i > 0 && (src[i - 1] == 'E' || src[i - 1] == 'e')
                                 && !(i > 1 && ident_char(src[i - 2]));
            size_t j = i + 1;
            bool closed = false;
            while (j < n) {
                if (escapes && src[j] == '\\') { j += 2; continue; }
                if (src[j] == c) {
                    if (j + 1 < n && src[j + 1] == c) { j += 2; continue; }
                    closed = true;
                    break;
                }
                j++;
            }
            if (!closed) {
                const size_t at = escapes ? i - 1 : i;
                return std::pair{at, c == '"' ? "unterminated quoted identifier" : "unterminated quoted string"};
            }
            i = j + 1;
            continue;
        }
        if (c == '-' && i + 1 < n && src[i + 1] == '-') {
            const size_t e = src.find('\n', i);
            i = e == std::string_view::npos ? n : e;
            continue;
        }
        if (c == '$') {
            if (i > 0 && ident_char(src[i - 1])) {
                i++;
                continue;
            }
            size_t j = i + 1;
            while (j < n && (std::isalnum(uint8_t(src[j])) || src[j] == '_' || uint8_t(src[j]) >= 0x80)) j++;
            if (j < n && src[j] == '$' && !(j > i + 1 && std::isdigit(uint8_t(src[i + 1])))) {
                const std::string_view tag = src.substr(i, j - i + 1);
                const size_t end = src.find(tag, j + 1);
                if (end == std::string_view::npos) return std::pair{i, "unterminated dollar-quoted string"};
                i = end + tag.size();
                continue;
            }
            i = j;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            int depth = 0;
            size_t j = i;
            while (j < n) {
                if (src[j] == '/' && j + 1 < n && src[j + 1] == '*') {
                    depth++;
                    j += 2;
                }
                else if (src[j] == '*' && j + 1 < n && src[j + 1] == '/') {
                    j += 2;
                    if (--depth == 0) break;
                }
                else j++;
            }
            if (depth > 0) return std::pair{i, "unterminated /* comment"};
            i = j;
            continue;
        }
        i++;
    }
    return std::nullopt;
}

// PostgreSQL's comments nest (/* /* */ */); the grammar's skip rule does
// not. A text with a nested one is parsed with its comments blanked (their
// bytes spaces, newlines kept: the positions stay), so a comment ends where
// PostgreSQL's does (Q-R10: msql_exec and the prepare/tail loop split
// `SELECT 1 /* /* */; SELECT 2; /* */` differently).
// A dollar-quoted string with a tag ($q$...$q$, F57): the grammar's lexer
// has no back-references, so it is parsed as `$$xx...xx$$` of the same length
// (newlines kept), its value read from the original text (Lower::orig_).
// Nothing to change: nullopt.
std::optional<std::string> blank_nested_comments(std::string_view src)
{
    if (src.find("/*") == std::string_view::npos && src.find('$') == std::string_view::npos) return std::nullopt;
    std::string out(src);
    bool nested = false, masked = false;
    auto ident_char = [](char x) { return std::isalnum(uint8_t(x)) || x == '_' || x == '$' || uint8_t(x) >= 0x80; };
    const size_t n = src.size();
    for (size_t i = 0; i < n;) {
        const char c = src[i];
        if (c == '\'' || c == '"') {
            const bool escapes = c == '\'' && i > 0 && (src[i - 1] == 'E' || src[i - 1] == 'e');
            size_t j = i + 1;
            while (j < n) {
                if (escapes && src[j] == '\\') { j += 2; continue; }
                if (src[j] == c) {
                    if (j + 1 < n && src[j + 1] == c) { j += 2; continue; }
                    break;
                }
                j++;
            }
            i = j + 1;
            continue;
        }
        if (c == '-' && i + 1 < n && src[i + 1] == '-') {
            const size_t e = src.find('\n', i);
            i = e == std::string_view::npos ? n : e;
            continue;
        }
        if (c == '$') {
            // An identifier's `$` (a$b) starts no string (scan.l's).
            if (i > 0 && ident_char(src[i - 1])) {
                i++;
                continue;
            }
            size_t j = i + 1;
            while (j < n && (std::isalnum(uint8_t(src[j])) || src[j] == '_' || uint8_t(src[j]) >= 0x80)) j++;
            if (j < n && src[j] == '$' && !(j > i + 1 && std::isdigit(uint8_t(src[i + 1])))) {
                const std::string_view tag = src.substr(i, j - i + 1);
                const size_t end = src.find(tag, j + 1);
                if (end != std::string_view::npos && tag.size() > 2) {
                    const size_t stop = end + tag.size();
                    out[i] = out[i + 1] = '$';
                    for (size_t k = i + 2; k + 2 < stop; k++) out[k] = src[k] == '\n' ? '\n' : 'x';
                    out[stop - 2] = out[stop - 1] = '$';
                    masked = true;
                }
                i = end == std::string_view::npos ? n : end + tag.size();
                continue;
            }
            i = j;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            int depth = 0;
            size_t j = i;
            while (j < n) {
                if (src[j] == '/' && j + 1 < n && src[j + 1] == '*') {
                    if (++depth > 1) nested = true;
                    j += 2;
                }
                else if (src[j] == '*' && j + 1 < n && src[j + 1] == '/') {
                    j += 2;
                    if (--depth == 0) break;
                }
                else j++;
            }
            if (depth > 0) return std::nullopt;   // unterminated: the parser's error
            for (size_t k = i; k < j; k++) {
                if (out[k] != '\n') out[k] = ' ';
            }
            i = j;
            continue;
        }
        i++;
    }
    if (!nested && !masked) return std::nullopt;
    return out;
}

Expected<std::vector<StmtP>> parse_sql(std::string_view source)
{
    StackAnchor anchor;
    LOGOS_TRY_VOID(check_nesting(source));
    const std::string_view original = source;
    const auto blanked = blank_nested_comments(source);
    if (blanked) source = *blanked;
    sql_grammar::SqlParser p(source);
    auto doc = p.parse_script();
    if (!doc || doc.root().is_null() || !p.at_eof()) {
        const auto last = p.furthest_text();
        const size_t from = last.data() ? size_t(last.data() - source.data()) + last.size() : 0;
        const auto text = token_at(original, from);   // as written (a masked $tag$ string's)
        // PostgreSQL's: the message names the token, the position (S1) says where.
        const size_t at = text.empty() ? original.size() : size_t(text.data() - original.data());
        // A literal not closed before the error's place: the lexer's error, its
        // text to the input's end (scan.l's).
        if (auto u = unterminated(original); u && u->first <= at) {
            return make_error(ErrorCode::PARSE_ERROR, "{} at or near \"{}\" (SQLSTATE 42601 at {})", u->second,
                              original.substr(u->first), u->first);
        }
        // A number run into a name (scan.l's *_junk, the grammar's NUMJUNK).
        const bool junk = !text.empty() && (std::isdigit(static_cast<unsigned char>(text[0])) || text[0] == '.') &&
                          text.find_first_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_") != std::string_view::npos;
        if (junk) {
            std::string_view t = text;
            // "1e+": the sign is the literal's too (scan.l's realfail).
            const size_t end = size_t(t.data() - original.data()) + t.size();
            if ((t.back() == 'e' || t.back() == 'E') && end < original.size() && (original[end] == '+' || original[end] == '-')) {
                t = original.substr(size_t(t.data() - original.data()), t.size() + 1);
            }
            // A prefix without its digits: scan.l's {hex,oct,bin}fail.
            const char* kind = t.size() >= 2 && t[0] == '0' ? (t[1] == 'x' || t[1] == 'X') ? "hexadecimal"
                                                             : (t[1] == 'o' || t[1] == 'O') ? "octal"
                                                             : (t[1] == 'b' || t[1] == 'B') ? "binary" : nullptr
                                                            : nullptr;
            if (kind && (t.size() == 2 || t[2] == '_')) {
                return make_error(ErrorCode::PARSE_ERROR, "invalid {} integer at or near \"{}\" (SQLSTATE 42601 at {})", kind,
                                  t, at);
            }
            return make_error(ErrorCode::PARSE_ERROR, "trailing junk after numeric literal at or near \"{}\" (SQLSTATE 42601 at {})",
                              t, at);
        }
        return make_error(ErrorCode::PARSE_ERROR, "syntax error at {} (SQLSTATE 42601 at {})",
                          text.empty() ? std::string("end of input") : std::format("or near \"{}\"", text), at);
    }
    Lower lower(source, original);
    auto r = lower.script(doc.root());
    if (lower.too_deep) return stack_depth_error();
    if (lower.literal_error) {
        const auto& le = *lower.literal_error;
        auto e = sql_error_detail_hint(le.state, le.message, {}, le.hint);
        if (!le.at) return e;
        return std::unexpected(with_position(std::move(e.error()), uint32_t(*le.at)));
    }
    if (lower.nonassoc) {
        return make_error(ErrorCode::PARSE_ERROR, "syntax error at or near \"{}\" (SQLSTATE 42601 at {})", lower.nonassoc->second,
                          lower.nonassoc->first);
    }
    return r;
}

}
