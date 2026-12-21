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

// C++ values as values of datatypes (docs/ctr-api-design.md, section 4).
//
//   DTConvert<DT, T>          how a T becomes a view of DT, if it can: by
//                             the view's kind (an integer, a real, a string);
//                             `lossless` when every T does;
//   ValueFor<T, DT, Profile>  the API of `Profile` takes a T where a value of
//                             DT is wanted: a view, a ref or a value of DT; a
//                             type other than a number that converts to the
//                             view; a type the profile binds to DT
//                             (profiles/bindings.hpp) whose conversion is
//                             lossless;
//   dt_input<DT, Profile>(x)  the view of such an x, valid while x lives;
//   dt_cast<DT>(x)            the view of a T whose conversion may lose:
//                             Expected, INVALID_ARGUMENT when it would.
//
// Laws: for ValueFor<T, DT, Profile>, dt_input<DT, Profile>(x) is the value
// x is (a number of the same value, a string of the same bytes); where
// DTConvert<DT, T> exists, dt_cast<DT>(x) has a value exactly when the view
// equals x, and that view.

#include <memoria/core/datatypes/dt_values.hpp>
#include <memoria/core/error.hpp>
#include <memoria/profiles/bindings.hpp>

#include <concepts>
#include <limits>
#include <meta>
#include <string_view>
#include <type_traits>
#include <utility>

// The message of the deleted overloads that catch a type ValueFor rejects.
#define MEMORIA_NOT_A_VALUE_FOR \
    "the API profile does not take this type as a value of the datatype: it is not a view, a ref or a value " \
    "of it, and the profile has no binding of it, or its conversion may lose (dt_cast<DT>(x) converts with a check); " \
    "see memoria/api/common/dt_input.hpp"

namespace memoria {

namespace detail {

// An integer that is a number: not bool, not a character type. signed char
// and unsigned char are int8_t and uint8_t, numbers; char is a character.
template <typename T>
concept PlainInteger = std::integral<T> && !std::same_as<T, bool> && !std::same_as<T, char> &&
    !std::same_as<T, wchar_t> && !std::same_as<T, char8_t> && !std::same_as<T, char16_t> && !std::same_as<T, char32_t>;

template <typename DT>
inline constexpr std::string_view dt_name = std::define_static_string(std::meta::display_string_of(^^DT));

template <typename T>
concept StringLike = !std::same_as<T, std::nullptr_t> && std::convertible_to<const T&, std::string_view>;

}

// No conversion.
template <typename DT, typename T>
struct DTConvert {};

// Integers to a datatype whose view is an integer.
template <typename DT, typename T>
    requires detail::PlainInteger<DTViewT<DT>> && detail::PlainInteger<T>
struct DTConvert<DT, T> {
    using View = DTViewT<DT>;

    static constexpr bool lossless =
        std::in_range<View>(std::numeric_limits<T>::min()) && std::in_range<View>(std::numeric_limits<T>::max());

    static constexpr View convert(T v) noexcept requires lossless {
        return static_cast<View>(v);
    }

    static constexpr Expected<View> checked(T v)
    {
        if (!std::in_range<View>(v)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{} is out of the range of {}", v, detail::dt_name<DT>);
        }
        return static_cast<View>(v);
    }
};

// Reals to a datatype whose view is a real.
template <typename DT, typename T>
    requires std::floating_point<DTViewT<DT>> && std::floating_point<T>
struct DTConvert<DT, T> {
    using View = DTViewT<DT>;
    using VL = std::numeric_limits<View>;
    using TL = std::numeric_limits<T>;

    static constexpr bool lossless =
        TL::digits <= VL::digits && TL::max_exponent <= VL::max_exponent && TL::min_exponent >= VL::min_exponent;

    static constexpr View convert(T v) noexcept requires lossless {
        return static_cast<View>(v);
    }

    // A NaN converts to a NaN; any other value only to itself.
    static constexpr Expected<View> checked(T v)
    {
        const View r = static_cast<View>(v);
        if (v == v && static_cast<T>(r) != v) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{} is not a value of {}", v, detail::dt_name<DT>);
        }
        return r;
    }
};

// Strings to a datatype whose view is a string view.
template <typename DT, typename T>
    requires std::constructible_from<DTViewT<DT>, std::string_view> &&
             std::derived_from<DTViewT<DT>, std::string_view> && detail::StringLike<T>
struct DTConvert<DT, T> {
    using View = DTViewT<DT>;

    static constexpr bool lossless = true;

    static constexpr View convert(const T& v) noexcept {
        return View(std::string_view(v));
    }

    static constexpr Expected<View> checked(const T& v) noexcept {
        return convert(v);
    }
};

namespace detail {

template <typename DT, typename T>
concept DTConvertible = requires(const T& v) {
    { DTConvert<DT, T>::checked(v) } -> std::same_as<Expected<DTViewT<DT>>>;
};

template <typename DT, typename T>
concept DTLossless = DTConvertible<DT, T> && DTConvert<DT, T>::lossless;

// A view, a ref, a value of DT: a number only of the view's type itself (an
// int converts to an int64_t view, but that is a conversion of a number,
// which a binding decides), anything else that converts to the view.
// nullptr is no value, though it converts to a string view's const char*.
template <typename T, typename DT>
concept OwnKindOf = !std::same_as<T, std::nullptr_t> && (std::is_arithmetic_v<T>
    ? std::same_as<T, DTViewT<DT>>
    : DTViewable<T, DT>);

}

template <typename T, typename DT, typename ApiProfile>
concept ValueFor = DataType<DT> && (
    detail::OwnKindOf<std::remove_cvref_t<T>, DT> || (
        profiles::api_binds<ApiProfile, std::remove_cvref_t<T>, DT> &&
        detail::DTLossless<DT, std::decay_t<T>>
    )
);

template <typename DT, typename ApiProfile, typename T>
    requires ValueFor<T, DT, ApiProfile>
constexpr DTViewT<DT> dt_input(const T& x MEMORIA_LIFETIMEBOUND) noexcept
{
    if constexpr (detail::OwnKindOf<std::remove_cvref_t<T>, DT>) {
        return dt_view<DT>(x);
    }
    else {
        return DTConvert<DT, std::decay_t<T>>::convert(x);
    }
}

template <typename DT, typename T>
    requires detail::DTConvertible<DT, std::decay_t<T>>
constexpr Expected<DTViewT<DT>> dt_cast(const T& x MEMORIA_LIFETIMEBOUND)
{
    return DTConvert<DT, std::decay_t<T>>::checked(x);
}

}
