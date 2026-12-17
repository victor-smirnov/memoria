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

#include "printer.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <vector>

namespace memoria::msql {

namespace {

// The codepoint at s[i] (UTF-8), its length in `len`; a bad byte is one.
uint32_t decode_utf8(std::string_view s, size_t i, size_t& len) noexcept
{
    const auto c = uint8_t(s[i]);
    auto cont = [&](size_t k) { return i + k < s.size() && (uint8_t(s[i + k]) & 0xC0) == 0x80; };
    if (c < 0x80) { len = 1; return c; }
    if ((c & 0xE0) == 0xC0 && cont(1)) { len = 2; return (c & 0x1F) << 6 | (uint8_t(s[i + 1]) & 0x3F); }
    if ((c & 0xF0) == 0xE0 && cont(1) && cont(2)) {
        len = 3;
        return (c & 0x0F) << 12 | (uint8_t(s[i + 1]) & 0x3F) << 6 | (uint8_t(s[i + 2]) & 0x3F);
    }
    if ((c & 0xF8) == 0xF0 && cont(1) && cont(2) && cont(3)) {
        len = 4;
        return (c & 0x07) << 18 | (uint8_t(s[i + 1]) & 0x3F) << 12 | (uint8_t(s[i + 2]) & 0x3F) << 6 | (uint8_t(s[i + 3]) & 0x3F);
    }
    len = 1;
    return c;
}

bool wide(uint32_t cp) noexcept
{
    return (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) || (cp >= 0xAC00 && cp <= 0xD7A3)
           || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE30 && cp <= 0xFE4F) || (cp >= 0xFF00 && cp <= 0xFF60)
           || (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1FAFF) || (cp >= 0x20000 && cp <= 0x3FFFD);
}

// A cell's lines (psql breaks a value at its newlines).
std::vector<std::string_view> lines_of(std::string_view s)
{
    std::vector<std::string_view> r;
    size_t from = 0;
    while (true) {
        const auto nl = s.find('\n', from);
        if (nl == std::string_view::npos) {
            r.push_back(s.substr(from));
            return r;
        }
        r.push_back(s.substr(from, nl - from));
        from = nl + 1;
    }
}

void pad(std::ostream& out, size_t n)
{
    for (size_t i = 0; i < n; i++) out << ' ';
}

std::string_view cell(const std::optional<std::string>& v, const PrintOptions& o)
{
    return v ? std::string_view(*v) : std::string_view(o.null_text);
}

void footer(const ResultSet& rs, const PrintOptions& o, std::ostream& out)
{
    if (o.tuples_only || !o.footer) return;
    const size_t n = rs.rows.size();
    out << "(" << n << (n == 1 ? " row)" : " rows)") << "\n";
}

void aligned(const ResultSet& rs, const PrintOptions& o, std::ostream& out)
{
    const size_t nc = rs.names.size();
    if (nc == 0) {
        // No columns (G2: `SELECT FROM t`): psql's "--", no lines of the rows.
        if (!o.tuples_only) out << "--\n";
        footer(rs, o, out);
        out << "\n";
        return;
    }
    std::vector<size_t> w(nc, 0);
    std::vector<bool> right(nc);
    for (size_t c = 0; c < nc; c++) {
        right[c] = is_numeric_oid(rs.types[c]);
        // The header's width counts in tuples only too (psql's print_aligned_text).
        for (auto l: lines_of(rs.names[c])) w[c] = std::max(w[c], display_width(l));
    }
    for (const auto& row: rs.rows) {
        for (size_t c = 0; c < nc; c++) {
            for (auto l: lines_of(cell(row[c], o))) w[c] = std::max(w[c], display_width(l));
        }
    }
    if (!o.title.empty() && !o.tuples_only) {
        size_t total = 0;
        for (size_t c = 0; c < nc; c++) total += w[c] + (c ? 3 : 2);
        const size_t tw = display_width(o.title);
        if (tw < total) pad(out, (total - tw) / 2);
        out << o.title << "\n";
    }
    if (!o.tuples_only) {
        // The header: each name centered, every column padded (the last too).
        for (size_t c = 0; c < nc; c++) {
            const size_t nw = display_width(rs.names[c]);
            out << (c ? "|" : "") << " ";
            pad(out, (w[c] - nw) / 2);
            out << rs.names[c];
            pad(out, w[c] - nw - (w[c] - nw) / 2);
            out << " ";
        }
        out << "\n";
        for (size_t c = 0; c < nc; c++) {
            out << (c ? "+" : "") << std::string(w[c] + 2, '-');
        }
        out << "\n";
    }
    for (const auto& row: rs.rows) {
        std::vector<std::vector<std::string_view>> ls(nc);
        size_t height = 1;
        for (size_t c = 0; c < nc; c++) {
            ls[c] = lines_of(cell(row[c], o));
            height = std::max(height, ls[c].size());
        }
        for (size_t h = 0; h < height; h++) {
            for (size_t c = 0; c < nc; c++) {
                const bool last = c + 1 == nc;
                const bool done = h >= ls[c].size();   // the cell's lines ended above
                const std::string_view v = done ? std::string_view() : ls[c][h];
                const bool more = h + 1 < ls[c].size();   // the value goes on: '+' after it
                const size_t vw = display_width(v);
                out << (c ? "|" : "") << " ";
                if (right[c]) {
                    if (!(done && last)) pad(out, w[c] - vw);
                    out << v;
                }
                else {
                    out << v;
                    if (!last || more) pad(out, w[c] - vw);
                }
                if (more) out << "+";
                else if (!last) out << " ";
            }
            out << "\n";
        }
    }
    footer(rs, o, out);
    out << "\n";
}

void expanded(const ResultSet& rs, const PrintOptions& o, std::ostream& out)
{
    const size_t nc = rs.names.size();
    if (rs.rows.empty()) {
        if (!o.tuples_only) out << "(0 rows)\n\n";
        return;
    }
    size_t nw = 0, vw = 0;
    for (const auto& n: rs.names) nw = std::max(nw, display_width(n));
    for (const auto& row: rs.rows) {
        for (size_t c = 0; c < nc; c++) {
            for (auto l: lines_of(cell(row[c], o))) vw = std::max(vw, display_width(l));
        }
    }
    for (size_t r = 0; r < rs.rows.size(); r++) {
        if (!o.tuples_only) {
            std::string head = "-[ RECORD " + std::to_string(r + 1) + " ]";
            const size_t total = nw + 3 + vw;
            if (head.size() < total) head += std::string(total - head.size(), '-');
            out << head << "\n";
        }
        else if (r) {
            out << "\n";
        }
        for (size_t c = 0; c < nc; c++) {
            const auto ls = lines_of(cell(rs.rows[r][c], o));
            for (size_t h = 0; h < ls.size(); h++) {
                if (h == 0) {
                    out << rs.names[c];
                    pad(out, nw - display_width(rs.names[c]));
                }
                else {
                    pad(out, nw);
                }
                out << " | " << ls[h];
                if (h + 1 < ls.size()) {
                    pad(out, vw - display_width(ls[h]));
                    out << "+";
                }
                out << "\n";
            }
        }
    }
    out << "\n";
}

void unaligned(const ResultSet& rs, const PrintOptions& o, std::ostream& out)
{
    const size_t nc = rs.names.size();
    if (o.expanded) {
        for (size_t r = 0; r < rs.rows.size(); r++) {
            if (r) out << "\n";
            for (size_t c = 0; c < nc; c++) out << rs.names[c] << o.field_sep << cell(rs.rows[r][c], o) << "\n";
        }
        return;
    }
    if (!o.tuples_only) {
        for (size_t c = 0; c < nc; c++) out << (c ? o.field_sep : "") << rs.names[c];
        out << "\n";
    }
    for (const auto& row: rs.rows) {
        for (size_t c = 0; c < nc; c++) out << (c ? o.field_sep : "") << cell(row[c], o);
        out << "\n";
    }
    footer(rs, o, out);
}

void csv_field(std::string_view v, std::ostream& out)
{
    const bool quote = v.find_first_of(",\"\n\r") != std::string_view::npos;
    if (!quote) {
        out << v;
        return;
    }
    out << '"';
    for (char c: v) {
        if (c == '"') out << '"';
        out << c;
    }
    out << '"';
}

void csv(const ResultSet& rs, const PrintOptions& o, std::ostream& out)
{
    const size_t nc = rs.names.size();
    if (!o.tuples_only) {
        for (size_t c = 0; c < nc; c++) {
            if (c) out << ",";
            csv_field(rs.names[c], out);
        }
        out << "\n";
    }
    for (const auto& row: rs.rows) {
        for (size_t c = 0; c < nc; c++) {
            if (c) out << ",";
            csv_field(cell(row[c], o), out);
        }
        out << "\n";
    }
}

void json_string(std::string_view v, std::ostream& out)
{
    out << '"';
    for (char ch: v) {
        const auto c = uint8_t(ch);
        switch (ch) {
            case '"': out << "\\\""; break;
            case '\\': out << "\\\\"; break;
            case '\n': out << "\\n"; break;
            case '\r': out << "\\r"; break;
            case '\t': out << "\\t"; break;
            default:
                if (c < 0x20) {
                    const char* hex = "0123456789abcdef";
                    out << "\\u00" << hex[c >> 4] << hex[c & 15];
                }
                else {
                    out << ch;
                }
        }
    }
    out << '"';
}

// One JSON array of objects, numbers and booleans as JSON's.
void json(const ResultSet& rs, const PrintOptions&, std::ostream& out)
{
    out << "[";
    for (size_t r = 0; r < rs.rows.size(); r++) {
        out << (r ? ",\n " : "\n ") << "{";
        for (size_t c = 0; c < rs.names.size(); c++) {
            if (c) out << ",";
            json_string(rs.names[c], out);
            out << ":";
            const auto& v = rs.rows[r][c];
            if (!v) out << "null";
            else if (rs.types[c] == 16) out << (*v == "t" ? "true" : "false");
            else if (is_numeric_oid(rs.types[c]) && *v != "NaN" && *v != "Infinity" && *v != "-Infinity") out << *v;
            else json_string(*v, out);
        }
        out << "}";
    }
    out << (rs.rows.empty() ? "]\n" : "\n]\n");
}

}

size_t display_width(std::string_view s) noexcept
{
    size_t w = 0;
    for (size_t i = 0; i < s.size();) {
        size_t len = 1;
        const uint32_t cp = decode_utf8(s, i, len);
        i += len;
        if (cp < 0x20 || cp == 0x7F) continue;
        if (cp >= 0x300 && cp <= 0x36F) continue;   // combining marks
        w += wide(cp) ? 2 : 1;
    }
    return w;
}

bool is_numeric_oid(uint32_t oid) noexcept
{
    switch (oid) {
        case 20: case 21: case 23: case 26: case 700: case 701: case 790: case 1700: return true;
        default: return false;
    }
}

namespace {

bool has_controls(std::string_view s) noexcept
{
    for (char c: s) {
        if ((static_cast<unsigned char>(c) < 0x20 && c != '\n') || c == 0x7F) return true;
    }
    return false;
}

// A value as psql's aligned formats show it (pg_wcsformat): a tab as spaces to
// the line's next multiple of 8 columns, \r as "\r", another control as \xNN.
std::string visible(std::string_view s)
{
    std::string r;
    size_t col = 0;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '\n') {
            r += '\n';
            col = 0;
            i++;
        }
        else if (c == '\t') {
            do {
                r += ' ';
                col++;
            } while (col % 8);
            i++;
        }
        else if (c == '\r') {
            r += "\\r";
            col += 2;
            i++;
        }
        else if (c < 0x20 || c == 0x7F) {
            r += std::format("\\x{:02X}", c);
            col += 4;
            i++;
        }
        else {
            size_t len = 1;
            const uint32_t cp = decode_utf8(s, i, len);
            r.append(s.substr(i, len));
            i += len;
            if (!(cp >= 0x300 && cp <= 0x36F)) col += wide(cp) ? 2 : 1;
        }
    }
    return r;
}

}

void print_result(const ResultSet& rs, const PrintOptions& o, std::ostream& out)
{
    switch (o.format) {
        case Format::aligned: {
            bool controls = false;
            for (const auto& n: rs.names) controls = controls || has_controls(n);
            for (const auto& row: rs.rows) {
                for (const auto& v: row) controls = controls || (v && has_controls(*v));
            }
            if (controls) {
                ResultSet shown = rs;
                for (auto& n: shown.names) n = visible(n);
                for (auto& row: shown.rows) {
                    for (auto& v: row) {
                        if (v) v = visible(*v);
                    }
                }
                if (o.expanded) expanded(shown, o, out);
                else aligned(shown, o, out);
                return;
            }
            if (o.expanded) expanded(rs, o, out);
            else aligned(rs, o, out);
            return;
        }
        case Format::unaligned: unaligned(rs, o, out); return;
        case Format::csv: csv(rs, o, out); return;
        case Format::json: json(rs, o, out); return;
    }
}

}
