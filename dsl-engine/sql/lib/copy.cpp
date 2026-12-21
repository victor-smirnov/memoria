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

// COPY (docs/sql-copy-design.md): PostgreSQL 19's copy.c ProcessCopyOptions and
// define.c's defGet*, copyto.c's CopyAttributeOutText and CopyAttributeOutCSV.

#include "copy.hpp"

#include <memoria/sql/binary_codec.hpp>

#include <charconv>
#include <cstring>
#include <format>
#include <strings.h>

namespace memoria::sql {

using ast::CopyDef;
using ast::CopyOpt;
using ast::Pos;

namespace {

using Arg = CopyOpt::Arg;

bool ieq(std::string_view a, const char* b)
{
    return a.size() == std::strlen(b) && ::strncasecmp(a.data(), b, a.size()) == 0;
}

Unexpected at(Unexpected e, Pos pos)
{
    return Unexpected(with_position(std::move(e.error()), uint32_t(pos)));
}

// defGetString
Expected<std::string> get_string(const CopyOpt& o)
{
    switch (o.arg) {
        case Arg::none: return sql_error("42601", std::format("{} requires a parameter", o.name));
        case Arg::star: return std::string("*");
        case Arg::list: {
            std::string r;
            for (const auto& x: o.list) {
                if (!r.empty()) r += '.';
                r += x;
            }
            return r;
        }
        default: return o.value;
    }
}

bool is_integer(const CopyOpt& o)
{
    if (o.arg != Arg::number) return false;
    int32_t v{};
    auto [p, ec] = std::from_chars(o.value.data(), o.value.data() + o.value.size(), v);
    return ec == std::errc{} && p == o.value.data() + o.value.size();
}

int32_t int_of(const CopyOpt& o)
{
    int32_t v{};
    std::from_chars(o.value.data(), o.value.data() + o.value.size(), v);
    return v;
}

// defGetBoolean
Expected<bool> get_bool(const CopyOpt& o)
{
    if (o.arg == Arg::none) return true;
    if (is_integer(o)) {
        if (int_of(o) == 0) return false;
        if (int_of(o) == 1) return true;
    }
    else {
        LOGOS_TRY(auto s, get_string(o));
        if (ieq(s, "true") || ieq(s, "on")) return true;
        if (ieq(s, "false") || ieq(s, "off")) return false;
    }
    return sql_error("42601", std::format("{} requires a Boolean value", o.name));
}

// defGetCopyHeaderOption
Expected<int> get_header(const CopyOpt& o, bool from)
{
    if (o.arg == Arg::none) return 1;
    int v = 0;
    if (is_integer(o)) {
        v = int_of(o);
    }
    else {
        LOGOS_TRY(auto s, get_string(o));
        if (ieq(s, "true") || ieq(s, "on")) return 1;
        if (ieq(s, "false") || ieq(s, "off")) return 0;
        if (ieq(s, "match")) {
            if (!from) return sql_error("0A000", std::format("cannot use \"{}\" with HEADER in COPY TO", s));
            return CopyHeaderMatch;
        }
        // pg_strtoint32_safe: leading and trailing blanks, a sign.
        std::string_view t = s;
        while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front()))) t.remove_prefix(1);
        while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.remove_suffix(1);
        if (!t.empty() && t.front() == '+') t.remove_prefix(1);
        auto [p, ec] = std::from_chars(t.data(), t.data() + t.size(), v);
        if (t.empty() || ec != std::errc{} || p != t.data() + t.size()) {
            return sql_error("42601", std::format("{} requires a Boolean value, an integer value greater than or equal to zero, "
                                                  "or the string \"match\"", o.name));
        }
    }
    if (v < 0) return sql_error("22023", std::format("a negative integer value cannot be specified for {}", o.name));
    if (!from && v > 1) return sql_error("0A000", "cannot use multi-line header in COPY TO");
    return v;
}

Expected<std::vector<std::string>> column_list(const CopyOpt& o, bool& all)
{
    if (o.arg == Arg::star) {
        all = true;
        return std::vector<std::string>{};
    }
    if (o.arg == Arg::list) return o.list;
    return at(sql_error("22023", std::format("argument to option \"{}\" must be a list of column names", o.name)), o.pos);
}

}

Expected<CopyOptions> copy_options(const CopyDef& c, bool from)
{
    CopyOptions r;
    bool format_given = false, freeze_given = false, header_given = false, on_error_given = false, verbosity_given = false,
         reject_given = false, array_given = false, encoding_given = false;
    std::optional<std::string> delim, null_print, quote, escape;
    bool fq = false, fnn = false, fn = false;
    for (const auto& o: c.opts) {
        auto conflict = [&] { return at(sql_error("42601", "conflicting or redundant options"), o.pos); };
        const auto& n = o.name;
        if (n == "format") {
            LOGOS_TRY(auto f, get_string(o));
            if (format_given) return conflict();
            format_given = true;
            if (f == "text") r.format = CopyFormat::text;
            else if (f == "csv") r.format = CopyFormat::csv;
            else if (f == "binary") r.format = CopyFormat::binary;
            else if (f == "json") r.format = CopyFormat::json;
            else return at(sql_error("22023", std::format("COPY format \"{}\" not recognized", f)), o.pos);
        }
        else if (n == "freeze") {
            if (freeze_given) return conflict();
            freeze_given = true;
            LOGOS_TRY(r.freeze, get_bool(o));
        }
        else if (n == "delimiter") {
            if (delim) return conflict();
            LOGOS_TRY(delim, get_string(o));
        }
        else if (n == "null") {
            if (null_print) return conflict();
            LOGOS_TRY(null_print, get_string(o));
        }
        else if (n == "default") {
            if (r.default_print) return conflict();
            LOGOS_TRY(r.default_print, get_string(o));
        }
        else if (n == "header") {
            if (header_given) return conflict();
            header_given = true;
            LOGOS_TRY(r.header, get_header(o, from));
        }
        else if (n == "quote") {
            if (quote) return conflict();
            LOGOS_TRY(quote, get_string(o));
        }
        else if (n == "escape") {
            if (escape) return conflict();
            LOGOS_TRY(escape, get_string(o));
        }
        else if (n == "force_quote") {
            if (fq) return conflict();
            fq = true;
            LOGOS_TRY(r.force_quote, column_list(o, r.force_quote_all));
        }
        else if (n == "force_not_null") {
            if (fnn) return conflict();
            fnn = true;
            LOGOS_TRY(r.force_notnull, column_list(o, r.force_notnull_all));
        }
        else if (n == "force_null") {
            if (fn) return conflict();
            fn = true;
            LOGOS_TRY(r.force_null, column_list(o, r.force_null_all));
        }
        else if (n == "encoding") {
            if (encoding_given) return conflict();
            encoding_given = true;
            LOGOS_TRY(auto e, get_string(o));
            // pg_char_to_encoding: the name without its non-alphanumerics, any case.
            std::string k;
            for (char ch: e) {
                if (std::isalnum(static_cast<unsigned char>(ch))) k += char(std::tolower(static_cast<unsigned char>(ch)));
            }
            if (k != "utf8" && k != "unicode") {
                if (k == "sqlascii" || k == "latin1" || k == "win1252" || k == "euckr" || k == "eucjp" || k == "sjis" ||
                    k == "gbk" || k == "big5" || k == "koi8r" || k == "win1251" || k == "iso88591" || k == "latin2" ||
                    k == "euccn" || k == "latin9" || k == "win866") {
                    return sql_error("0A000", std::format("COPY ENCODING \"{}\" is not supported: the engine is UTF-8 only", e));
                }
                return at(sql_error("22023", std::format("argument to option \"{}\" must be a valid encoding name", n)), o.pos);
            }
        }
        else if (n == "force_array") {
            if (array_given) return conflict();
            array_given = true;
            LOGOS_TRY(r.force_array, get_bool(o));
        }
        else if (n == "on_error") {
            if (on_error_given) return conflict();
            on_error_given = true;
            LOGOS_TRY(auto s, get_string(o));
            if (!from) return at(sql_error("22023", "COPY ON_ERROR cannot be used with COPY TO"), o.pos);
            if (ieq(s, "stop")) r.on_error = CopyOnError::stop;
            else if (ieq(s, "ignore")) r.on_error = CopyOnError::ignore;
            else if (ieq(s, "set_null")) r.on_error = CopyOnError::set_null;
            else return at(sql_error("22023", std::format("COPY ON_ERROR \"{}\" not recognized", s)), o.pos);
        }
        else if (n == "log_verbosity") {
            if (verbosity_given) return conflict();
            verbosity_given = true;
            LOGOS_TRY(auto s, get_string(o));
            if (ieq(s, "silent")) r.log_verbosity = CopyVerbosity::silent;
            else if (ieq(s, "default")) r.log_verbosity = CopyVerbosity::default_;
            else if (ieq(s, "verbose")) r.log_verbosity = CopyVerbosity::verbose;
            else return at(sql_error("22023", std::format("COPY LOG_VERBOSITY \"{}\" not recognized", s)), o.pos);
        }
        else if (n == "reject_limit") {
            if (reject_given) return conflict();
            reject_given = true;
            // defGetCopyRejectLimitOption: a string as int8in reads it.
            if (o.arg == Arg::none) return sql_error("42601", std::format("{} requires a numeric value", n));
            if (o.arg != Arg::number && o.arg != Arg::string) {
                return sql_error("42601", std::format("{} requires a numeric value", n));
            }
            int64_t v{};
            auto [p, ec] = std::from_chars(o.value.data(), o.value.data() + o.value.size(), v);
            if (ec != std::errc{} || p != o.value.data() + o.value.size()) {
                if (o.arg == Arg::string) {
                    return sql_error("22P02", std::format("invalid input syntax for type bigint: \"{}\"", o.value));
                }
                return sql_error("22003", std::format("value \"{}\" is out of range for type bigint", o.value));
            }
            if (v <= 0) return sql_error("22023", std::format("REJECT_LIMIT ({}) must be greater than zero", v));
            r.reject_limit = v;
        }
        else {
            return at(sql_error("42601", std::format("option \"{}\" not recognized", n)), o.pos);
        }
    }

    const bool binary = r.format == CopyFormat::binary, json = r.format == CopyFormat::json, csv = r.format == CopyFormat::csv;
    auto mode_err = [&](const char* opt) {
        return sql_error("42601", std::format("cannot specify {} in {} mode", opt, binary ? "BINARY" : "JSON"));
    };
    if (delim && (binary || json)) return mode_err("DELIMITER");
    if (null_print && (binary || json)) return mode_err("NULL");
    if (r.default_print && (binary || json)) return mode_err("DEFAULT");
    const std::string d = delim ? *delim : csv ? "," : "\t";
    r.null_print = null_print ? *null_print : csv ? "" : "\\N";
    if (csv) {
        if (!quote) quote = "\"";
        if (!escape) escape = *quote;
    }
    if (d.size() != 1) return sql_error("0A000", "COPY delimiter must be a single one-byte character");
    r.delim = d[0];
    if (r.delim == '\r' || r.delim == '\n') return sql_error("22023", "COPY delimiter cannot be newline or carriage return");
    if (r.null_print.find_first_of("\r\n") != std::string::npos) {
        return sql_error("22023", "COPY null representation cannot use newline or carriage return");
    }
    if (r.default_print && r.default_print->find_first_of("\r\n") != std::string::npos) {
        return sql_error("22023", "COPY default representation cannot use newline or carriage return");
    }
    if (!csv && std::strchr("\\.abcdefghijklmnopqrstuvwxyz0123456789", r.delim) != nullptr) {
        return sql_error("22023", std::format("COPY delimiter cannot be \"{}\"", d));
    }
    if (r.header != 0 && (binary || json)) {
        return sql_error("0A000", std::format("cannot specify {} in {} mode", "HEADER", binary ? "BINARY" : "JSON"));
    }
    if (!csv && quote) return sql_error("0A000", "COPY QUOTE requires CSV mode");
    if (csv && quote->size() != 1) return sql_error("0A000", "COPY quote must be a single one-byte character");
    if (csv) r.quote = (*quote)[0];
    if (csv && r.delim == r.quote) return sql_error("22023", "COPY delimiter and quote must be different");
    if (!csv && escape) return sql_error("0A000", "COPY ESCAPE requires CSV mode");
    if (csv && escape->size() != 1) return sql_error("0A000", "COPY escape must be a single one-byte character");
    if (csv) r.escape = (*escape)[0];
    if (!csv && fq) return sql_error("0A000", "COPY FORCE_QUOTE requires CSV mode");
    if (fq && from) return sql_error("0A000", "COPY FORCE_QUOTE cannot be used with COPY FROM");
    if (!csv && fnn) return sql_error("0A000", "COPY FORCE_NOT_NULL requires CSV mode");
    if (fnn && !from) return sql_error("22023", "COPY FORCE_NOT_NULL cannot be used with COPY TO");
    if (!csv && fn) return sql_error("0A000", "COPY FORCE_NULL requires CSV mode");
    if (fn && !from) return sql_error("22023", "COPY FORCE_NULL cannot be used with COPY TO");
    if (r.null_print.find(r.delim) != std::string::npos) {
        return sql_error("22023", "COPY delimiter character must not appear in the NULL specification");
    }
    if (csv && r.null_print.find(r.quote) != std::string::npos) {
        return sql_error("22023", "CSV quote character must not appear in the NULL specification");
    }
    if (r.freeze && !from) return sql_error("22023", "COPY FREEZE cannot be used with COPY TO");
    if (json && from) return sql_error("22023", "COPY FORMAT JSON is not supported for COPY FROM");
    if (!json && r.force_array) return sql_error("22023", "COPY FORCE_ARRAY can only be used with JSON mode");
    if (r.default_print) {
        if (!from) return sql_error("0A000", "COPY DEFAULT cannot be used with COPY TO");
        if (r.default_print->find(r.delim) != std::string::npos) {
            return sql_error("0A000", "COPY delimiter character must not appear in the DEFAULT specification");
        }
        if (csv && r.default_print->find(r.quote) != std::string::npos) {
            return sql_error("0A000", "CSV quote character must not appear in the DEFAULT specification");
        }
        if (*r.default_print == r.null_print) {
            return sql_error("0A000", "NULL specification and DEFAULT specification cannot be the same");
        }
    }
    if (binary && r.on_error != CopyOnError::stop) return sql_error("42601", "only ON_ERROR STOP is allowed in BINARY mode");
    if (r.reject_limit && r.on_error != CopyOnError::ignore) {
        return sql_error("22023", "COPY REJECT_LIMIT requires ON_ERROR to be set to IGNORE");
    }
    return r;
}

void copy_out_text(std::string& out, std::string_view s, char delim)
{
    size_t start = 0;
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (static_cast<unsigned char>(c) < 0x20) {
            switch (c) {
                case '\b': c = 'b'; break;
                case '\f': c = 'f'; break;
                case '\n': c = 'n'; break;
                case '\r': c = 'r'; break;
                case '\t': c = 't'; break;
                case '\v': c = 'v'; break;
                default:
                    if (c == delim) break;
                    continue;
            }
            out.append(s.substr(start, i - start));
            out += '\\';
            out += c;
            start = i + 1;
        }
        else if (c == '\\' || c == delim) {
            out.append(s.substr(start, i - start));
            out += '\\';
            start = i;
        }
    }
    out.append(s.substr(start));
}

void copy_out_csv(std::string& out, std::string_view s, const CopyOptions& o, bool force, bool single_column)
{
    bool quote = force || s == o.null_print;
    if (!quote) {
        if (single_column && s == "\\.") {
            quote = true;
        }
        else {
            for (char c: s) {
                if (c == o.delim || c == o.quote || c == '\n' || c == '\r') {
                    quote = true;
                    break;
                }
            }
        }
    }
    if (!quote) {
        out.append(s);
        return;
    }
    out += o.quote;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == o.quote || s[i] == o.escape) {
            out.append(s.substr(start, i - start));
            out += o.escape;
            start = i;
        }
    }
    out.append(s.substr(start));
    out += o.quote;
}

}

namespace memoria::sql {

namespace {

Unexpected bad_format(std::string message, std::string_view hint = {})
{
    return sql_error_detail_hint("22P04", std::move(message), "", hint);
}

int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}

}

std::string copy_printout(std::string_view s)
{
    if (s.size() <= 100) return std::string(s);
    size_t n = 100;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
    return std::string(s.substr(0, n)) + "...";
}

Expected<bool> CopyReader::ensure(size_t n)
{
    while (buf_.size() - at_ < n) {
        if (eof_) return false;
        if (at_ > 65536) {
            buf_.erase(0, at_);
            at_ = 0;
        }
        LOGOS_TRY(auto chunk, in_());
        if (!chunk) {
            eof_ = true;
            return false;
        }
        buf_.append(*chunk);
    }
    return true;
}

Expected<size_t> CopyReader::read_raw(size_t n, std::string& out)
{
    LOGOS_TRY(bool all, ensure(n));
    const size_t got = all ? n : buf_.size() - at_;
    out.append(buf_, at_, got);
    at_ += got;
    return got;
}

Expected<void> CopyReader::drain()
{
    while (!eof_) {
        LOGOS_TRY(auto chunk, in_());
        if (!chunk) eof_ = true;
    }
    buf_.clear();
    at_ = 0;
    return {};
}

Expected<bool> CopyReader::read_line()
{
    line.clear();
    line_valid = false;
    if (ended_) {
        line_valid = true;
        return true;
    }
    const bool csv = o_.format == CopyFormat::csv;
    const char quotec = o_.quote;
    const char escapec = csv && o_.escape != o_.quote ? o_.escape : '\0';
    bool in_quote = false, last_was_esc = false, result = false;
    std::string_view term;   // the line's newline, for an encoding error's bytes
    auto lf_error = [&](bool cr) {
        if (cr) {
            return bad_format(csv ? "unquoted carriage return found in data" : "literal carriage return found in data",
                              csv ? "Use quoted CSV field to represent carriage return." : "Use \"\\r\" to represent carriage return.");
        }
        return bad_format(csv ? "unquoted newline found in data" : "literal newline found in data",
                          csv ? "Use quoted CSV field to represent newline." : "Use \"\\n\" to represent newline.");
    };
    // The bytes the loop below looks at; a run of others is copied at once (C5).
    auto plain = [&](char c) {
        return c != '\n' && c != '\r' && (csv ? c != quotec && c != escapec : c != '\\');
    };
    while (true) {
        LOGOS_TRY(bool have, ensure(1));
        if (!have) {
            result = true;
            break;
        }
        if (plain(buf_[at_])) {
            size_t e = at_ + 1;
            while (e < buf_.size() && plain(buf_[e])) e++;
            line.append(buf_, at_, e - at_);
            at_ = e;
            last_was_esc = false;
            continue;
        }
        char c = buf_[at_++];
        if (csv) {
            if (in_quote && c == escapec) last_was_esc = !last_was_esc;
            if (c == quotec && !last_was_esc) in_quote = !in_quote;
            if (c != escapec) last_was_esc = false;
            if (in_quote && c == (eol_ == Eol::nl ? '\n' : '\r')) lineno++;
        }
        if (c == '\r' && (!csv || !in_quote)) {
            if (eol_ == Eol::unknown || eol_ == Eol::crnl) {
                LOGOS_TRY(bool more, ensure(1));
                if (more && buf_[at_] == '\n') {
                    at_++;
                    eol_ = Eol::crnl;
                    term = "\r\n";
                }
                else {
                    if (eol_ == Eol::crnl) return lf_error(true);
                    eol_ = Eol::cr;
                }
            }
            else if (eol_ == Eol::nl) {
                return lf_error(true);
            }
            if (term.empty()) term = "\r";
            break;
        }
        if (c == '\n' && (!csv || !in_quote)) {
            if (eol_ == Eol::cr || eol_ == Eol::crnl) return lf_error(false);
            eol_ = Eol::nl;
            term = "\n";
            break;
        }
        if (c == '\\' && !csv) {
            LOGOS_TRY(bool more, ensure(1));
            if (!more) {
                line += c;
                break;
            }
            const char c2 = buf_[at_];
            if (c2 == '.') {
                at_++;
                // The end-of-copy marker: alone on its line, its newline as the data's.
                LOGOS_TRY(bool m2, ensure(1));
                {
                    // At the data's end the next character is '\0', as
                    // CopyReadLineText's (Q-R21: "\." without its newline ended
                    // the data).
                    char c3 = m2 ? buf_[at_++] : '\0';
                    if (eol_ == Eol::crnl) {
                        if (c3 == '\n') return bad_format("end-of-copy marker does not match previous newline style");
                        if (c3 != '\r') return bad_format("end-of-copy marker is not alone on its line");
                        LOGOS_TRY(bool m3, ensure(1));
                        c3 = m3 ? buf_[at_++] : '\0';
                    }
                    if (c3 != '\r' && c3 != '\n') return bad_format("end-of-copy marker is not alone on its line");
                    if ((eol_ == Eol::nl && c3 != '\n') || (eol_ == Eol::crnl && c3 != '\n') || (eol_ == Eol::cr && c3 != '\r')) {
                        return bad_format("end-of-copy marker does not match previous newline style");
                    }
                }
                if (!line.empty()) return bad_format("end-of-copy marker is not alone on its line");
                ended_ = true;
                result = true;
                break;
            }
            line += c;
            line += c2;
            at_++;
            continue;
        }
        line += c;
    }
    LOGOS_TRY_VOID(verify_utf8(line, term));
    line_valid = true;
    return result;
}

std::optional<std::string_view> CopyReader::field(size_t i) const
{
    if (fields_[i].null) return std::nullopt;
    return std::string_view(attrs_).substr(fields_[i].at, fields_[i].size);
}

Expected<size_t> CopyReader::split(size_t columns)
{
    fields_.clear();
    attrs_.clear();
    if (columns == 0) {
        if (!line.empty()) return bad_format("extra data after last expected column");
        return size_t(0);
    }
    const std::string_view l = line;
    const char delim = o_.delim;
    const bool csv = o_.format == CopyFormat::csv;
    size_t cur = 0;
    while (true) {
        const size_t start = cur, out0 = attrs_.size();
        size_t end = cur;
        bool found_delim = false, saw_quote = false, saw_non_ascii = false;
        if (!csv) {
            while (true) {
                end = cur;
                if (cur >= l.size()) break;
                if (l[cur] != delim && l[cur] != '\\') {
                    size_t e = cur + 1;
                    while (e < l.size() && l[e] != delim && l[e] != '\\') e++;
                    attrs_.append(l.data() + cur, e - cur);
                    cur = e;
                    continue;
                }
                char c = l[cur++];
                if (c == delim) {
                    found_delim = true;
                    break;
                }
                if (c == '\\') {
                    if (cur >= l.size()) break;
                    c = l[cur++];
                    switch (c) {
                        case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': {
                            int v = c - '0';
                            if (cur < l.size() && l[cur] >= '0' && l[cur] <= '7') {
                                v = (v << 3) + (l[cur++] - '0');
                                if (cur < l.size() && l[cur] >= '0' && l[cur] <= '7') v = (v << 3) + (l[cur++] - '0');
                            }
                            c = char(v & 0377);
                            if (c == '\0' || (static_cast<unsigned char>(c) & 0x80)) saw_non_ascii = true;
                            break;
                        }
                        case 'x':
                            if (cur < l.size() && std::isxdigit(static_cast<unsigned char>(l[cur]))) {
                                int v = hex_value(l[cur++]);
                                if (cur < l.size() && std::isxdigit(static_cast<unsigned char>(l[cur]))) v = (v << 4) + hex_value(l[cur++]);
                                c = char(v & 0xff);
                                if (c == '\0' || (static_cast<unsigned char>(c) & 0x80)) saw_non_ascii = true;
                            }
                            break;
                        case 'b': c = '\b'; break;
                        case 'f': c = '\f'; break;
                        case 'n': c = '\n'; break;
                        case 'r': c = '\r'; break;
                        case 't': c = '\t'; break;
                        case 'v': c = '\v'; break;
                        default: break;
                    }
                }
                attrs_ += c;
            }
        }
        else {
            const char quotec = o_.quote, escapec = o_.escape;
            while (true) {
                bool done = false;
                while (true) {
                    end = cur;
                    if (cur >= l.size()) {
                        done = true;
                        break;
                    }
                    if (l[cur] != delim && l[cur] != quotec) {
                        size_t e = cur + 1;
                        while (e < l.size() && l[e] != delim && l[e] != quotec) e++;
                        attrs_.append(l.data() + cur, e - cur);
                        cur = e;
                        continue;
                    }
                    const char c = l[cur++];
                    if (c == delim) {
                        found_delim = true;
                        done = true;
                        break;
                    }
                    if (c == quotec) {
                        saw_quote = true;
                        break;
                    }
                    attrs_ += c;
                }
                if (done) break;
                while (true) {
                    end = cur;
                    if (cur >= l.size()) return bad_format("unterminated CSV quoted field");
                    const char c = l[cur++];
                    if (c == escapec && cur < l.size() && (l[cur] == escapec || l[cur] == quotec)) {
                        attrs_ += l[cur++];
                        continue;
                    }
                    if (c == quotec) break;
                    attrs_ += c;
                }
            }
        }
        const std::string_view raw = l.substr(start, end - start);
        bool is_null = (!csv || !saw_quote) && raw == o_.null_print;
        bool is_def = false;
        if (!is_null && fields_.size() < columns && o_.default_print && raw == *o_.default_print) is_def = true;
        if (!is_null && !is_def && saw_non_ascii) {
            LOGOS_TRY_VOID(verify_utf8(std::string_view(attrs_).substr(out0)));
        }
        fields_.push_back({out0, attrs_.size() - out0, is_null, is_def});
        if (!found_delim) break;
    }
    return fields_.size();
}

}
