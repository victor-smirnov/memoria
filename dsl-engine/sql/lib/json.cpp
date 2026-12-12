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

// PostgreSQL's src/common/jsonapi.c (its recursive descent, not the
// incremental parser) and json_errsave_error / report_json_context of
// src/backend/utils/adt/jsonfuncs.c, the server's encoding UTF-8.

#include <memoria/sql/json.hpp>
#include <memoria/sql/database.hpp>

#include "engine.hpp"

#include <format>

namespace memoria::sql {

namespace {

enum class Tok: uint8_t { invalid, object_start, object_end, array_start, array_end, comma, colon, string, number, true_, false_, null, end };

enum class Err: uint8_t {
    success,
    escaping_invalid,
    escaping_required,
    expected_end,
    expected_array_first,
    expected_array_next,
    expected_colon,
    expected_json,
    expected_more,
    expected_object_first,
    expected_object_next,
    expected_string,
    invalid_token,
    code_point_zero,
    unicode_escape_format,
    high_surrogate,
    low_surrogate,
    nesting,
    sem,   // a handler's error: in Lexer::sem_error
};

enum class Ctx: uint8_t { value, string, array_start, array_next, object_start, object_label, object_next, end };

// pg_utf_mblen: a UTF-8 character's length by its first byte.
int utf8_len(unsigned char c) noexcept
{
    if (c < 0x80) return 1;
    if ((c & 0xe0) == 0xc0) return 2;
    if ((c & 0xf0) == 0xe0) return 3;
    if ((c & 0xf8) == 0xf0) return 4;
    return 1;
}

bool alnum(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || (static_cast<unsigned char>(c) & 0x80);
}

void append_utf8(std::string& out, uint32_t cp)
{
    if (cp < 0x80) {
        out.push_back(char(cp));
    }
    else if (cp < 0x800) {
        out.push_back(char(0xc0 | (cp >> 6)));
        out.push_back(char(0x80 | (cp & 0x3f)));
    }
    else if (cp < 0x10000) {
        out.push_back(char(0xe0 | (cp >> 12)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(char(0x80 | (cp & 0x3f)));
    }
    else {
        out.push_back(char(0xf0 | (cp >> 18)));
        out.push_back(char(0x80 | ((cp >> 12) & 0x3f)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(char(0x80 | (cp & 0x3f)));
    }
}

// PostgreSQL's limit is its stack depth (check_stack_depth); a fixed one
// here: the recursion's frames are small.
constexpr int MaxDepth = 6400;

struct Lexer {
    const char* input;
    const char* end;
    bool decode;
    JsonEvents* events;

    const char* token_start{};       // null at the end
    const char* token_terminator{};
    const char* line_start{};
    int line_number{1};
    Tok token{Tok::invalid};   // PostgreSQL's JSON_TOKEN_INVALID before the first
    std::string strval;
    Error sem_error;
    int depth{};

    Lexer(std::string_view text, bool d, JsonEvents* ev):
        input(text.data()), end(text.data() + text.size()), decode(d), events(ev)
    {
        token_terminator = input;
        line_start = input;
    }

    Err lex()
    {
        const char* s = token_terminator;
        while (s < end && (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')) {
            if (*s++ == '\n') {
                ++line_number;
                line_start = s;
            }
        }
        token_start = s;
        if (s >= end) {
            token_start = nullptr;
            token_terminator = s;
            token = Tok::end;
            return Err::success;
        }
        switch (*s) {
            case '{': token_terminator = s + 1; token = Tok::object_start; return Err::success;
            case '}': token_terminator = s + 1; token = Tok::object_end; return Err::success;
            case '[': token_terminator = s + 1; token = Tok::array_start; return Err::success;
            case ']': token_terminator = s + 1; token = Tok::array_end; return Err::success;
            case ',': token_terminator = s + 1; token = Tok::comma; return Err::success;
            case ':': token_terminator = s + 1; token = Tok::colon; return Err::success;
            case '"': {
                const Err e = lex_string();
                if (e != Err::success) return e;
                token = Tok::string;
                return Err::success;
            }
            case '-': {
                const Err e = lex_number(s + 1);
                if (e != Err::success) return e;
                token = Tok::number;
                return Err::success;
            }
            case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8': case '9': {
                const Err e = lex_number(s);
                if (e != Err::success) return e;
                token = Tok::number;
                return Err::success;
            }
            default: {
                const char* p = s;
                while (p < end && alnum(*p)) ++p;
                if (p == s) {
                    token_terminator = s + 1;
                    return Err::invalid_token;
                }
                token_terminator = p;
                const std::string_view w(s, size_t(p - s));
                if (w == "true") token = Tok::true_;
                else if (w == "null") token = Tok::null;
                else if (w == "false") token = Tok::false_;
                else return Err::invalid_token;
                return Err::success;
            }
        }
    }

    Err fail_at_char_end(const char* s, Err e)
    {
        const int n = utf8_len(static_cast<unsigned char>(*s));
        token_terminator = n <= end - s ? s + n : end;
        return e;
    }

    Err lex_string()
    {
        if (decode) strval.clear();
        int hi = -1;
        const char* s = token_start;
        for (;;) {
            ++s;
            if (s >= end) {
                token_terminator = s;
                return Err::invalid_token;
            }
            if (*s == '"') break;
            if (*s == '\\') {
                ++s;
                if (s >= end) {
                    token_terminator = s;
                    return Err::invalid_token;
                }
                if (*s == 'u') {
                    int ch = 0;
                    for (int i = 1; i <= 4; i++) {
                        ++s;
                        if (s >= end) {
                            token_terminator = s;
                            return Err::invalid_token;
                        }
                        if (*s >= '0' && *s <= '9') ch = ch * 16 + (*s - '0');
                        else if (*s >= 'a' && *s <= 'f') ch = ch * 16 + (*s - 'a') + 10;
                        else if (*s >= 'A' && *s <= 'F') ch = ch * 16 + (*s - 'A') + 10;
                        else return fail_at_char_end(s, Err::unicode_escape_format);
                    }
                    if (decode) {
                        if (ch >= 0xD800 && ch <= 0xDBFF) {
                            if (hi != -1) return fail_at_char_end(s, Err::high_surrogate);
                            hi = ch;
                            continue;
                        }
                        if (ch >= 0xDC00 && ch <= 0xDFFF) {
                            if (hi == -1) return fail_at_char_end(s, Err::low_surrogate);
                            ch = ((hi & 0x3FF) << 10) + 0x10000 + (ch & 0x3FF);
                            hi = -1;
                        }
                        if (hi != -1) return fail_at_char_end(s, Err::low_surrogate);
                        if (ch == 0) return fail_at_char_end(s, Err::code_point_zero);
                        append_utf8(strval, uint32_t(ch));
                    }
                }
                else if (decode) {
                    if (hi != -1) return fail_at_char_end(s, Err::low_surrogate);
                    switch (*s) {
                        case '"': case '\\': case '/': strval.push_back(*s); break;
                        case 'b': strval.push_back('\b'); break;
                        case 'f': strval.push_back('\f'); break;
                        case 'n': strval.push_back('\n'); break;
                        case 'r': strval.push_back('\r'); break;
                        case 't': strval.push_back('\t'); break;
                        default:
                            token_start = s;
                            return fail_at_char_end(s, Err::escaping_invalid);
                    }
                }
                else if (std::string_view("\"\\/bfnrt").find(*s) == std::string_view::npos) {
                    token_start = s;
                    return fail_at_char_end(s, Err::escaping_invalid);
                }
            }
            else {
                if (hi != -1) return fail_at_char_end(s, Err::low_surrogate);
                const char* p = s;
                for (; p < end; p++) {
                    if (*p == '\\' || *p == '"') break;
                    if (static_cast<unsigned char>(*p) <= 31) {
                        token_terminator = p;
                        return Err::escaping_required;
                    }
                }
                if (decode) strval.append(s, size_t(p - s));
                s = p - 1;
            }
        }
        if (hi != -1) {
            token_terminator = s + 1;
            return Err::low_surrogate;
        }
        token_terminator = s + 1;
        return Err::success;
    }

    Err lex_number(const char* s)
    {
        bool error = false;
        if (s < end && *s == '0') {
            ++s;
        }
        else if (s < end && *s >= '1' && *s <= '9') {
            do ++s;
            while (s < end && *s >= '0' && *s <= '9');
        }
        else {
            error = true;
        }
        if (s < end && *s == '.') {
            ++s;
            if (s == end || *s < '0' || *s > '9') {
                error = true;
            }
            else {
                do ++s;
                while (s < end && *s >= '0' && *s <= '9');
            }
        }
        if (s < end && (*s == 'e' || *s == 'E')) {
            ++s;
            if (s < end && (*s == '+' || *s == '-')) ++s;
            if (s == end || *s < '0' || *s > '9') {
                error = true;
            }
            else {
                do ++s;
                while (s < end && *s >= '0' && *s <= '9');
            }
        }
        for (; s < end && alnum(*s); s++) error = true;
        token_terminator = s;
        return error ? Err::invalid_token : Err::success;
    }

    Err parse_error(Ctx ctx) const
    {
        if (token_start == nullptr || token == Tok::end) return Err::expected_more;
        switch (ctx) {
            case Ctx::end: return Err::expected_end;
            case Ctx::value: return Err::expected_json;
            case Ctx::string: return Err::expected_string;
            case Ctx::array_start: return Err::expected_array_first;
            case Ctx::array_next: return Err::expected_array_next;
            case Ctx::object_start: return Err::expected_object_first;
            case Ctx::object_label: return Err::expected_colon;
            case Ctx::object_next: return Err::expected_object_next;
        }
        return Err::success;
    }

    Err expect(Ctx ctx, Tok t)
    {
        if (token == t) return lex();
        return parse_error(ctx);
    }

    Err sem(Expected<void>&& r)
    {
        if (r) return Err::success;
        sem_error = std::move(r.error());
        return Err::sem;
    }

    Err parse_value()
    {
        switch (token) {
            case Tok::object_start: return parse_object();
            case Tok::array_start: return parse_array();
            default: return parse_scalar();
        }
    }

    Err raw_of(const char* begin, const char* end)
    {
        if (!events || !events->wants_raw()) return Err::success;
        return sem(events->raw(std::string_view(begin, size_t(end - begin))));
    }

    Err parse_scalar()
    {
        const Tok t = token;
        JsonScalar k;
        switch (t) {
            case Tok::string: k = JsonScalar::string; break;
            case Tok::number: k = JsonScalar::number; break;
            case Tok::true_: k = JsonScalar::true_; break;
            case Tok::false_: k = JsonScalar::false_; break;
            case Tok::null: k = JsonScalar::null; break;
            default: return parse_error(Ctx::value);
        }
        if (!events) return lex();
        const char* begin = token_start;
        const char* end_of = token_terminator;
        std::string val;
        if (t == Tok::string) {
            val = decode ? strval : std::string(token_start + 1, size_t(token_terminator - token_start - 2));
        }
        else {
            val.assign(token_start, size_t(token_terminator - token_start));
        }
        if (const Err e = lex(); e != Err::success) return e;
        if (const Err e = sem(events->scalar(k, val)); e != Err::success) return e;
        return raw_of(begin, end_of);
    }

    Err parse_field()
    {
        if (token != Tok::string) return parse_error(Ctx::string);
        if (events) {
            const std::string name = decode ? strval : std::string(token_start + 1, size_t(token_terminator - token_start - 2));
            if (const Err e = lex(); e != Err::success) return e;
            if (const Err e = expect(Ctx::object_label, Tok::colon); e != Err::success) return e;
            if (const Err e = sem(events->key(name)); e != Err::success) return e;
        }
        else {
            if (const Err e = lex(); e != Err::success) return e;
            if (const Err e = expect(Ctx::object_label, Tok::colon); e != Err::success) return e;
        }
        return parse_value();
    }

    Err parse_object()
    {
        const char* begin = token_start;
        if (++depth > MaxDepth) return Err::nesting;
        if (events) {
            if (const Err e = sem(events->object_start()); e != Err::success) return e;
        }
        if (const Err e = lex(); e != Err::success) return e;
        Err r = Err::success;
        switch (token) {
            case Tok::string:
                r = parse_field();
                while (r == Err::success && token == Tok::comma) {
                    r = lex();
                    if (r != Err::success) break;
                    r = parse_field();
                }
                break;
            case Tok::object_end: break;
            default: r = parse_error(Ctx::object_start);
        }
        if (r != Err::success) return r;
        const char* end_of = token_terminator;
        if (const Err e = expect(Ctx::object_next, Tok::object_end); e != Err::success) return e;
        --depth;
        if (!events) return Err::success;
        if (const Err e = sem(events->object_end()); e != Err::success) return e;
        return raw_of(begin, end_of);
    }

    Err parse_array()
    {
        const char* begin = token_start;
        if (++depth > MaxDepth) return Err::nesting;
        if (events) {
            if (const Err e = sem(events->array_start()); e != Err::success) return e;
        }
        Err r = expect(Ctx::array_start, Tok::array_start);
        if (r == Err::success && token != Tok::array_end) {
            r = parse_value();
            while (r == Err::success && token == Tok::comma) {
                r = lex();
                if (r != Err::success) break;
                r = parse_value();
            }
        }
        if (r != Err::success) return r;
        const char* end_of = token_terminator;
        if (const Err e = expect(Ctx::array_next, Tok::array_end); e != Err::success) return e;
        --depth;
        if (!events) return Err::success;
        if (const Err e = sem(events->array_end()); e != Err::success) return e;
        return raw_of(begin, end_of);
    }

    Err parse()
    {
        if (const Err e = lex(); e != Err::success) return e;
        if (const Err e = parse_value(); e != Err::success) return e;
        return expect(Ctx::end, Tok::end);
    }

    std::string token_text() const
    {
        return std::string(token_start, size_t(token_terminator - token_start));
    }

    std::string detail(Err e) const
    {
        switch (e) {
            case Err::escaping_invalid: return std::format("Escape sequence \"\\{}\" is invalid.", token_text());
            case Err::escaping_required:
                return std::format("Character with value 0x{:02x} must be escaped.", unsigned(static_cast<unsigned char>(*token_terminator)));
            case Err::expected_end: return std::format("Expected end of input, but found \"{}\".", token_text());
            case Err::expected_array_first: return std::format("Expected array element or \"]\", but found \"{}\".", token_text());
            case Err::expected_array_next: return std::format("Expected \",\" or \"]\", but found \"{}\".", token_text());
            case Err::expected_colon: return std::format("Expected \":\", but found \"{}\".", token_text());
            case Err::expected_json: return std::format("Expected JSON value, but found \"{}\".", token_text());
            case Err::expected_more: return "The input string ended unexpectedly.";
            case Err::expected_object_first: return std::format("Expected string or \"}}\", but found \"{}\".", token_text());
            case Err::expected_object_next: return std::format("Expected \",\" or \"}}\", but found \"{}\".", token_text());
            case Err::expected_string: return std::format("Expected string, but found \"{}\".", token_text());
            case Err::invalid_token: return std::format("Token \"{}\" is invalid.", token_text());
            case Err::code_point_zero: return "\\u0000 cannot be converted to text.";
            case Err::unicode_escape_format: return "\"\\u\" must be followed by four hexadecimal digits.";
            case Err::high_surrogate: return "Unicode high surrogate must not follow a high surrogate.";
            case Err::low_surrogate: return "Unicode low surrogate must follow a high surrogate.";
            default: return {};
        }
    }

    // report_json_context.
    std::string context() const
    {
        const char* cs = line_start;
        const char* ce = token_terminator;
        while (ce - cs >= 50) {
            if (static_cast<unsigned char>(*cs) & 0x80) {
                cs += std::min<ptrdiff_t>(utf8_len(static_cast<unsigned char>(*cs)), ce - cs);
            }
            else {
                ++cs;
            }
        }
        if (cs - line_start <= 3) cs = line_start;
        const char* prefix = cs > line_start ? "..." : "";
        const char* suffix = token != Tok::end && ce < end && *ce != '\n' && *ce != '\r' ? "..." : "";
        return std::format("JSON data, line {}: {}{}{}", line_number, prefix, std::string_view(cs, size_t(ce - cs)), suffix);
    }
};

}

Expected<void> json_parse(std::string_view text, JsonEvents* events, bool decode)
{
    Lexer lex(text, decode, events);
    const Err e = lex.parse();
    switch (e) {
        case Err::success: return {};
        case Err::sem: return std::unexpected(std::move(lex.sem_error));
        case Err::nesting: return sql_error("54001", "stack depth limit exceeded");
        case Err::code_point_zero:
            return sql_error_context("22P05", "unsupported Unicode escape sequence", lex.detail(e), lex.context());
        default:
            return sql_error_context("22P02", "invalid input syntax for type json", lex.detail(e), lex.context());
    }
}

void json_escape(std::string& out, std::string_view s)
{
    out.push_back('"');
    for (char c: s) {
        switch (c) {
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            default:
                if (static_cast<unsigned char>(c) < ' ') {
                    out += std::format("\\u{:04x}", unsigned(c));
                }
                else {
                    out.push_back(c);
                }
        }
    }
    out.push_back('"');
}

}
