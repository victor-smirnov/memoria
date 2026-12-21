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

#include <memoria/sql/record.hpp>
#include <memoria/sql/array.hpp>
#include <memoria/sql/database.hpp>

#include <cctype>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <unordered_map>

namespace memoria::sql {

std::string make_record(std::span<const Value> fields)
{
    std::string out;
    const auto n = uint32_t(fields.size());
    out.append(reinterpret_cast<const char*>(&n), 4);
    for (const Value& v: fields) {
        out.push_back(char(uint8_t(v.type)));
        detail::put_value(out, v.type, v);
    }
    return out;
}

std::vector<Value> record_fields(std::string_view bytes)
{
    std::vector<Value> r;
    if (bytes.size() < 4) return r;
    uint32_t n;
    std::memcpy(&n, bytes.data(), 4);
    size_t pos = 4;
    for (uint32_t i = 0; i < n && pos < bytes.size(); i++) {
        const auto t = TypeId(uint8_t(bytes[pos]));
        size_t next;
        r.push_back(detail::get_value(bytes, pos + 1, t, next));
        pos = next;
    }
    return r;
}

std::string format_record(std::string_view bytes)
{
    std::string r = "(";
    bool first = true;
    for (const Value& v: record_fields(bytes)) {
        if (!first) r += ',';
        first = false;
        if (v.null) continue;
        const std::string t = format(v).value_or("");
        bool quote = t.empty();
        for (char c: t) quote |= c == '(' || c == ')' || c == ',' || c == '"' || c == '\\' || std::isspace(uint8_t(c));
        if (!quote) {
            r += t;
            continue;
        }
        r += '"';
        for (char c: t) {
            if (c == '"' || c == '\\') r += c;
            r += c;
        }
        r += '"';
    }
    return r + ")";
}

namespace {

// Never moves its elements: a span of one stays valid as others are added.
std::mutex& shapes_mutex()
{
    static std::mutex m;
    return m;
}

std::deque<std::vector<RecordField>>& detail_shapes()
{
    static std::deque<std::vector<RecordField>> shapes;
    return shapes;
}

}

int compare_records(std::string_view a, std::string_view b) noexcept
{
    const auto x = record_fields(a), y = record_fields(b);
    for (size_t i = 0; i < x.size() && i < y.size(); i++) {
        if (x[i].null || y[i].null) {
            if (x[i].null && y[i].null) continue;
            return x[i].null ? 1 : -1;
        }
        if (x[i].type != y[i].type) return x[i].type < y[i].type ? -1 : 1;
        if (int c = compare(x[i], y[i])) return c;
    }
    return x.size() < y.size() ? -1 : x.size() > y.size();
}

uint64_t hash_record(std::string_view a) noexcept
{
    uint64_t h = 0x2545F4914F6CDD1Dull;
    for (const Value& v: record_fields(a)) {
        h = (h ^ (v.null ? 0x51ED27ull : hash(v))) * 0x100000001B3ull;
        h ^= h >> 31;
    }
    return h;
}

namespace {

std::unordered_map<int32_t, RecordName>& shape_names()
{
    static std::unordered_map<int32_t, RecordName> m;
    return m;
}

int32_t intern_shape(std::span<const RecordField> fields, const RecordName* name)
{
    static std::unordered_map<std::string, int32_t> ids;
    std::string key;
    for (const auto& f: fields) {
        key += std::format("{}:{}:{}:{};", f.name.size(), f.name, int(f.type.id), int(f.type.elem));
        key += std::to_string(f.type.mod) + ";";
    }
    if (name) key += std::format("#{}:{}:{}", name->oid, name->array_oid, name->name);
    std::lock_guard lock(shapes_mutex());
    auto& all = detail_shapes();
    auto [it, made] = ids.try_emplace(std::move(key), int32_t(all.size()));
    if (made) {
        all.emplace_back(fields.begin(), fields.end());
        if (name) shape_names().emplace(it->second, *name);
    }
    return it->second;
}

}

int32_t record_shape(std::span<const RecordField> fields)
{
    return intern_shape(fields, nullptr);
}

int32_t record_shape(std::span<const RecordField> fields, const RecordName& name)
{
    return intern_shape(fields, &name);
}

const RecordName* record_shape_name(int32_t id)
{
    if (id < 0) return nullptr;
    std::lock_guard lock(shapes_mutex());
    auto& m = shape_names();
    auto it = m.find(id);
    return it == m.end() ? nullptr : &it->second;   // an unordered_map's elements do not move
}

Expected<std::vector<std::optional<std::string>>> parse_record_text(std::string_view text)
{
    auto bad = [&](std::string_view detail) -> Expected<std::vector<std::optional<std::string>>> {
        return sql_error_detail("22P02", std::format("malformed record literal: \"{}\"", text), detail);
    };
    size_t i = 0;
    auto ws = [&] {
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) i++;
    };
    ws();
    if (i >= text.size() || text[i] != '(') return bad("Missing left parenthesis.");
    i++;
    std::vector<std::optional<std::string>> r;
    for (;;) {
        // One field: up to an unquoted ',' or ')'.
        std::string f;
        bool quoted = false;
        while (i < text.size() && text[i] != ',' && text[i] != ')') {
            const char c = text[i];
            if (c == '\\') {
                if (++i >= text.size()) return bad("Unexpected end of input.");
                f.push_back(text[i++]);
            }
            else if (c == '"') {
                quoted = true;
                i++;
                for (;;) {
                    if (i >= text.size()) return bad("Unexpected end of input.");
                    if (text[i] == '\\') {
                        if (++i >= text.size()) return bad("Unexpected end of input.");
                        f.push_back(text[i++]);
                    }
                    else if (text[i] == '"') {
                        if (i + 1 < text.size() && text[i + 1] == '"') {
                            f.push_back('"');
                            i += 2;
                        }
                        else {
                            i++;
                            break;
                        }
                    }
                    else {
                        f.push_back(text[i++]);
                    }
                }
            }
            else {
                f.push_back(c);
                i++;
            }
        }
        if (i >= text.size()) return bad("Unexpected end of input.");
        r.push_back(f.empty() && !quoted ? std::nullopt : std::optional<std::string>(std::move(f)));
        if (text[i++] == ')') break;
    }
    ws();
    if (i != text.size()) return bad("Junk after right parenthesis.");
    return r;
}

std::span<const RecordField> record_shape_fields(int32_t id)
{
    if (id < 0) return {};
    // The deque's index may move as a shape is added; its elements do not.
    std::lock_guard lock(shapes_mutex());
    return detail_shapes()[size_t(id)];
}

}
