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

#include <memoria/datascope/json.hpp>

#include <logos/writ/text_parser.hpp>

#include <charconv>
#include <cmath>
#include <cstdio>

namespace memoria::datascope {

namespace {

// The length of the valid UTF-8 sequence at s[i], or 0 when it is not valid.
std::size_t utf8_sequence(std::string_view s, std::size_t i) {
    auto b = [&](std::size_t k) { return static_cast<unsigned char>(s[k]); };
    auto cont = [&](std::size_t k) { return k < s.size() && (b(k) & 0xC0) == 0x80; };
    unsigned c = b(i);
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) return cont(i + 1) ? 2 : 0;
    if (c >= 0xE0 && c <= 0xEF) {
        if (!cont(i + 1) || !cont(i + 2)) return 0;
        unsigned c1 = b(i + 1);
        if (c == 0xE0 && c1 < 0xA0) return 0;   // overlong
        if (c == 0xED && c1 >= 0xA0) return 0;  // surrogate
        return 3;
    }
    if (c >= 0xF0 && c <= 0xF4) {
        if (!cont(i + 1) || !cont(i + 2) || !cont(i + 3)) return 0;
        unsigned c1 = b(i + 1);
        if (c == 0xF0 && c1 < 0x90) return 0;   // overlong
        if (c == 0xF4 && c1 >= 0x90) return 0;  // above U+10FFFF
        return 4;
    }
    return 0;
}

void append_quoted(std::string& out, std::string_view s) {
    out += '"';
    for (std::size_t i = 0; i < s.size();) {
        auto c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"': out += "\\\""; i++; continue;
            case '\\': out += "\\\\"; i++; continue;
            case '\n': out += "\\n"; i++; continue;
            case '\r': out += "\\r"; i++; continue;
            case '\t': out += "\\t"; i++; continue;
            case '\b': out += "\\b"; i++; continue;
            case '\f': out += "\\f"; i++; continue;
            default: break;
        }
        if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
            i++;
            continue;
        }
        auto n = utf8_sequence(s, i);
        if (n == 0) {
            out += "\xEF\xBF\xBD";   // U+FFFD for one invalid byte
            i++;
            continue;
        }
        out.append(s.data() + i, n);
        i += n;
    }
    out += '"';
}

}

std::string json_quote(std::string_view s) {
    std::string out;
    append_quoted(out, s);
    return out;
}

void JsonWriter::before_value() {
    if (after_key_) {
        after_key_ = false;
        return;
    }
    if (!first_.empty()) {
        if (!first_.back()) out_ += ',';
        first_.back() = false;
    }
}

JsonWriter& JsonWriter::begin_object() {
    before_value();
    out_ += '{';
    first_.push_back(true);
    return *this;
}

JsonWriter& JsonWriter::end_object() {
    out_ += '}';
    first_.pop_back();
    return *this;
}

JsonWriter& JsonWriter::begin_array() {
    before_value();
    out_ += '[';
    first_.push_back(true);
    return *this;
}

JsonWriter& JsonWriter::end_array() {
    out_ += ']';
    first_.pop_back();
    return *this;
}

JsonWriter& JsonWriter::key(std::string_view k) {
    before_value();
    append_quoted(out_, k);
    out_ += ':';
    after_key_ = true;
    return *this;
}

JsonWriter& JsonWriter::null() {
    before_value();
    out_ += "null";
    return *this;
}

JsonWriter& JsonWriter::value(bool v) {
    before_value();
    out_ += v ? "true" : "false";
    return *this;
}

JsonWriter& JsonWriter::value(std::int64_t v) {
    before_value();
    out_ += std::to_string(v);
    return *this;
}

JsonWriter& JsonWriter::value(std::uint64_t v) {
    before_value();
    out_ += std::to_string(v);
    return *this;
}

JsonWriter& JsonWriter::value(double v) {
    if (!std::isfinite(v)) return null();
    before_value();
    char buf[64];
    auto r = std::to_chars(buf, buf + sizeof buf, v);
    out_.append(buf, r.ptr);
    return *this;
}

JsonWriter& JsonWriter::value(std::string_view v) {
    before_value();
    append_quoted(out_, v);
    return *this;
}

JsonWriter& JsonWriter::value(const introspect::Value& v) {
    using introspect::ValueType;
    switch (v.type()) {
        case ValueType::null: return null();
        case ValueType::integer: return value(*v.if_integer());
        case ValueType::real: return value(*v.if_real());
        case ValueType::text:
        case ValueType::identifier: return value(*v.as_text());
        case ValueType::bytes: {
            static constexpr char hex[] = "0123456789abcdef";
            std::string s;
            for (auto b: *v.if_bytes()) { s += hex[b >> 4]; s += hex[b & 15]; }
            return value(std::string_view(s));
        }
    }
    return null();
}

JsonWriter& JsonWriter::value(const logos::writ::Object& o) {
    using logos::writ::Object;
    if (o.is_null()) return null();
    if (auto b = o.as_bool()) return value(*b);
    if (o.is_int()) {
        if (auto i = o.as_i64()) return value(*i);
        if (auto u = o.as_u64()) return value(*u);
    }
    if (auto d = o.as_f64()) return value(*d);
    if (auto s = o.as_str()) return value(*s);
    if (o.is_array()) {
        begin_array();
        for (std::uint64_t i = 0; i < o.size(); i++) value(*o.at(i));
        return end_array();
    }
    if (o.is_map()) {
        begin_object();
        o.as_map().for_each([&](std::string_view k, logos::writ::AnyVal v) {
            key(k);
            value(Object(v, o.holder()));
        });
        return end_object();
    }
    // An SDN-only value (a typed literal, a tiny map): its SDN text, as a string.
    return value(std::string_view(o.to_string()));
}

JsonWriter& JsonWriter::raw(std::string_view json) {
    before_value();
    out_ += json;
    return *this;
}

std::optional<JsonDoc> parse_json(std::string_view text, std::string* error) {
    logos::writ::TextParseError err;
    auto r = logos::writ::text_parse(text, &err);
    if (!r) {
        if (error) *error = std::string(err.msg) + " at offset " + std::to_string(err.pos);
        return std::nullopt;
    }
    return JsonDoc{std::move(*r)};
}

}
