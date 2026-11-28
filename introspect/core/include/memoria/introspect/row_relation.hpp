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

// Relations over C++ ranges of row structs, with little boilerplate:
//
//   struct Node { std::int64_t id; std::optional<std::int64_t> parent_id; std::string label; };
//
//   RelationPtr nodes = RowRelation<Node>("nodes", "One row per node.")
//       .column("id", &Node::id, "Node id.")
//       .column("parent_id", &Node::parent_id, "Parent node id; NULL for a root.")
//       .column("label", &Node::label, "Display label.")
//       .pattern({"id"}, 1, 1)
//       .pattern({"parent_id"}, 4, 4)
//       .pattern({}, 1000, 1000)
//       .build([state](const Bindings& b) -> std::generator<Node> { ... });
//
// The source gets the bindings of the chosen pattern and returns any input range of
// rows (std::generator, a vector, a view). Column types follow the member types:
// integers and bool are integer, floating point is real, std::string is text,
// Identifier and Bytes are themselves, std::optional<T> is a nullable T. The cursor
// also checks every bound column on each row, so a source may return a superset of
// the selected rows (it stays correct, only slower).
//
// The source is called as const and may be called from several threads at once (one
// per engine connection). A source that is a coroutine lambda reads its captures
// through the lambda object, which the Relation owns: a cursor must not outlive its
// relation (the engine adapters hold relations by RelationPtr).

#include <memoria/introspect/relation.hpp>

#include <concepts>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace memoria::introspect {

namespace detail {

template <typename T> struct ColumnTypeOf;

template <typename T>
    requires(std::integral<T>)
struct ColumnTypeOf<T> { static constexpr ValueType value = ValueType::integer; };

template <std::floating_point T>
struct ColumnTypeOf<T> { static constexpr ValueType value = ValueType::real; };

template <> struct ColumnTypeOf<std::string> { static constexpr ValueType value = ValueType::text; };
template <> struct ColumnTypeOf<Identifier> { static constexpr ValueType value = ValueType::identifier; };
template <> struct ColumnTypeOf<Bytes> { static constexpr ValueType value = ValueType::bytes; };

template <typename T>
struct ColumnTypeOf<std::optional<T>> { static constexpr ValueType value = ColumnTypeOf<T>::value; };

template <typename Row>
using Getter = std::function<Value(const Row&)>;

template <typename Row, std::ranges::input_range R>
class RowCursor {
    using Iter = std::ranges::iterator_t<R>;
    using Sent = std::ranges::sentinel_t<R>;
    using Ref = std::ranges::range_reference_t<R>;
    static constexpr bool by_reference = std::is_reference_v<Ref>;

    struct State {
        Bindings bindings;
        std::optional<R> range;
        std::optional<Iter> it;
        std::optional<std::conditional_t<by_reference, std::monostate, Row>> current;
        bool at_end = false;
    };

public:
    // The source gets the cursor's own copy of the bindings: a coroutine source keeps
    // a reference to its parameter, which must outlive the range.
    template <typename Source>
    RowCursor(const Source& source, std::shared_ptr<const std::vector<Getter<Row>>> getters, const Bindings& b):
        state_(std::make_unique<State>(State{b, {}, {}, {}, false})),
        getters_(std::move(getters))
    {
        state_->range.emplace(source(state_->bindings));
    }

    bool next() {
        auto& s = *state_;
        if (s.at_end) return false;
        while (true) {
            if (!s.it) s.it.emplace(std::ranges::begin(*s.range));
            else ++*s.it;
            if (*s.it == std::ranges::end(*s.range)) {
                s.at_end = true;
                s.current.reset();
                return false;
            }
            if constexpr (!by_reference) s.current.emplace(**s.it);
            if (passes()) return true;
        }
    }

    Value column(std::size_t i) const { return (*getters_)[i](row()); }

private:
    const Row& row() const {
        if constexpr (by_reference) return **state_->it;
        else return *state_->current;
    }

    bool passes() const {
        auto& bs = state_->bindings;
        for (auto& b: bs.items())
            if (!bs.accepts(b.column, (*getters_)[b.column](row()))) return false;
        return true;
    }

    // Heap state: the iterator of a range must not move after begin().
    std::unique_ptr<State> state_;
    std::shared_ptr<const std::vector<Getter<Row>>> getters_;
};

}

template <typename Row>
class RowRelation {
public:
    RowRelation(std::string name, std::string doc) {
        info_.name = std::move(name);
        info_.doc = std::move(doc);
    }

    // A column read from a data member; its type follows the member type.
    template <typename M>
    RowRelation& column(std::string name, M Row::* member, std::string doc) {
        info_.columns.push_back(ColumnInfo{std::move(name), detail::ColumnTypeOf<M>::value, std::move(doc)});
        getters_.push_back([member](const Row& r) { return Value(r.*member); });
        return *this;
    }

    // A computed column: `get(row)` returns something convertible to Value of type `t`.
    template <typename F>
        requires std::invocable<F&, const Row&>
    RowRelation& column(std::string name, ValueType t, F get, std::string doc) {
        info_.columns.push_back(ColumnInfo{std::move(name), t, std::move(doc)});
        getters_.push_back([get = std::move(get)](const Row& r) { return Value(get(r)); });
        return *this;
    }

    // An access pattern over columns named so far.
    RowRelation& pattern(std::initializer_list<std::string_view> bound, double cost, std::uint64_t rows) {
        ColumnSet s;
        for (auto n: bound) {
            std::size_t i = 0;
            while (i < info_.columns.size() && info_.columns[i].name != n) i++;
            if (i == info_.columns.size())
                throw std::invalid_argument("relation " + info_.name + ": pattern names unknown column " + std::string(n));
            s.insert(i);
        }
        info_.access_patterns.push_back(AccessPattern{s, cost, rows});
        return *this;
    }

    template <typename Source>
        requires std::ranges::input_range<std::invoke_result_t<const Source&, const Bindings&>>
    RelationPtr build(Source source) && {
        using R = std::invoke_result_t<const Source&, const Bindings&>;
        auto getters = std::make_shared<const std::vector<detail::Getter<Row>>>(std::move(getters_));
        OpenFn open = [source = std::move(source), getters](const Bindings& b) -> std::unique_ptr<Cursor> {
            return make_cursor(detail::RowCursor<Row, R>(source, getters, b));
        };
        return std::make_shared<const Relation>(std::move(info_), std::move(open));
    }

    template <typename Source>
    RelationPtr build(Source source) & { return std::move(*this).build(std::move(source)); }

private:
    RelationInfo info_;
    std::vector<detail::Getter<Row>> getters_;
};

}
