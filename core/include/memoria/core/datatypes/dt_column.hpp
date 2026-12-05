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

// Columns of values of a variable-size datatype, in the encodings a frame
// exports them in (docs/ctr-api-design.md, section 11, "Spans"):
//
// - VarColumn<DT>: the packed layout itself, as Arrow's: size + 1 byte
//   offsets, then the data; a view is made on access, nothing is copied;
// - DTSpan<DT> (dt_span.hpp): an array of views, made for the frame;
// - DTColumn<DT>: either, chosen at run time. A random-access, sized range
//   (it branches per element), and visit(fn), which branches once and gives
//   fn the column of its encoding, so the loops inside are monomorphic.
//
// Each is a view of memory a holder keeps alive, as DTSpan: its reference is
// DTRef<DT>, its value type DTValue<DT>; not borrowed.

#include <memoria/core/datatypes/dt_span.hpp>
#include <memoria/core/datatypes/traits.hpp>
#include <memoria/core/datatypes/dt_values.hpp>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <ranges>
#include <tuple>
#include <utility>

namespace memoria {

// A variable-size datatype whose data is one span of atoms (Varchar,
// WritKey, WritDoc): what a packed buffer stores as offsets and data.
template <typename DT>
concept SpanEncodedDataType = VariableSizeDataType<DT> &&
    std::tuple_size_v<DTTDataDimensionsTuple<DT>> == 1 &&
    requires(const DTTDataDimensionsTuple<DT>& data) {
        { DataTypeTraits<DT>::make_view(data) } -> std::convertible_to<DTViewT<DT>>;
    };

namespace detail {

// The holder's reference count, as DTSpan keeps it.
class HolderRef {
    LWMemHolder* holder_{};

public:
    HolderRef() noexcept = default;
    explicit HolderRef(LWMemHolder* holder) noexcept: holder_(holder) {
        if (holder_) {
            holder_->ref_copy();
        }
    }
    HolderRef(const HolderRef& other) noexcept: HolderRef(other.holder_) {}
    HolderRef(HolderRef&& other) noexcept: holder_(std::exchange(other.holder_, nullptr)) {}
    ~HolderRef() noexcept {
        if (holder_) {
            holder_->unref();
        }
    }
    HolderRef& operator=(HolderRef other) noexcept {
        std::swap(holder_, other.holder_);
        return *this;
    }
    LWMemHolder* get() const noexcept { return holder_; }
};

}

template <SpanEncodedDataType DT>
class VarColumn: public std::ranges::view_interface<VarColumn<DT>> {
    using DataSpan = std::tuple_element_t<0, DTTDataDimensionsTuple<DT>>;
    using Atom = typename DataSpan::element_type;

    detail::HolderRef holder_{};
    const uint32_t* offsets_{};
    const std::byte* data_{};
    size_t size_{};

    static DTViewT<DT> view_at(const uint32_t* offsets, const std::byte* data, size_t i) noexcept {
        const uint32_t b = offsets[i];
        const uint32_t e = offsets[i + 1];
        return DataTypeTraits<DT>::make_view(std::make_tuple(
            DataSpan(reinterpret_cast<Atom*>(data + b), (e - b) / sizeof(Atom))));
    }

public:
    using datatype = DT;

    class iterator {
        LWMemHolder* holder_{};
        const uint32_t* offsets_{};
        const std::byte* data_{};

    public:
        using iterator_concept = std::random_access_iterator_tag;
        using value_type       = DTValue<DT>;
        using difference_type  = std::ptrdiff_t;
        using reference        = DTRef<DT>;

        iterator() noexcept = default;
        iterator(LWMemHolder* holder, const uint32_t* offsets, const std::byte* data) noexcept:
            holder_(holder), offsets_(offsets), data_(data) {}

        reference operator*() const noexcept {
            return make_dt_ref<DT>(holder_, view_at(offsets_, data_, 0));
        }
        reference operator[](difference_type n) const noexcept {
            return make_dt_ref<DT>(holder_, view_at(offsets_ + n, data_, 0));
        }

        iterator& operator++() noexcept { ++offsets_; return *this; }
        iterator operator++(int) noexcept { auto t = *this; ++offsets_; return t; }
        iterator& operator--() noexcept { --offsets_; return *this; }
        iterator operator--(int) noexcept { auto t = *this; --offsets_; return t; }
        iterator& operator+=(difference_type n) noexcept { offsets_ += n; return *this; }
        iterator& operator-=(difference_type n) noexcept { offsets_ -= n; return *this; }
        friend iterator operator+(iterator i, difference_type n) noexcept { return i += n; }
        friend iterator operator+(difference_type n, iterator i) noexcept { return i += n; }
        friend iterator operator-(iterator i, difference_type n) noexcept { return i -= n; }
        friend difference_type operator-(const iterator& a, const iterator& b) noexcept {
            return a.offsets_ - b.offsets_;
        }
        friend bool operator==(const iterator& a, const iterator& b) noexcept {
            return a.offsets_ == b.offsets_;
        }
        friend std::strong_ordering operator<=>(const iterator& a, const iterator& b) noexcept {
            return a.offsets_ <=> b.offsets_;
        }
    };

    VarColumn() noexcept = default;

    // `size` values: offsets[size + 1] in bytes into `data`.
    VarColumn(LWMemHolder* holder, const uint32_t* offsets, const void* data, size_t size) noexcept:
        holder_(holder), offsets_(offsets), data_(static_cast<const std::byte*>(data)), size_(size) {}

    iterator begin() const noexcept MEMORIA_LIFETIMEBOUND {
        return iterator(holder_.get(), offsets_, data_);
    }
    iterator end() const noexcept MEMORIA_LIFETIMEBOUND {
        return iterator(holder_.get(), offsets_ + size_, data_);
    }

    size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }

    // The view of value i, valid while the column lives.
    DTViewT<DT> view(size_t i) const noexcept MEMORIA_LIFETIMEBOUND {
        return view_at(offsets_, data_, i);
    }

    LWMemHolder* holder() const noexcept { return holder_.get(); }

    // The packed layout: size() + 1 byte offsets into data().
    const uint32_t* offsets() const noexcept MEMORIA_LIFETIMEBOUND { return offsets_; }
    const std::byte* data() const noexcept MEMORIA_LIFETIMEBOUND { return data_; }

    // The values [start, start + count), clamped.
    VarColumn subspan(size_t start, size_t count = std::dynamic_extent) const noexcept
    {
        const size_t from = start < size_ ? start : size_;
        const size_t n = count < size_ - from ? count : size_ - from;
        return VarColumn(holder_.get(), offsets_ + from, data_, n);
    }

    VarColumn first(size_t count) const noexcept {
        return subspan(0, count);
    }

    VarColumn last(size_t count) const noexcept {
        return subspan(count < size_ ? size_ - count : 0);
    }
};

// The encoding of a column of a frame (FrameABI, api/common/frame.hpp).
enum class ColumnKind: uint8_t {
    absent, fixed, var, views, symbols
};

template <SpanEncodedDataType DT>
class DTColumn: public std::ranges::view_interface<DTColumn<DT>> {
    using ViewT = DTViewT<DT>;

    detail::HolderRef holder_{};
    ColumnKind kind_{ColumnKind::absent};
    const void* data_{};           // var: the data; views: ViewT[size]
    const uint32_t* offsets_{};    // var
    size_t size_{};

    VarColumn<DT> as_var() const noexcept {
        return VarColumn<DT>(holder_.get(), offsets_, data_, size_);
    }
    DTSpan<DT> as_views() const noexcept {
        return DTSpan<DT>(holder_.get(), Span<const ViewT>(static_cast<const ViewT*>(data_), size_));
    }

public:
    using datatype = DT;

    class iterator {
        const DTColumn* column_{};
        size_t idx_{};

    public:
        using iterator_concept = std::random_access_iterator_tag;
        using value_type       = DTValue<DT>;
        using difference_type  = std::ptrdiff_t;
        using reference        = DTRef<DT>;

        iterator() noexcept = default;
        iterator(const DTColumn* column, size_t idx) noexcept: column_(column), idx_(idx) {}

        reference operator*() const noexcept { return (*column_)[idx_]; }
        reference operator[](difference_type n) const noexcept { return (*column_)[idx_ + n]; }

        iterator& operator++() noexcept { ++idx_; return *this; }
        iterator operator++(int) noexcept { auto t = *this; ++idx_; return t; }
        iterator& operator--() noexcept { --idx_; return *this; }
        iterator operator--(int) noexcept { auto t = *this; --idx_; return t; }
        iterator& operator+=(difference_type n) noexcept { idx_ += n; return *this; }
        iterator& operator-=(difference_type n) noexcept { idx_ -= n; return *this; }
        friend iterator operator+(iterator i, difference_type n) noexcept { return i += n; }
        friend iterator operator+(difference_type n, iterator i) noexcept { return i += n; }
        friend iterator operator-(iterator i, difference_type n) noexcept { return i -= n; }
        friend difference_type operator-(const iterator& a, const iterator& b) noexcept {
            return static_cast<difference_type>(a.idx_) - static_cast<difference_type>(b.idx_);
        }
        friend bool operator==(const iterator& a, const iterator& b) noexcept { return a.idx_ == b.idx_; }
        friend std::strong_ordering operator<=>(const iterator& a, const iterator& b) noexcept {
            return a.idx_ <=> b.idx_;
        }
    };

    DTColumn() noexcept = default;

    static DTColumn var(LWMemHolder* holder, const uint32_t* offsets, const void* data, size_t size) noexcept {
        DTColumn c;
        c.holder_ = detail::HolderRef(holder);
        c.kind_ = ColumnKind::var;
        c.offsets_ = offsets;
        c.data_ = data;
        c.size_ = size;
        return c;
    }

    static DTColumn views(LWMemHolder* holder, const ViewT* views, size_t size) noexcept {
        DTColumn c;
        c.holder_ = detail::HolderRef(holder);
        c.kind_ = ColumnKind::views;
        c.data_ = views;
        c.size_ = size;
        return c;
    }

    ColumnKind kind() const noexcept { return kind_; }

    // fn(VarColumn<DT>) or fn(DTSpan<DT>), by the encoding.
    template <typename Fn>
    decltype(auto) visit(Fn&& fn) const
    {
        if (kind_ == ColumnKind::var) {
            return std::forward<Fn>(fn)(as_var());
        }
        return std::forward<Fn>(fn)(as_views());
    }

    DTRef<DT> operator[](size_t i) const noexcept MEMORIA_LIFETIMEBOUND
    {
        if (kind_ == ColumnKind::var) {
            const uint32_t* o = offsets_ + i;
            using DataSpan = std::tuple_element_t<0, DTTDataDimensionsTuple<DT>>;
            using Atom = typename DataSpan::element_type;
            const auto* d = static_cast<const std::byte*>(data_);
            return make_dt_ref<DT>(holder_.get(), DataTypeTraits<DT>::make_view(std::make_tuple(
                DataSpan(reinterpret_cast<Atom*>(d + o[0]), (o[1] - o[0]) / sizeof(Atom)))));
        }
        return make_dt_ref<DT>(holder_.get(), static_cast<const ViewT*>(data_)[i]);
    }

    iterator begin() const noexcept MEMORIA_LIFETIMEBOUND { return iterator(this, 0); }
    iterator end() const noexcept MEMORIA_LIFETIMEBOUND { return iterator(this, size_); }

    size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }

    LWMemHolder* holder() const noexcept { return holder_.get(); }

    DTColumn subspan(size_t start, size_t count = std::dynamic_extent) const noexcept
    {
        const size_t from = start < size_ ? start : size_;
        const size_t n = count < size_ - from ? count : size_ - from;
        DTColumn c = *this;
        c.size_ = n;
        if (kind_ == ColumnKind::var) {
            c.offsets_ = offsets_ + from;
        }
        else {
            c.data_ = static_cast<const ViewT*>(data_) + from;
        }
        return c;
    }

    DTColumn first(size_t count) const noexcept {
        return subspan(0, count);
    }

    DTColumn last(size_t count) const noexcept {
        return subspan(count < size_ ? size_ - count : 0);
    }
};

namespace detail {

template <typename DT, bool Fixed = FixedSizeDataType<DT>>
struct DTColumnS: std::type_identity<DTSpan<DT>> {};

template <typename DT>
struct DTColumnS<DT, false>: std::type_identity<DTColumn<DT>> {};

}

// A leaf's column of DT as it is packed: of a fixed-size datatype, a span of
// its values; of a variable-size one, a DTColumn (offsets and data).
template <typename DT>
using DTColumnT = typename detail::DTColumnS<DT>::type;

}
