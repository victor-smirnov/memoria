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

// WritKey: a Writ value as a key of a B-tree container (Map<WritKey, V>).
//
// A container of WritKey keys has a declared key type, an Ordered datatype
// of the catalog (catalog.hpp): WritKey(TypeHash<DT>::Value) in the
// container's type name, kept in its root's ext data. Every key is a value
// of that type: a value is converted to it (dt_convert) when a key is made
// (writ_key_image(), the batch input of WritKey), and a key image given to
// the container is checked against it. Keys of one container are compared
// by the Writ order (writ_order) of their values; keys of other types are
// never compared.
//
// A key is a document of one value: its image (writ_documents.hpp) as
// 64-bit words, the value at the root. Small: an integer that fits 56 bits
// is one word, an int64, a double or a short string three, a UID256 six.

#include <memoria/core/types.hpp>
#include <memoria/core/tools/span.hpp>
#include <memoria/core/memory/shared_ptr.hpp>
#include <memoria/core/datatypes/core.hpp>
#include <memoria/core/datatypes/traits.hpp>

#include <fmt/ostream.h>

#include <compare>
#include <cstdint>
#include <ostream>
#include <span>
#include <tuple>

namespace memoria {

// The key type of a container: a datatype's TypeHash (0: none declared).
class WritKey {
    uint64_t type_hash_{};

public:
    constexpr WritKey() noexcept = default;
    constexpr explicit WritKey(uint64_t type_hash) noexcept: type_hash_(type_hash) {}

    template <typename DT>
    static constexpr WritKey of() noexcept {
        return WritKey(TypeHash<DT>::Value);
    }

    constexpr uint64_t type_hash() const noexcept { return type_hash_; }

    constexpr bool operator==(const WritKey&) const noexcept = default;
};

template <>
struct TypeHash<WritKey>: UInt64Value<44> {};

// A tuple of ordered values, the type of a composite key (docs/sql-engine-design.md,
// 12.1, C10): a Writ array whose elements are ordered values (no maps), ordered
// element by element (writ_order: null first, a prefix before its extensions).
// A catalog datatype only: a container keys it as a `WritKey`.
struct WritTuple {};

template <>
struct TypeHash<WritTuple>: UInt64Value<45> {};

// A key's image: `size` words at `data`, not owned.
class WritKeyView {
    const uint64_t* data_{};
    size_t size_{};

public:
    using value_type = const uint64_t;

    constexpr WritKeyView() noexcept = default;
    constexpr WritKeyView(const uint64_t* data, size_t size) noexcept: data_(data), size_(size) {}

    const uint64_t* data() const noexcept { return data_; }
    size_t size() const noexcept { return size_; }
    size_t length() const noexcept { return size_; }

    std::span<const uint8_t> bytes() const noexcept {
        return {reinterpret_cast<const uint8_t*>(data_), size_ * sizeof(uint64_t)};
    }

    // The Writ order of the two keys' values (-1, 0, 1). Keys of one
    // container are of one type; for values Writ does not order (a corrupt
    // key) the images' words are compared, so the order stays total.
    int compare(const WritKeyView& other) const noexcept;

    bool operator==(const WritKeyView& other) const noexcept {
        return compare(other) == 0;
    }

    std::strong_ordering operator<=>(const WritKeyView& other) const noexcept {
        return compare(other) <=> 0;
    }

    // Agrees with ==: Writ's hash of the value (writ_hash), of the images'
    // words where Writ does not order the value.
    size_t hash() const noexcept;
};

// The key's value as Writ text: 42, "abc", 1.5.
std::ostream& operator<<(std::ostream& out, const WritKeyView& view);

template <>
struct DataTypeTraits<WritKey>: DataTypeTraitsBase<WritKey>
{
    using ViewType      = WritKeyView;
    using ConstViewType = WritKeyView;
    using AtomType      = uint64_t;


    static constexpr bool isDataType          = true;

    using DataSpan = Span<const AtomType>;
    using SpanList = TL<DataSpan>;
    using SpanTuple = meta::as_tuple<SpanList>;

    using DataDimensionsList  = TL<DataSpan>;
    using DataDimensionsTuple = meta::as_tuple<DataDimensionsList>;

    // The declared key type's TypeHash: a container keeps it in its
    // root's ext data.
    using TypeDimensionsList  = TL<uint64_t>;
    using TypeDimensionsTuple = meta::as_tuple<TypeDimensionsList>;

    static DataDimensionsTuple describe_data(ViewType view) {
        return std::make_tuple(DataSpan(view.data(), view.size()));
    }

    static DataDimensionsTuple describe_data(const ViewType* view) {
        return std::make_tuple(DataSpan(view->data(), view->size()));
    }

    static TypeDimensionsTuple describe_type(const WritKey& key) {
        return TypeDimensionsTuple{key.type_hash()};
    }

    static ViewType make_view(const DataDimensionsTuple& data) {
        return ViewType(std::get<0>(data).data(), std::get<0>(data).size());
    }

    static ViewType make_view(const TypeDimensionsTuple&, const DataDimensionsTuple& data) {
        return ViewType(std::get<0>(data).data(), std::get<0>(data).size());
    }
};

template <typename Selector>
struct DatatypeEqualityComparator<WritKey, Selector> {
    static bool equals(const WritKeyView& left, const WritKeyView& right) {
        return left == right;
    }
};

template <typename Selector>
struct DatatypeComparator<WritKey, Selector> {
    static int32_t compare(const WritKeyView& left, const WritKeyView& right) {
        return left.compare(right);
    }
};

}

template <>
struct fmt::formatter<memoria::WritKeyView>: fmt::ostream_formatter {};

template <>
struct std::hash<memoria::WritKeyView> {
    size_t operator()(const memoria::WritKeyView& view) const noexcept {
        return view.hash();
    }
};
