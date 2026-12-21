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

// The value model of datatypes (docs/ctr-api-design.md, section 3).
//
// A datatype DT has three kinds of values, as std::string_view and
// std::string are two:
//
//   DTViewT<DT>   a view: points into memory it does not own (U8StringView,
//                 WritKeyView); of a fixed-size DT, the value itself (int64_t,
//                 UID256);
//   DTRef<DT>     a view that keeps its memory alive: a counted reference to
//                 the block it points into (LWMemHolder), which it borrows
//                 (MEMORIA_PKD_CHECKS). What containers hand out. Of a
//                 variable-size DT a HeldView<DT>, which is a view (it derives
//                 from it, as a std::string converts to a std::string_view:
//                 the view of a ref is valid while the ref lives); of a
//                 fixed-size DT the value;
//   DTValue<DT>   a value that owns its data: DataTypeTraits<DT>::ValueType
//                 where the datatype names one (Varchar: std::string),
//                 otherwise DTOwned<DT>; of a fixed-size DT the value.
//
// Laws, for every DT (tests/unit/dt_laws_test.cpp checks them):
//
//  1. DTValue<DT> is std::regular; std::totally_ordered where views are
//     ordered; hashed by std::hash.
//  2. Round trip: DTValue<DT>(dt_view<DT>(v)) == v, dt_view<DT>(DTValue<DT>(x)) == x.
//  3. == and <=> between any two kinds agree with those of their views.
//  4. DTHash<DT>{}(x) is the same for every kind of equal values; DTHash and
//     DTEqual are transparent: an unordered container of DTValue<DT> is
//     searched with views and refs.
//  5. std::common_reference_t<DTRef<DT>, DTValue<DT>&> is DTValue<DT>: a range
//     of refs goes to algorithms with values (ranges::to<std::vector>).
//  6. fmt::formatter for every kind; equal values print the same text.

#include <memoria/core/memory/shared_ptr.hpp>
#include <memoria/core/strings/format.hpp>

#include <compare>
#include <concepts>
#include <format>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__clang__) && __has_cpp_attribute(clang::lifetimebound)
#define MEMORIA_LIFETIMEBOUND [[clang::lifetimebound]]
#else
#define MEMORIA_LIFETIMEBOUND
#endif

namespace memoria {

template <typename T> struct DataTypeTraits;
struct FixedSizeDataTypeTag;

// ---------------------------------------------------------------------------
// Datatypes

template <typename DT>
concept DataType = DataTypeTraits<DT>::isDataType;

template <typename DT>
concept FixedSizeDataType = DataType<DT> &&
    std::is_same_v<typename DataTypeTraits<DT>::DatumSelector, FixedSizeDataTypeTag>;

template <typename DT>
concept VariableSizeDataType = DataType<DT> && !FixedSizeDataType<DT>;

template <typename DT>
using DTViewT = typename DataTypeTraits<DT>::ViewType;

// ---------------------------------------------------------------------------
// The value type of a datatype.

template <typename DT> class HeldView;
template <typename DT> class DTOwned;

namespace detail {

template <typename DT>
struct DTValueS: std::type_identity<DTOwned<DT>> {};

template <typename DT>
    requires FixedSizeDataType<DT>
struct DTValueS<DT>: std::type_identity<DTViewT<DT>> {};

template <typename DT>
    requires (!FixedSizeDataType<DT>) && requires { typename DataTypeTraits<DT>::ValueType; }
struct DTValueS<DT>: std::type_identity<typename DataTypeTraits<DT>::ValueType> {};

}

template <typename DT>
using DTValue = typename detail::DTValueS<DT>::type;

// ---------------------------------------------------------------------------
// HeldView<DT>: a view of a variable-size DT and a counted reference to the
// memory it points into.

template <typename DT>
class HeldView: public DTViewT<DT> {
    using ViewT = DTViewT<DT>;

    LWMemHolder* holder_{};

public:
    using datatype  = DT;
    using view_type = ViewT;

    HeldView() noexcept = default;

    // The view and the holder of its memory, or none (the caller keeps the
    // memory alive).
    HeldView(LWMemHolder* holder, const ViewT& view) noexcept:
        ViewT(view), holder_(holder)
    {
        if (holder_) {
            holder_->ref_copy();
        }
    }

    HeldView(const HeldView& other) noexcept:
        ViewT(other), holder_(other.holder_)
    {
        if (holder_) {
            holder_->ref_copy();
        }
    }

    HeldView(HeldView&& other) noexcept:
        ViewT(other), holder_(std::exchange(other.holder_, nullptr))
    {}

    ~HeldView() noexcept {
        if (holder_) {
            holder_->unref();
        }
    }

    HeldView& operator=(const HeldView& other) noexcept {
        HeldView tmp(other);
        swap(*this, tmp);
        return *this;
    }

    HeldView& operator=(HeldView&& other) noexcept {
        HeldView tmp(std::move(other));
        swap(*this, tmp);
        return *this;
    }

    friend void swap(HeldView& a, HeldView& b) noexcept {
        std::swap(static_cast<ViewT&>(a), static_cast<ViewT&>(b));
        std::swap(a.holder_, b.holder_);
    }

    // The view: valid while this ref lives.
    const ViewT& view() const & noexcept MEMORIA_LIFETIMEBOUND {
        return *this;
    }

    // Holds memory: false for a ref of memory its user keeps alive.
    bool holds() const noexcept {
        return holder_ != nullptr;
    }

    LWMemHolder* holder() const noexcept {
        return holder_;
    }

    void reset() noexcept {
        HeldView tmp;
        swap(*this, tmp);
    }

    // A copy of the value: implicit, as the reference of a range of refs
    // must convert to the range's value type (law 5).
    template <typename V>
        requires std::same_as<V, DTValue<DT>>
    operator V() const {
        return V(view());
    }

    friend bool operator==(const HeldView& a, const HeldView& b)
        noexcept(noexcept(std::declval<const ViewT&>() == std::declval<const ViewT&>()))
    {
        return a.view() == b.view();
    }

    friend auto operator<=>(const HeldView& a, const HeldView& b)
        requires std::three_way_comparable<ViewT>
    {
        return a.view() <=> b.view();
    }
};

// ---------------------------------------------------------------------------
// DTOwned<DT>: a value of a variable-size DT that owns its data, for
// datatypes that do not name a value type.

template <typename DT>
class DTOwned {
    using Traits   = DataTypeTraits<DT>;
    using ViewT    = DTViewT<DT>;
    using DataSpan = std::tuple_element_t<0, typename Traits::DataDimensionsTuple>;
    using AtomT    = std::remove_const_t<typename DataSpan::value_type>;

    static_assert(std::tuple_size_v<typename Traits::DataDimensionsTuple> == 1,
                  "DTOwned: a variable-size datatype of one data dimension");

    std::vector<AtomT> data_;

public:
    using datatype  = DT;
    using view_type = ViewT;

    DTOwned() = default;

    // Implicit, as std::string from a std::string: a ref or a view converts
    // to the value (law 5).
    DTOwned(const ViewT& view) {
        auto span = std::get<0>(Traits::describe_data(view));
        data_.assign(span.data(), span.data() + span.size());
    }

    ViewT view() const & noexcept MEMORIA_LIFETIMEBOUND {
        return Traits::make_view(std::make_tuple(DataSpan(data_.data(), data_.size())));
    }

    operator ViewT() const & noexcept MEMORIA_LIFETIMEBOUND {
        return view();
    }

    friend bool operator==(const DTOwned& a, const DTOwned& b) {
        return a.view() == b.view();
    }

    friend bool operator==(const DTOwned& a, const ViewT& b) {
        return a.view() == b;
    }

    friend auto operator<=>(const DTOwned& a, const DTOwned& b)
        requires std::three_way_comparable<ViewT>
    {
        return a.view() <=> b.view();
    }

    friend auto operator<=>(const DTOwned& a, const ViewT& b)
        requires std::three_way_comparable<ViewT>
    {
        return a.view() <=> b;
    }
};

// ---------------------------------------------------------------------------
// The three kinds.

namespace detail {

template <typename DT>
struct DTRefS: std::type_identity<HeldView<DT>> {};

template <typename DT>
    requires FixedSizeDataType<DT>
struct DTRefS<DT>: std::type_identity<DTViewT<DT>> {};

}

template <typename DT>
using DTRef = typename detail::DTRefS<DT>::type;


// The ref of a view of memory `holder` keeps alive (a container's leaf).
template <typename DT>
DTRef<DT> make_dt_ref(LWMemHolder* holder, const DTViewT<DT>& view) noexcept
{
    if constexpr (FixedSizeDataType<DT>) {
        (void)holder;
        return view;
    }
    else {
        return HeldView<DT>(holder, view);
    }
}

// Something of which a view of DT can be taken: a view, a ref, a value, or a
// type that converts to the view (std::string to U8StringView).
template <typename X, typename DT>
concept DTViewable = std::is_base_of_v<DTViewT<DT>, X> || std::convertible_to<const X&, DTViewT<DT>>;

// The view of a view, a ref or a value; valid while `x` lives.
template <typename DT, DTViewable<DT> X>
DTViewT<DT> dt_view(const X& x MEMORIA_LIFETIMEBOUND) noexcept(std::is_nothrow_convertible_v<const X&, DTViewT<DT>>)
{
    if constexpr (std::is_base_of_v<DTViewT<DT>, X>) {
        // A ref: its view is its base. A cast of the value would choose
        // among the view's constructors (U8StringView: of a string_view, of
        // a std::string, its copy), and there is no best one.
        return static_cast<const DTViewT<DT>&>(x);
    }
    else {
        DTViewT<DT> view = x;
        return view;
    }
}

// The value of a view, a ref or a value: a copy that owns its data.
template <typename DT, DTViewable<DT> X>
DTValue<DT> dt_value(const X& x)
{
    return DTValue<DT>(dt_view<DT>(x));
}

// ---------------------------------------------------------------------------
// Hashing and comparison, transparent (law 4).

template <typename DT>
struct DTHash {
    using is_transparent = void;

    template <DTViewable<DT> X>
    size_t operator()(const X& x) const noexcept {
        return std::hash<DTViewT<DT>>{}(dt_view<DT>(x));
    }
};

template <typename DT>
struct DTEqual {
    using is_transparent = void;

    template <DTViewable<DT> X, DTViewable<DT> Y>
    bool operator()(const X& x, const Y& y) const {
        return dt_view<DT>(x) == dt_view<DT>(y);
    }
};

template <typename DT>
struct DTLess {
    using is_transparent = void;

    template <DTViewable<DT> X, DTViewable<DT> Y>
    bool operator()(const X& x, const Y& y) const {
        return dt_view<DT>(x) < dt_view<DT>(y);
    }
};

}

// ---------------------------------------------------------------------------
// std::hash of refs and owned values: the hash of their view.

template <typename DT>
struct std::hash<memoria::HeldView<DT>> {
    size_t operator()(const memoria::HeldView<DT>& x) const noexcept {
        return std::hash<memoria::DTViewT<DT>>{}(x.view());
    }
};

template <typename DT>
struct std::hash<memoria::DTOwned<DT>> {
    size_t operator()(const memoria::DTOwned<DT>& x) const noexcept {
        return std::hash<memoria::DTViewT<DT>>{}(x.view());
    }
};

// ---------------------------------------------------------------------------
// Common references (law 5): of a ref and a value, the value.

template <typename DT, typename V, template <typename> class TQ, template <typename> class UQ>
    requires std::same_as<V, memoria::DTValue<DT>>
struct std::basic_common_reference<memoria::HeldView<DT>, V, TQ, UQ> {
    using type = V;
};

template <typename DT, typename V, template <typename> class TQ, template <typename> class UQ>
    requires std::same_as<V, memoria::DTValue<DT>>
struct std::basic_common_reference<V, memoria::HeldView<DT>, TQ, UQ> {
    using type = V;
};

// Of a view and an owned value, the view: as of a std::string_view and a
// std::string (both convert to each other, and the conditional operator
// cannot choose).
template <typename DT, typename V, template <typename> class TQ, template <typename> class UQ>
    requires std::same_as<V, memoria::DTViewT<DT>>
struct std::basic_common_reference<memoria::DTOwned<DT>, V, TQ, UQ> {
    using type = V;
};

template <typename DT, typename V, template <typename> class TQ, template <typename> class UQ>
    requires std::same_as<V, memoria::DTViewT<DT>>
struct std::basic_common_reference<V, memoria::DTOwned<DT>, TQ, UQ> {
    using type = V;
};

// ---------------------------------------------------------------------------
// Formatting (law 6): as the view.

template <typename DT>
struct fmt::formatter<memoria::HeldView<DT>>: fmt::formatter<std::string_view> {
    template <typename FormatContext>
    auto format(const memoria::HeldView<DT>& x, FormatContext& ctx) const {
        return fmt::formatter<std::string_view>::format(fmt::format("{}", x.view()), ctx);
    }
};

template <typename DT>
struct fmt::formatter<memoria::DTOwned<DT>>: fmt::formatter<std::string_view> {
    template <typename FormatContext>
    auto format(const memoria::DTOwned<DT>& x, FormatContext& ctx) const {
        return fmt::formatter<std::string_view>::format(fmt::format("{}", x.view()), ctx);
    }
};

template <typename DT>
struct std::formatter<memoria::HeldView<DT>>: std::formatter<std::string_view> {
    auto format(const memoria::HeldView<DT>& x, std::format_context& ctx) const {
        return std::formatter<std::string_view>::format(fmt::format("{}", x.view()), ctx);
    }
};

template <typename DT>
struct std::formatter<memoria::DTOwned<DT>>: std::formatter<std::string_view> {
    auto format(const memoria::DTOwned<DT>& x, std::format_context& ctx) const {
        return std::formatter<std::string_view>::format(fmt::format("{}", x.view()), ctx);
    }
};
