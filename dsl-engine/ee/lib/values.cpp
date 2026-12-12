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


#include <limits>
#include <memoria/ee/values.hpp>

#include <charconv>
#include <cstdio>

namespace memoria::ee {

std::string_view to_string(Kind k) noexcept
{
    switch (k) {
        case Kind::number:    return "number";
        case Kind::unsigned_: return "unsigned";
        case Kind::float_:    return "float";
        case Kind::symbol:    return "symbol";
        case Kind::boolean:   return "bool";
    }
    return "?";
}

Word SymbolTable::intern(std::string_view s)
{
    if (auto it = ids_.find(s); it != ids_.end()) {
        return it->second;
    }
    const std::string& stored = storage_.emplace_back(s);
    const Word id = texts_.size();
    texts_.push_back(&stored);
    ids_.emplace(std::string_view(stored), id);
    return id;
}

std::optional<Word> SymbolTable::find(std::string_view s) const
{
    if (auto it = ids_.find(s); it != ids_.end()) {
        return it->second;
    }
    return std::nullopt;
}

int compare(Kind k, Word a, Word b, const SymbolTable& symbols) noexcept
{
    switch (k) {
        case Kind::number: {
            const auto x = as_i64(a), y = as_i64(b);
            return x < y ? -1 : x > y;
        }
        case Kind::float_: {
            const auto x = as_f64(a), y = as_f64(b);
            return x < y ? -1 : x > y;
        }
        case Kind::symbol: {
            if (a == b) {
                return 0;
            }
            const auto c = symbols.text(a).compare(symbols.text(b));
            return c < 0 ? -1 : c > 0;
        }
        default:
            return a < b ? -1 : a > b;
    }
}

std::string format(Kind k, Word w, const SymbolTable& symbols)
{
    switch (k) {
        case Kind::number:    return std::to_string(as_i64(w));
        case Kind::unsigned_: return std::to_string(w);
        case Kind::float_: {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", as_f64(w));
            return buf;
        }
        case Kind::symbol:    return std::string(symbols.text(w));
        case Kind::boolean:   return w ? "true" : "false";
    }
    return {};
}

namespace {

template <typename T>
std::optional<T> parse_int(std::string_view t)
{
    int base = 10;
    bool neg = false;
    if (!t.empty() && (t[0] == '-' || t[0] == '+')) {
        neg = t[0] == '-';
        t.remove_prefix(1);
    }
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
        base = 16;
        t.remove_prefix(2);
    }
    else if (t.size() > 2 && t[0] == '0' && (t[1] == 'b' || t[1] == 'B')) {
        base = 2;
        t.remove_prefix(2);
    }
    uint64_t v = 0;
    auto [p, ec] = std::from_chars(t.data(), t.data() + t.size(), v, base);
    if (ec != std::errc{} || p != t.data() + t.size() || t.empty()) {
        return std::nullopt;
    }
    // Out of T's range is no value; a hexadecimal or binary literal is a bit
    // pattern (M-R13, as sql/lib/dl_eval.cpp).
    if constexpr (std::is_signed_v<T>) {
        const uint64_t limit = uint64_t(std::numeric_limits<T>::max()) + (neg ? 1 : 0);
        if (v > limit && !(base != 10 && !neg)) {
            return std::nullopt;
        }
    }
    else if (neg && v != 0) {
        return std::nullopt;
    }
    return neg ? T(0 - v) : T(v);
}

}

std::optional<Word> parse(Kind k, std::string_view text, SymbolTable& symbols)
{
    switch (k) {
        case Kind::number:
            if (auto v = parse_int<int64_t>(text)) {
                return from_i64(*v);
            }
            return std::nullopt;
        case Kind::unsigned_:
            return parse_int<uint64_t>(text);
        case Kind::float_: {
            double v{};
            auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
            if (ec != std::errc{} || p != text.data() + text.size()) {
                return std::nullopt;
            }
            return from_f64(v);
        }
        case Kind::symbol:
            return symbols.intern(text);
        default:
            return std::nullopt;
    }
}

}
