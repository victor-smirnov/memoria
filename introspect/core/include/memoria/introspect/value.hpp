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

#pragma once

// The values of introspection relations (docs/datascope-design.md, section 2): a small
// closed set of types that every query engine can represent.

#include <compare>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace memoria::introspect {

enum class ValueType : std::uint8_t {
    null,
    integer,     // i64
    real,        // double
    text,        // UTF-8
    bytes,
    identifier,  // UID256, block id: canonical text; engines see it as text
};

std::string_view to_string(ValueType t) noexcept;

using Bytes = std::vector<std::uint8_t>;

// An identifier in its canonical text form. A distinct type, so a relation's
// identifier column stays an identifier until an engine maps it.
struct Identifier {
    std::string text;
    friend auto operator<=>(const Identifier&, const Identifier&) = default;
};

// One cell. Owning: a cursor's column() result stays valid after next().
class Value {
public:
    using Storage = std::variant<std::monostate, std::int64_t, double, std::string, Bytes, Identifier>;

    Value() noexcept = default;
    Value(std::nullopt_t) noexcept {}

    template <typename I>
        requires(std::integral<I> && !std::same_as<I, bool>)
    Value(I v) noexcept: v_(static_cast<std::int64_t>(v)) {}
    Value(bool v) noexcept: v_(std::int64_t{v}) {}
    Value(double v) noexcept: v_(v) {}
    Value(std::string v) noexcept: v_(std::move(v)) {}
    Value(std::string_view v): v_(std::string(v)) {}
    Value(const char* v): v_(std::string(v)) {}
    Value(Bytes v) noexcept: v_(std::move(v)) {}
    Value(Identifier v) noexcept: v_(std::move(v)) {}

    template <typename T>
    Value(const std::optional<T>& v): Value(v ? Value(*v) : Value()) {}

    static Value identifier(std::string_view text) { return Value(Identifier{std::string(text)}); }
    static Value bytes(std::span<const std::uint8_t> b) { return Value(Bytes(b.begin(), b.end())); }

    ValueType type() const noexcept { return static_cast<ValueType>(v_.index()); }
    bool is_null() const noexcept { return v_.index() == 0; }

    const std::int64_t* if_integer() const noexcept { return std::get_if<std::int64_t>(&v_); }
    const double* if_real() const noexcept { return std::get_if<double>(&v_); }
    const std::string* if_text() const noexcept { return std::get_if<std::string>(&v_); }
    const Bytes* if_bytes() const noexcept { return std::get_if<Bytes>(&v_); }
    const Identifier* if_identifier() const noexcept { return std::get_if<Identifier>(&v_); }

    // The text of a text or identifier value.
    std::optional<std::string_view> as_text() const noexcept {
        if (auto* s = if_text()) return *s;
        if (auto* i = if_identifier()) return i->text;
        return std::nullopt;
    }

    std::optional<std::int64_t> as_integer() const noexcept {
        if (auto* i = if_integer()) return *i;
        return std::nullopt;
    }

    const Storage& storage() const noexcept { return v_; }

    // Display text: NULL, digits, the shortest round-trip real, the text, x'hex'.
    std::string to_display() const;

    // Same type and same content. Engines compare with their own rules; this is the
    // equality of relation values, used for residual filtering and tests.
    friend bool operator==(const Value&, const Value&) = default;
    friend std::partial_ordering operator<=>(const Value& a, const Value& b) {
        return a.v_ <=> b.v_;
    }

private:
    Storage v_;
};

// Converts `v` to column type `t` the way SQL column affinity would: integer text to
// an integer, an integral real to an integer, a number to text. Returns nullopt when
// no value of type `t` can equal `v` (a binding that selects nothing). Null stays null.
std::optional<Value> coerce(const Value& v, ValueType t);

}
