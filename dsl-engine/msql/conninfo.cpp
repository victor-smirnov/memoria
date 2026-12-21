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

#include "remote.hpp"
#include "printer.hpp"

#include <cctype>
#include <format>
#include <vector>

namespace memoria::msql {

namespace {

std::string percent_decode(std::string_view s)
{
    std::string r;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            r += char(std::stoi(std::string(s.substr(i + 1, 2)), nullptr, 16));
            i += 2;
        }
        else {
            r += s[i];
        }
    }
    return r;
}

}

bool is_remote_target(const std::string& t)
{
    return t.starts_with("postgres://") || t.starts_with("postgresql://") || t.find('=') != std::string::npos;
}

std::optional<std::map<std::string, std::string>> parse_conninfo(const std::string& t, std::string& error)
{
    std::map<std::string, std::string> kv;
    if (t.starts_with("postgres://") || t.starts_with("postgresql://")) {
        std::string_view s(t);
        s.remove_prefix(s.find("://") + 3);
        std::string_view query;
        if (auto q = s.find('?'); q != std::string_view::npos) {
            query = s.substr(q + 1);
            s = s.substr(0, q);
        }
        std::string_view path;
        if (auto sl = s.find('/'); sl != std::string_view::npos) {
            path = s.substr(sl + 1);
            s = s.substr(0, sl);
        }
        if (auto at = s.rfind('@'); at != std::string_view::npos) {
            auto ui = s.substr(0, at);
            s = s.substr(at + 1);
            if (auto c = ui.find(':'); c != std::string_view::npos) {
                kv["user"] = percent_decode(ui.substr(0, c));
                kv["password"] = percent_decode(ui.substr(c + 1));
            }
            else {
                kv["user"] = percent_decode(ui);
            }
        }
        if (s.starts_with("[")) {
            const auto close = s.find(']');
            if (close == std::string_view::npos) {
                error = "invalid IPv6 host address in URI: " + t;
                return std::nullopt;
            }
            kv["host"] = std::string(s.substr(1, close - 1));
            s = s.substr(close + 1);
            if (s.starts_with(":")) kv["port"] = std::string(s.substr(1));
        }
        else if (auto c = s.rfind(':'); c != std::string_view::npos) {
            kv["host"] = percent_decode(s.substr(0, c));
            kv["port"] = std::string(s.substr(c + 1));
        }
        else if (!s.empty()) {
            kv["host"] = percent_decode(s);
        }
        if (!path.empty()) kv["dbname"] = percent_decode(path);
        while (!query.empty()) {
            const auto amp = query.find('&');
            auto pair = query.substr(0, amp);
            query = amp == std::string_view::npos ? std::string_view() : query.substr(amp + 1);
            const auto eq = pair.find('=');
            if (eq == std::string_view::npos) {
                error = std::format("missing \"=\" after \"{}\" in connection info string", pair);
                return std::nullopt;
            }
            kv[percent_decode(pair.substr(0, eq))] = percent_decode(pair.substr(eq + 1));
        }
        return kv;
    }
    // key=value pairs; a value quoted with '...' (backslash escapes).
    size_t i = 0;
    while (i < t.size()) {
        while (i < t.size() && std::isspace(uint8_t(t[i]))) i++;
        if (i >= t.size()) break;
        const auto eq = t.find('=', i);
        if (eq == std::string::npos) {
            error = std::format("missing \"=\" after \"{}\" in connection info string", t.substr(i));
            return std::nullopt;
        }
        std::string key = t.substr(i, eq - i);
        while (!key.empty() && std::isspace(uint8_t(key.back()))) key.pop_back();
        i = eq + 1;
        while (i < t.size() && std::isspace(uint8_t(t[i]))) i++;
        std::string v;
        if (i < t.size() && t[i] == '\'') {
            i++;
            while (i < t.size() && t[i] != '\'') {
                if (t[i] == '\\' && i + 1 < t.size()) i++;
                v += t[i++];
            }
            if (i >= t.size()) {
                error = "unterminated quoted string in connection info string";
                return std::nullopt;
            }
            i++;
        }
        else {
            while (i < t.size() && !std::isspace(uint8_t(t[i]))) {
                if (t[i] == '\\' && i + 1 < t.size()) i++;
                v += t[i++];
            }
        }
        if (key == "dbname" && is_remote_target(v) && v != t) {
            // dbname may hold a whole connection string (psql's -d).
            std::string e;
            auto inner = parse_conninfo(v, e);
            if (!inner) {
                error = e;
                return std::nullopt;
            }
            for (auto& [k, x]: *inner) kv[k] = x;
            continue;
        }
        kv[key] = v;
    }
    return kv;
}

std::string error_position_text(const std::string& query, int position)
{
    // libpq's reportErrorPosition: the line of the position, cut to 60
    // columns around it, and a caret under it.
    constexpr int DisplaySize = 60;
    constexpr int MinRightCut = 10;
    if (position <= 0) return {};
    std::vector<size_t> qidx;   // a character's byte offset
    std::vector<int> scridx;    // its screen column
    std::string w = query;
    for (auto& c: w) {
        if (c == '\t') c = ' ';
    }
    int col = 0;
    for (size_t at = 0; at < w.size();) {
        const auto b = uint8_t(w[at]);
        const size_t len = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 1;
        qidx.push_back(at);
        scridx.push_back(col);
        int cw = int(display_width(std::string_view(w).substr(at, len)));
        col += cw <= 0 ? 1 : cw;
        at += len;
    }
    const int clen = int(qidx.size());
    qidx.push_back(w.size());
    scridx.push_back(col);
    int loc = position - 1;
    if (loc > clen) return {};
    int ibeg = 0, iend = -1, loc_line = 1;
    for (int i = 0; i < clen; i++) {
        const char c = w[qidx[size_t(i)]];
        if (c == '\n' || c == '\r') {
            if (i < loc) {
                if (c == '\r' && i < clen - 1 && w[qidx[size_t(i + 1)]] == '\n') {
                    // \r\n: one line break; loc not inside it
                    if (i + 1 >= loc) {
                        iend = i;
                        break;
                    }
                    i++;
                }
                loc_line++;
                ibeg = i + 1;
            }
            else {
                iend = i;
                break;
            }
        }
    }
    if (iend < 0) iend = clen;
    bool beg_trunc = false, end_trunc = false;
    auto sc = [&](int i) { return scridx[size_t(i)]; };
    if (sc(iend) - sc(ibeg) > DisplaySize) {
        if (sc(ibeg) + DisplaySize >= sc(loc) + MinRightCut) {
            while (sc(iend) - sc(ibeg) > DisplaySize) iend--;
            end_trunc = true;
        }
        else {
            while (sc(loc) + MinRightCut < sc(iend)) {
                iend--;
                end_trunc = true;
            }
            while (sc(iend) - sc(ibeg) > DisplaySize) {
                ibeg++;
                beg_trunc = true;
            }
        }
    }
    std::string prefix = std::format("LINE {}: ", loc_line);
    if (beg_trunc) prefix += "...";
    const int offset = int(display_width(prefix)) + sc(loc) - sc(ibeg);
    std::string r = prefix + w.substr(qidx[size_t(ibeg)], qidx[size_t(iend)] - qidx[size_t(ibeg)]);
    if (end_trunc) r += "...";
    r += "\n";
    r += std::string(size_t(offset), ' ') + "^\n";
    return r;
}

}
