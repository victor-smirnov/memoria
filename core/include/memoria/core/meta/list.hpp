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

// Operations on TypeList and ValueList (core/types.hpp), for code that keeps
// types in lists rather than in packs: the B-tree factory and the packed
// structs. Where a pack is at hand, the standard tools are used instead
// (pack indexing, std::conditional_t, std::type_identity, fold expressions).
//
// The operations are pack expansions; only concat and concat_values recurse,
// once per argument list, and as_tuple once per nesting level. Each error is
// one static_assert with a message computed by meta::message that names the
// operation and the numbers, and the failed assertion is the only error of
// the compile. tests/unit/meta_test.cpp checks the results and
// tests/unit/meta_errors.cpp the messages.
//
//   size<L>                   number of elements of a TypeList, std::tuple or ValueList
//   at<I, L>                  the type at index I (TypeList, std::tuple)
//   value_at<I, L>            the value at index I (ValueList)
//   concat<Xs...>             a TypeList of the elements of the TypeLists among Xs and
//                             of the other Xs themselves, in order
//   concat_values<Xs...>      the same for ValueLists and ConstValues of one value type
//   take<N, L>, drop<N, L>    the first N elements; all but the first N
//   sublist<L, From, To>      elements [From, To)
//   replace<L, T, I>          L with the element at I replaced by T
//   pick<L, IntList<I...>>    TypeList<at<I, L>...>
//   transform<F, L>           TypeList<F<T>...> for L = TypeList<T...>
//   to_tuple<L>               std::tuple of L's elements
//   as_tuple<L>               the same, recursively for nested TypeLists; a non-list stays

#include <memoria/core/types.hpp>
#include <memoria/core/meta/message.hpp>

#include <cstddef>
#include <tuple>
#include <type_traits>
#include <utility>

namespace memoria::meta {

namespace detail {

template <typename T>
inline constexpr bool always_false = false;

template <typename L>
struct SizeH {
    static_assert(always_false<L>, "meta::size: the argument is not a TypeList, std::tuple or ValueList");
    static constexpr size_t value = 0;
};

template <typename... Ts>
struct SizeH<TypeList<Ts...>>: std::integral_constant<size_t, sizeof...(Ts)> {};

template <typename... Ts>
struct SizeH<std::tuple<Ts...>>: std::integral_constant<size_t, sizeof...(Ts)> {};

template <typename T, T... Vs>
struct SizeH<ValueList<T, Vs...>>: std::integral_constant<size_t, sizeof...(Vs)> {};

constexpr Message index_message(std::string_view op, size_t idx, size_t size) {
    return message("meta::", op, ": index ", idx, " is out of range for a list of ", size, " elements");
}

constexpr Message count_message(std::string_view op, size_t count, size_t size) {
    return message("meta::", op, ": ", count, " elements asked from a list of ", size, " elements");
}

// Index checks that stop at the first error: the selection below sees an
// index in range.
template <size_t I, size_t Size, const char* Op>
constexpr size_t checked_index()
{
    static_assert(I < Size, index_message(Op, I, Size));
    return I < Size ? I : 0;
}

inline constexpr char op_at[]       = "at";
inline constexpr char op_value_at[] = "value_at";

template <size_t I, typename L>
struct AtH {
    static_assert(always_false<L>, "meta::at: the argument is not a TypeList or std::tuple");
    using type = void;
};

template <size_t I, typename... Ts>
struct AtH<I, TypeList<Ts...>> {
    using type = Ts...[checked_index<I, sizeof...(Ts), op_at>()];
};

template <size_t I, typename... Ts>
struct AtH<I, std::tuple<Ts...>> {
    using type = Ts...[checked_index<I, sizeof...(Ts), op_at>()];
};

template <size_t I, typename L>
struct ValueAtH {
    static_assert(always_false<L>, "meta::value_at: the argument is not a ValueList");
    static constexpr int value = 0;
};

template <size_t I, typename T, T... Vs>
struct ValueAtH<I, ValueList<T, Vs...>> {
    static constexpr T value = Vs...[checked_index<I, sizeof...(Vs), op_value_at>()];
};


template <typename T>
struct AsListH {
    using type = TypeList<T>;
};

template <typename... Ts>
struct AsListH<TypeList<Ts...>> {
    using type = TypeList<Ts...>;
};

template <typename... Ls>
struct JoinH;

template <>
struct JoinH<> {
    using type = TypeList<>;
};

template <typename... Ts>
struct JoinH<TypeList<Ts...>> {
    using type = TypeList<Ts...>;
};

template <typename... As, typename... Bs, typename... Ls>
struct JoinH<TypeList<As...>, TypeList<Bs...>, Ls...> {
    using type = typename JoinH<TypeList<As..., Bs...>, Ls...>::type;
};


template <typename X>
struct AsValueListH {
    static_assert(always_false<X>, "meta::concat_values: an argument is not a ValueList or ConstValue");
    using type = ValueList<int>;
};

template <typename T, T... Vs>
struct AsValueListH<ValueList<T, Vs...>> {
    using type = ValueList<T, Vs...>;
};

template <typename T, T V>
struct AsValueListH<ConstValue<T, V>> {
    using type = ValueList<T, V>;
};

template <typename... Ls>
struct JoinValuesH;

template <typename T, T... As>
struct JoinValuesH<ValueList<T, As...>> {
    using type = ValueList<T, As...>;
};

template <typename T, T... As, T... Bs, typename... Ls>
struct JoinValuesH<ValueList<T, As...>, ValueList<T, Bs...>, Ls...> {
    using type = typename JoinValuesH<ValueList<T, As..., Bs...>, Ls...>::type;
};


template <typename L, size_t From, typename Seq>
struct SliceH;

template <typename... Ts, size_t From, size_t... I>
struct SliceH<TypeList<Ts...>, From, std::index_sequence<I...>> {
    using type = TypeList<Ts...[From + I]...>;
};

template <typename L>
struct SliceArgH {
    static_assert(always_false<L>, "meta::take, meta::drop, meta::sublist: the argument is not a TypeList");
    static constexpr bool is_list = false;
    static constexpr size_t size = 0;
    using list = TypeList<>;
};

template <typename... Ts>
struct SliceArgH<TypeList<Ts...>> {
    static constexpr bool is_list = true;
    static constexpr size_t size = sizeof...(Ts);
    using list = TypeList<Ts...>;
};

template <size_t N, typename L>
struct TakeH {
    using Arg = SliceArgH<L>;
    static constexpr size_t size = Arg::size;
    static_assert(!Arg::is_list || N <= size, count_message("take", N, size));
    using type = typename SliceH<typename Arg::list, 0, std::make_index_sequence<N <= size ? N : 0>>::type;
};

template <size_t N, typename L>
struct DropH {
    using Arg = SliceArgH<L>;
    static constexpr size_t size = Arg::size;
    static_assert(!Arg::is_list || N <= size, count_message("drop", N, size));
    using type = typename SliceH<typename Arg::list, N <= size ? N : 0, std::make_index_sequence<N <= size ? size - N : 0>>::type;
};

template <typename L, size_t From, size_t To>
struct SublistH {
    using Arg = SliceArgH<L>;
    static constexpr size_t size = Arg::size;
    static_assert(!Arg::is_list || (From <= To && To <= size),
                  message("meta::sublist: elements [", From, ", ", To, ") asked from a list of ", size, " elements"));

    static constexpr bool ok = From <= To && To <= size;
    using type = typename SliceH<typename Arg::list, ok ? From : 0, std::make_index_sequence<ok ? To - From : 0>>::type;
};


template <typename L, typename T, size_t I, typename Seq>
struct ReplaceH;

template <typename... Ts, typename T, size_t I, size_t... J>
struct ReplaceH<TypeList<Ts...>, T, I, std::index_sequence<J...>> {
    static_assert(I < sizeof...(Ts), index_message("replace", I, sizeof...(Ts)));
    using type = TypeList<std::conditional_t<J == I, T, Ts...[J]>...>;
};


template <typename L, typename Indices>
struct PickH;

template <typename L, typename IdxT, IdxT... I>
struct PickH<L, ValueList<IdxT, I...>> {
    using type = TypeList<typename AtH<static_cast<size_t>(I), L>::type...>;
};


template <template <typename> class F, typename L>
struct TransformH {
    static_assert(always_false<L>, "meta::transform: the argument is not a TypeList");
    using type = TypeList<>;
};

template <template <typename> class F, typename... Ts>
struct TransformH<F, TypeList<Ts...>> {
    using type = TypeList<F<Ts>...>;
};


template <typename L>
struct ToTupleH {
    static_assert(always_false<L>, "meta::to_tuple: the argument is not a TypeList or std::tuple");
    using type = std::tuple<>;
};

template <typename... Ts>
struct ToTupleH<TypeList<Ts...>> {
    using type = std::tuple<Ts...>;
};

template <typename... Ts>
struct ToTupleH<std::tuple<Ts...>> {
    using type = std::tuple<Ts...>;
};


template <typename T>
struct AsTupleH {
    using type = T;
};

template <typename... Ts>
struct AsTupleH<TypeList<Ts...>> {
    using type = std::tuple<typename AsTupleH<Ts>::type...>;
};

}

template <typename L>
inline constexpr size_t size = detail::SizeH<L>::value;

template <size_t I, typename L>
using at = typename detail::AtH<I, L>::type;

template <size_t I, typename L>
inline constexpr auto value_at = detail::ValueAtH<I, L>::value;

template <typename... Xs>
using concat = typename detail::JoinH<typename detail::AsListH<Xs>::type...>::type;

template <typename... Xs>
using concat_values = typename detail::JoinValuesH<typename detail::AsValueListH<Xs>::type...>::type;

template <size_t N, typename L>
using take = typename detail::TakeH<N, L>::type;

template <size_t N, typename L>
using drop = typename detail::DropH<N, L>::type;

template <typename L, size_t From, size_t To>
using sublist = typename detail::SublistH<L, From, To>::type;

template <typename L, typename T, size_t I>
using replace = typename detail::ReplaceH<L, T, I, std::make_index_sequence<size<L>>>::type;

template <typename L, typename Indices>
using pick = typename detail::PickH<L, Indices>::type;

template <template <typename> class F, typename L>
using transform = typename detail::TransformH<F, L>::type;

template <typename L>
using to_tuple = typename detail::ToTupleH<L>::type;

template <typename L>
using as_tuple = typename detail::AsTupleH<L>::type;

}
