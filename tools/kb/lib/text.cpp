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

// The text pieces of kb: comments, normalization, stamps, the extent of a C++
// declaration, the entries of a Writ map.

#include <vector>
#include <memoria/kb/kb.hpp>

#include <memoria/core/tools/sha256.hpp>

#include <cctype>

namespace memoria::kb {

namespace {

bool ident_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

bool space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

// The end of a string literal that opens at `i` (its '"' or '\''), one past the
// closing quote; a raw string when `raw`. Newlines in an unterminated ordinary
// literal end it, so one bad quote does not eat the file.
std::size_t literal_end(std::string_view t, std::size_t i, bool raw) {
    const char q = t[i];
    if (raw) {
        // R"delim( ... )delim"
        const std::size_t paren = t.find('(', i + 1);
        if (paren == std::string_view::npos) return t.size();
        const std::string close = ")" + std::string(t.substr(i + 1, paren - i - 1)) + "\"";
        const std::size_t e = t.find(close, paren + 1);
        return e == std::string_view::npos ? t.size() : e + close.size();
    }
    std::size_t j = i + 1;
    while (j < t.size()) {
        if (t[j] == '\\') { j += 2; continue; }
        if (t[j] == q) return j + 1;
        if (t[j] == '\n') return j;
        j++;
    }
    return t.size();
}

// Whether the '"' at `i` opens a raw string: R"..., u8R"..., LR"... .
bool raw_string_at(std::string_view t, std::size_t i) {
    if (i == 0 || t[i - 1] != 'R') return false;
    std::size_t p = i - 1;
    // The prefix before R: nothing, u8, u, U, L.
    std::size_t s = p;
    while (s > 0 && ident_char(t[s - 1])) s--;
    const std::string_view prefix = t.substr(s, p - s);
    return prefix.empty() || prefix == "u8" || prefix == "u" || prefix == "U" || prefix == "L";
}

// Whether the '\'' at `i` is a digit separator (1'000), not a character literal.
bool digit_separator_at(std::string_view t, std::size_t i) {
    return i > 0 && std::isxdigit(static_cast<unsigned char>(t[i - 1])) &&
           i + 1 < t.size() && std::isxdigit(static_cast<unsigned char>(t[i + 1])) &&
           [&] {
               // A number, not an identifier ending in a hex letter: scan back.
               std::size_t s = i;
               while (s > 0 && (ident_char(t[s - 1]) || t[s - 1] == '\'')) s--;
               return std::isdigit(static_cast<unsigned char>(t[s]));
           }();
}

std::string collapse(std::string_view t) {
    std::string out;
    out.reserve(t.size());
    bool pending = false;
    for (char c: t) {
        if (space(c)) { pending = !out.empty(); continue; }
        if (pending) { out += ' '; pending = false; }
        out += c;
    }
    return out;
}

}

std::string blank_comments(std::string_view t, bool cpp) {
    std::string out(t);
    std::size_t i = 0;
    while (i < t.size()) {
        const char c = t[i];
        if (c == '/' && i + 1 < t.size() && t[i + 1] == '/') {
            while (i < t.size() && t[i] != '\n') out[i++] = ' ';
            continue;
        }
        if (c == '/' && i + 1 < t.size() && t[i + 1] == '*') {
            const std::size_t e = t.find("*/", i + 2);
            const std::size_t stop = e == std::string_view::npos ? t.size() : e + 2;
            for (; i < stop; i++) if (t[i] != '\n') out[i] = ' ';
            continue;
        }
        if (c == '"') { i = literal_end(t, i, cpp && raw_string_at(t, i)); continue; }
        if (cpp && c == '\'' && !digit_separator_at(t, i)) { i = literal_end(t, i, false); continue; }
        i++;
    }
    return out;
}

std::string normalize_code(std::string_view text) {
    return collapse(blank_comments(text, true));
}

std::string normalize_markdown(std::string_view text) {
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        if (text.substr(i, 4) == "<!--") {
            const std::size_t e = text.find("-->", i + 4);
            i = e == std::string_view::npos ? text.size() : e + 3;
            out += ' ';
            continue;
        }
        out += text[i++];
    }
    return collapse(out);
}

std::string stamp_of(std::string_view normalized) {
    static constexpr char hex[] = "0123456789abcdef";
    const auto d = Sha256::hash(normalized);
    std::string s;
    for (std::size_t i = 0; i < 8; i++) {
        s += hex[d[i] >> 4];
        s += hex[d[i] & 15];
    }
    return s;
}

std::size_t line_of(std::string_view text, std::size_t offset) {
    std::size_t line = 1;
    for (std::size_t i = 0; i < offset && i < text.size(); i++) {
        if (text[i] == '\n') line++;
    }
    return line;
}

// The declaration after an anchor: up to a ';' at depth 0, or to the '}' that
// closes its body. A '{' at depth 0 right after `name` preceded by ':' or ','
// (a member initializer, `: x{1}, y{2}`, or an enum's base, `enum E : T {`) is
// not taken for the body: the scan goes on, and an enum or a class still ends at
// its ';'. Nor is the braces of a requires-expression (`requires { ... }`,
// `requires (T t) { ... }`): M-R10, the covered text ended at their '}', and a
// constrained function's body or a concept's rest went unstamped. Preprocessor
// lines are skipped.
std::size_t declaration_end(std::string_view text, std::size_t offset) {
    const std::string t = blank_comments(text, true);
    std::size_t i = offset;
    // The open groups: '(' and '[', 'R' a requires-expression's parameters,
    // 'b' the body, 'o' other braces (initializers, requires-expressions).
    std::vector<char> open;
    bool body = false;
    bool after_requires_params = false;
    std::string prev, prevprev;   // the last two tokens at any depth
    bool line_start = true;

    auto push = [&](std::string tok) { prevprev = std::move(prev); prev = std::move(tok); };

    while (i < t.size()) {
        const char c = t[i];
        if (c == '\n') { line_start = true; i++; continue; }
        if (space(c)) { i++; continue; }
        if (line_start && c == '#') {
            // A preprocessor line, with its continuations.
            while (i < t.size() && t[i] != '\n') {
                if (t[i] == '\\' && i + 1 < t.size() && t[i + 1] == '\n') i++;
                i++;
            }
            continue;
        }
        line_start = false;
        const bool requires_params_before = after_requires_params;
        after_requires_params = false;
        if (c == '"') { i = literal_end(t, i, raw_string_at(t, i)); push("\"\""); continue; }
        if (c == '\'' && !digit_separator_at(t, i)) { i = literal_end(t, i, false); push("''"); continue; }
        if (ident_char(c)) {
            const std::size_t s = i;
            while (i < t.size() && (ident_char(t[i]) || (t[i] == '\'' && digit_separator_at(t, i)))) i++;
            push(std::string(t.substr(s, i - s)));
            continue;
        }
        if (c == ':' && i + 1 < t.size() && t[i + 1] == ':') { i += 2; push("::"); continue; }

        if (c == '(' || c == '[') {
            // `requires (T t) { ... }` is a requires-expression where an
            // expression starts (after `requires`, `=`, `&&`, `||`, `(`, `!`,
            // `,`); `f() requires (C<T>) { ... }` is a clause and its body.
            const bool expr_start = prevprev == "requires" || prevprev == "=" || prevprev == "&" ||
                                    prevprev == "|" || prevprev == "(" || prevprev == "!" || prevprev == ",";
            open.push_back(c == '(' && prev == "requires" && expr_start ? 'R' : c);
        }
        else if (c == ')' || c == ']') {
            if (!open.empty()) {
                after_requires_params = open.back() == 'R';
                open.pop_back();
            }
        }
        else if (c == '{') {
            char kind = 'o';
            if (open.empty() && !body) {
                const bool name_before = !prev.empty() && ident_char(prev[0]);
                const bool initializer = name_before && (prevprev == ":" || prevprev == ",");
                const bool requires_expr = prev == "requires" || requires_params_before;
                if (!initializer && !requires_expr) {
                    body = true;
                    kind = 'b';
                }
            }
            open.push_back(kind);
        }
        else if (c == '}') {
            if (open.empty()) return i;   // the enclosing scope ends: nothing more
            const char kind = open.back();
            open.pop_back();
            if (kind == 'b' && open.empty()) return i + 1;
        }
        else if (c == ';' && open.empty()) {
            return i + 1;
        }
        push(std::string(1, c));
        i++;
    }
    return t.size();
}

std::vector<KeySpan> map_entries(std::string_view t, std::size_t open) {
    std::vector<KeySpan> out;
    std::size_t i = open + 1;
    auto skip = [&] { while (i < t.size() && space(t[i])) i++; };
    while (true) {
        skip();
        if (i >= t.size() || t[i] == '}') break;
        KeySpan k;
        k.key_pos = i;
        if (t[i] == '"') {
            const std::size_t e = literal_end(t, i, false);
            std::string key;
            for (std::size_t j = i + 1; j + 1 < e; j++) {
                if (t[j] == '\\' && j + 2 < e) j++;
                key += t[j];
            }
            k.key = std::move(key);
            i = e;
        }
        else {
            const std::size_t s = i;
            while (i < t.size() && (ident_char(t[i]) || t[i] == '$')) i++;
            if (i == s) break;
            k.key = std::string(t.substr(s, i - s));
        }
        skip();
        if (i >= t.size() || t[i] != ':') break;
        i++;
        skip();
        k.value_begin = i;
        int depth = 0;
        while (i < t.size()) {
            const char c = t[i];
            if (c == '"') { i = literal_end(t, i, false); continue; }
            if (c == '{' || c == '[' || c == '(') depth++;
            else if (c == '}' || c == ']' || c == ')') {
                if (depth == 0) break;
                depth--;
            }
            else if (c == ',' && depth == 0) break;
            i++;
        }
        std::size_t e = i;
        while (e > k.value_begin && space(t[e - 1])) e--;
        k.value_end = e;
        out.push_back(std::move(k));
        if (i < t.size() && t[i] == ',') i++;
    }
    return out;
}

}
