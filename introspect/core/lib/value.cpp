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

#include <memoria/introspect/value.hpp>

#include <charconv>
#include <cmath>
#include <limits>

namespace memoria::introspect {

std::string_view to_string(ValueType t) noexcept {
    switch (t) {
        case ValueType::null: return "null";
        case ValueType::integer: return "integer";
        case ValueType::real: return "real";
        case ValueType::text: return "text";
        case ValueType::bytes: return "bytes";
        case ValueType::identifier: return "identifier";
    }
    return "unknown";
}

namespace {

std::string real_text(double d) {
    if (std::isnan(d)) return "NaN";
    if (std::isinf(d)) return d > 0 ? "Inf" : "-Inf";
    char buf[64];
    auto r = std::to_chars(buf, buf + sizeof buf, d);
    std::string s(buf, r.ptr);
    if (s.find_first_of(".e") == std::string::npos) s += ".0";
    return s;
}

std::optional<std::int64_t> parse_integer(std::string_view s) {
    std::int64_t v{};
    auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc{} || r.ptr != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

std::optional<double> parse_real(std::string_view s) {
    double v{};
    auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc{} || r.ptr != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

std::optional<std::int64_t> integral_real(double d) {
    // 2^63 is exactly representable; the range is [-2^63, 2^63).
    if (!std::isfinite(d) || d != std::trunc(d) || d < -9223372036854775808.0 || d >= 9223372036854775808.0)
        return std::nullopt;
    return static_cast<std::int64_t>(d);
}

}

std::string Value::to_display() const {
    switch (type()) {
        case ValueType::null: return "NULL";
        case ValueType::integer: return std::to_string(*if_integer());
        case ValueType::real: return real_text(*if_real());
        case ValueType::text: return *if_text();
        case ValueType::identifier: return if_identifier()->text;
        case ValueType::bytes: {
            static constexpr char hex[] = "0123456789abcdef";
            std::string s = "x'";
            for (auto b: *if_bytes()) { s += hex[b >> 4]; s += hex[b & 15]; }
            s += '\'';
            return s;
        }
    }
    return {};
}

std::optional<Value> coerce(const Value& v, ValueType t) {
    if (v.is_null()) return Value();
    switch (t) {
        case ValueType::null:
            return std::nullopt;
        case ValueType::integer:
            if (v.if_integer()) return v;
            if (auto* d = v.if_real()) {
                if (auto i = integral_real(*d)) return Value(*i);
                return std::nullopt;
            }
            if (auto s = v.as_text()) {
                if (auto i = parse_integer(*s)) return Value(*i);
                if (auto d = parse_real(*s))
                    if (auto i = integral_real(*d)) return Value(*i);
            }
            return std::nullopt;
        case ValueType::real:
            if (v.if_real()) return v;
            if (auto* i = v.if_integer()) return Value(static_cast<double>(*i));
            if (auto s = v.as_text())
                if (auto d = parse_real(*s)) return Value(*d);
            return std::nullopt;
        case ValueType::text:
        case ValueType::identifier: {
            std::string s;
            if (auto tx = v.as_text()) s = std::string(*tx);
            else if (v.if_integer() || v.if_real()) s = v.to_display();
            else return std::nullopt;
            if (t == ValueType::text) return Value(std::move(s));
            return Value(Identifier{std::move(s)});
        }
        case ValueType::bytes:
            if (v.if_bytes()) return v;
            return std::nullopt;
    }
    return std::nullopt;
}

}
