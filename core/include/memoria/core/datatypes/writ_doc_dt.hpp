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

// WritDoc: a Writ document as a value of a B-tree container (Map<K, WritDoc>,
// a BTSS container). The value is the document's image (writ_documents.hpp)
// as 64-bit words: an image is whole words, and words are 8-aligned in a
// leaf, so a document is read in place there (writ_doc.hpp). A value is in
// one leaf: one larger than the store's largest block is refused.

#include <memoria/core/types.hpp>
#include <memoria/core/tools/span.hpp>
#include <memoria/core/memory/shared_ptr.hpp>
#include <memoria/core/datatypes/core.hpp>
#include <memoria/core/datatypes/traits.hpp>

#include <fmt/ostream.h>

#include <algorithm>
#include <cstdint>
#include <ostream>
#include <span>
#include <tuple>

namespace memoria {

struct WritDoc {};

template <>
struct TypeHash<WritDoc>: UInt64Value<43> {};

// A document's image: `size` words at `data`, not owned.
// kb-anchor: core.writ_doc.view
class WritDocView {
    const uint64_t* data_{};
    size_t size_{};

public:
    using value_type = const uint64_t;

    constexpr WritDocView() noexcept = default;
    constexpr WritDocView(const uint64_t* data, size_t size) noexcept: data_(data), size_(size) {}

    const uint64_t* data() const noexcept { return data_; }
    size_t size() const noexcept { return size_; }
    size_t length() const noexcept { return size_; }

    std::span<const uint8_t> bytes() const noexcept {
        return {reinterpret_cast<const uint8_t*>(data_), size_ * sizeof(uint64_t)};
    }

    bool operator==(const WritDocView& other) const noexcept {
        return size_ == other.size_ && std::equal(data_, data_ + size_, other.data_);
    }
};

// In dumps: the image's size, not its words.
inline std::ostream& operator<<(std::ostream& out, const WritDocView& view) {
    return out << "WritDoc(" << view.size() * sizeof(uint64_t) << " bytes)";
}

template <>
struct DataTypeTraits<WritDoc>: DataTypeTraitsBase<WritDoc>
{
    using ViewType      = WritDocView;
    using ConstViewType = WritDocView;
    using AtomType      = uint64_t;


    static constexpr bool isDataType          = true;

    using DataSpan = Span<const AtomType>;
    using SpanList = TL<DataSpan>;
    using SpanTuple = meta::as_tuple<SpanList>;

    using DataDimensionsList  = TL<DataSpan>;
    using DataDimensionsTuple = meta::as_tuple<DataDimensionsList>;

    using TypeDimensionsList  = TL<>;
    using TypeDimensionsTuple = meta::as_tuple<TypeDimensionsList>;

    static DataDimensionsTuple describe_data(ViewType view) {
        return std::make_tuple(DataSpan(view.data(), view.size()));
    }

    static DataDimensionsTuple describe_data(const ViewType* view) {
        return std::make_tuple(DataSpan(view->data(), view->size()));
    }

    static TypeDimensionsTuple describe_type(ViewType) {
        return std::make_tuple();
    }

    static TypeDimensionsTuple describe_type(const WritDoc&) {
        return TypeDimensionsTuple{};
    }

    static ViewType make_view(const DataDimensionsTuple& data) {
        return ViewType(std::get<0>(data).data(), std::get<0>(data).size());
    }

    static ViewType make_view(const TypeDimensionsTuple&, const DataDimensionsTuple& data) {
        return ViewType(std::get<0>(data).data(), std::get<0>(data).size());
    }
};

template <typename Selector>
struct DatatypeEqualityComparator<WritDoc, Selector> {
    static bool equals(const WritDocView& left, const WritDocView& right) {
        return left == right;
    }
};

}

// Of the image's words, as == compares them.
template <>
struct std::hash<memoria::WritDocView> {
    size_t operator()(const memoria::WritDocView& view) const noexcept {
        size_t h = 14695981039346656037ull;
        for (size_t c = 0; c < view.size(); c++) {
            h = (h ^ view.data()[c]) * 1099511628211ull;
        }
        return h;
    }
};

template <>
struct fmt::formatter<memoria::WritDocView>: fmt::ostream_formatter {};
