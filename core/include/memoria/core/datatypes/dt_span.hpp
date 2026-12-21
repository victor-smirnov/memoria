
// Copyright 2022-2026 Victor Smirnov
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

// DTSpan<DT>: values of a datatype in memory a holder keeps alive (a
// container's leaf), as views, with the holder (docs/ctr-api-design.md,
// section 3).
//
// It is a std::ranges::view (O(1) copies: a reference count) and a
// random_access_range and sized_range. Of a fixed-size DT it is a
// contiguous_range of the values (its iterator is a pointer); of a
// variable-size DT its reference is DTRef<DT> (a HeldView: an element taken
// out of the span keeps the memory alive) and its value type DTValue<DT>.
// It is not a borrowed range: its elements are valid while it lives.

#include <memoria/core/datatypes/dt_values.hpp>
#include <memoria/core/tools/span.hpp>

#include <compare>
#include <cstddef>
#include <iterator>
#include <ranges>

namespace memoria {

template <typename DT>
class DTSpanIterator {
    using ViewT = DTViewT<DT>;

    LWMemHolder* holder_{};
    const ViewT* ptr_{};

public:
    using iterator_concept = std::random_access_iterator_tag;
    using value_type       = DTValue<DT>;
    using difference_type  = std::ptrdiff_t;
    using reference        = DTRef<DT>;

    constexpr DTSpanIterator() noexcept = default;
    constexpr DTSpanIterator(LWMemHolder* holder, const ViewT* ptr) noexcept: holder_(holder), ptr_(ptr) {}

    reference operator*() const noexcept {
        return make_dt_ref<DT>(holder_, *ptr_);
    }

    reference operator[](difference_type n) const noexcept {
        return make_dt_ref<DT>(holder_, ptr_[n]);
    }

    constexpr DTSpanIterator& operator++() noexcept { ++ptr_; return *this; }
    constexpr DTSpanIterator operator++(int) noexcept { auto tmp = *this; ++ptr_; return tmp; }
    constexpr DTSpanIterator& operator--() noexcept { --ptr_; return *this; }
    constexpr DTSpanIterator operator--(int) noexcept { auto tmp = *this; --ptr_; return tmp; }

    constexpr DTSpanIterator& operator+=(difference_type n) noexcept { ptr_ += n; return *this; }
    constexpr DTSpanIterator& operator-=(difference_type n) noexcept { ptr_ -= n; return *this; }

    friend constexpr DTSpanIterator operator+(DTSpanIterator i, difference_type n) noexcept { return i += n; }
    friend constexpr DTSpanIterator operator+(difference_type n, DTSpanIterator i) noexcept { return i += n; }
    friend constexpr DTSpanIterator operator-(DTSpanIterator i, difference_type n) noexcept { return i -= n; }
    friend constexpr difference_type operator-(const DTSpanIterator& a, const DTSpanIterator& b) noexcept {
        return a.ptr_ - b.ptr_;
    }

    friend constexpr bool operator==(const DTSpanIterator& a, const DTSpanIterator& b) noexcept {
        return a.ptr_ == b.ptr_;
    }

    friend constexpr std::strong_ordering operator<=>(const DTSpanIterator& a, const DTSpanIterator& b) noexcept {
        return a.ptr_ <=> b.ptr_;
    }
};

template <typename DT>
class DTSpan: public std::ranges::view_interface<DTSpan<DT>> {
    using ViewT = DTViewT<DT>;

    LWMemHolder* holder_{};
    Span<const ViewT> span_{};

public:
    using datatype = DT;
    using iterator = std::conditional_t<FixedSizeDataType<DT>, const ViewT*, DTSpanIterator<DT>>;

    DTSpan() noexcept = default;

    // Views of memory `holder` keeps alive; with no holder, the caller keeps
    // it alive.
    DTSpan(LWMemHolder* holder, Span<const ViewT> span) noexcept:
        holder_(holder), span_(span)
    {
        if (holder_) {
            holder_->ref_copy();
        }
    }

    DTSpan(const DTSpan& other) noexcept:
        holder_(other.holder_), span_(other.span_)
    {
        if (holder_) {
            holder_->ref_copy();
        }
    }

    DTSpan(DTSpan&& other) noexcept:
        holder_(std::exchange(other.holder_, nullptr)), span_(std::exchange(other.span_, {}))
    {}

    ~DTSpan() noexcept {
        if (holder_) {
            holder_->unref();
        }
    }

    DTSpan& operator=(const DTSpan& other) noexcept {
        DTSpan tmp(other);
        swap(*this, tmp);
        return *this;
    }

    DTSpan& operator=(DTSpan&& other) noexcept {
        DTSpan tmp(std::move(other));
        swap(*this, tmp);
        return *this;
    }

    friend void swap(DTSpan& a, DTSpan& b) noexcept {
        std::swap(a.holder_, b.holder_);
        std::swap(a.span_, b.span_);
    }

    iterator begin() const noexcept MEMORIA_LIFETIMEBOUND {
        if constexpr (FixedSizeDataType<DT>) {
            return span_.data();
        }
        else {
            return iterator(holder_, span_.data());
        }
    }

    iterator end() const noexcept MEMORIA_LIFETIMEBOUND {
        if constexpr (FixedSizeDataType<DT>) {
            return span_.data() + span_.size();
        }
        else {
            return iterator(holder_, span_.data() + span_.size());
        }
    }

    size_t size() const noexcept {
        return span_.size();
    }

    // Its own: view_interface's two (of a forward and of a sized range)
    // are both viable.
    bool empty() const noexcept {
        return span_.empty();
    }

    // The views as they are stored, valid while the span lives.
    Span<const ViewT> storage() const noexcept MEMORIA_LIFETIMEBOUND {
        return span_;
    }

    LWMemHolder* holder() const noexcept {
        return holder_;
    }

    // The elements [start, start + count), clamped to the span.
    DTSpan subspan(size_t start, size_t count = std::dynamic_extent) const noexcept
    {
        const size_t from = start < span_.size() ? start : span_.size();
        const size_t n = count < span_.size() - from ? count : span_.size() - from;
        return DTSpan(holder_, span_.subspan(from, n));
    }

    DTSpan first(size_t count) const noexcept {
        return subspan(0, count);
    }

    DTSpan last(size_t count) const noexcept {
        return subspan(count < span_.size() ? span_.size() - count : 0);
    }
};

}
