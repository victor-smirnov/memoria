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

// SQL functions written in C++ (docs/sql-functions-design.md, 5): a C++
// function registered by MEMORIA_SQL_FUNCTION, declared in SQL by
// `CREATE FUNCTION f(...) RETURNS ... LANGUAGE c AS 'name'`. No library is
// loaded: the registrations are linked into the program (msqld, msql, an
// application embedding the engine) from an OBJECT library.

#include <memoria/sql/value.hpp>
#include <memoria/sql/numeric.hpp>
#include <memoria/sql/datetime.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/core/error.hpp>

#include <meta>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace memoria::sql {

using ::memoria::Expected;
using ::memoria::Unexpected;

// The temporal types' C++ forms: PostgreSQL's representations.
struct Date { int32_t days{}; constexpr bool operator==(const Date&) const = default; };           // from 2000-01-01
struct Time { int64_t us{}; constexpr bool operator==(const Time&) const = default; };             // from midnight
struct Timestamp { int64_t us{}; constexpr bool operator==(const Timestamp&) const = default; };   // from 2000-01-01 00:00
struct TimestampTz { int64_t us{}; constexpr bool operator==(const TimestampTz&) const = default; }; // the same, UTC

// What a C++ function sees of the statement that calls it.
class FunctionContext {
public:
    virtual ~FunctionContext() = default;
    // A notice to the client: "debug", "log", "info", "notice", "warning".
    virtual void notice(std::string_view level, std::string_view text) = 0;
    // A statement of the session, run inside the calling one (it sees the
    // transaction's changes, F-L4); its rows' values live to the outer
    // statement's end. $1, $2... are `args`.
    virtual Expected<std::vector<std::vector<Value>>> query(std::string_view sql, std::span<const Value> args) = 0;
    // The statement was cancelled (statement_timeout, pg_cancel_backend): a
    // long function checks it and returns the error it gives.
    virtual Expected<void> check_interrupt() = 0;
    // Bytes kept to the outer statement's end (a result's text).
    virtual std::string_view keep(std::string_view bytes) = 0;
};

// The SQL types of C++ types: SqlMapped<T>. `type` the SQL type (unknown: any,
// the declaration decides), `in` a value of it (not NULL) as T, `out` T as a value.
template <typename T> struct SqlMap;

#define MEMORIA_SQL_MAP_SCALAR(T, ID, FIELD, MAKE)                                       \
    template <> struct SqlMap<T> {                                                      \
        static constexpr TypeId type = TypeId::ID;                                      \
        static constexpr std::string_view cxx = #T;                                     \
        static T in(const Value& v) noexcept { return T(v.FIELD); }                     \
        static Value out(const T& x, FunctionContext&) noexcept { return MAKE; }        \
    };

MEMORIA_SQL_MAP_SCALAR(bool, boolean, b, Value::of_bool(x))
MEMORIA_SQL_MAP_SCALAR(int16_t, int2, i, Value::of_int(TypeId::int2, x))
MEMORIA_SQL_MAP_SCALAR(int32_t, int4, i, Value::of_int(TypeId::int4, x))
MEMORIA_SQL_MAP_SCALAR(int64_t, int8, i, Value::of_int(TypeId::int8, x))
MEMORIA_SQL_MAP_SCALAR(float, float4, f, Value::of_float(TypeId::float4, x))
MEMORIA_SQL_MAP_SCALAR(double, float8, f, Value::of_float(TypeId::float8, x))
MEMORIA_SQL_MAP_SCALAR(Numeric, numeric, n, Value::of_numeric(x))
MEMORIA_SQL_MAP_SCALAR(Interval, interval, iv, Value::of_interval(x))
#undef MEMORIA_SQL_MAP_SCALAR

#define MEMORIA_SQL_MAP_TEMPORAL(T, ID, FIELD)                                           \
    template <> struct SqlMap<T> {                                                      \
        static constexpr TypeId type = TypeId::ID;                                      \
        static constexpr std::string_view cxx = "sql::" #T;                             \
        static T in(const Value& v) noexcept { return T{decltype(T::FIELD)(v.i)}; }     \
        static Value out(const T& x, FunctionContext&) noexcept { return Value::of_int(TypeId::ID, x.FIELD); } \
    };
MEMORIA_SQL_MAP_TEMPORAL(Date, date, days)
MEMORIA_SQL_MAP_TEMPORAL(Time, time, us)
MEMORIA_SQL_MAP_TEMPORAL(Timestamp, timestamp, us)
MEMORIA_SQL_MAP_TEMPORAL(TimestampTz, timestamptz, us)
#undef MEMORIA_SQL_MAP_TEMPORAL

template <> struct SqlMap<std::string_view> {
    static constexpr std::string_view cxx = "std::string_view";
    static constexpr TypeId type = TypeId::text;
    static std::string_view in(const Value& v) noexcept { return v.s; }
    static Value out(std::string_view x, FunctionContext& c) { return Value::of_text(TypeId::text, c.keep(x)); }
};
template <> struct SqlMap<std::string> {
    static constexpr std::string_view cxx = "std::string";
    static constexpr TypeId type = TypeId::text;
    static std::string in(const Value& v) { return std::string(v.s); }
    static Value out(const std::string& x, FunctionContext& c) { return Value::of_text(TypeId::text, c.keep(x)); }
};
template <> struct SqlMap<std::span<const uint8_t>> {
    static constexpr std::string_view cxx = "std::span<const uint8_t>";
    static constexpr TypeId type = TypeId::bytea;
    static std::span<const uint8_t> in(const Value& v) noexcept
    {
        return {reinterpret_cast<const uint8_t*>(v.s.data()), v.s.size()};
    }
    static Value out(std::span<const uint8_t> x, FunctionContext& c)
    {
        return Value::of_text(TypeId::bytea, c.keep({reinterpret_cast<const char*>(x.data()), x.size()}));
    }
};
template <> struct SqlMap<std::vector<uint8_t>> {
    static constexpr std::string_view cxx = "std::vector<uint8_t>";
    static constexpr TypeId type = TypeId::bytea;
    static std::vector<uint8_t> in(const Value& v)
    {
        auto s = SqlMap<std::span<const uint8_t>>::in(v);
        return {s.begin(), s.end()};
    }
    static Value out(const std::vector<uint8_t>& x, FunctionContext& c) { return SqlMap<std::span<const uint8_t>>::out(x, c); }
};
// Any type: the declaration's. A result's bytes must live to the statement's
// end (an argument's, or FunctionContext::keep's).
template <> struct SqlMap<Value> {
    static constexpr std::string_view cxx = "sql::Value";
    static constexpr TypeId type = TypeId::unknown;
    static Value in(const Value& v) noexcept { return v; }
    static Value out(const Value& x, FunctionContext&) noexcept { return x; }
};

template <typename T>
concept SqlMapped = requires { SqlMap<T>::type; SqlMap<T>::cxx; };

// A set-returning function's rows (RETURNS SETOF t, RETURNS TABLE (...)): its
// last parameter. A std::optional column is NULL when empty.
template <typename... Ts> class RowSink;

// The options of a registration.
enum class FunctionOption : uint8_t { writes = 1, immutable = 2, stable = 4 };
inline constexpr FunctionOption writes = FunctionOption::writes;       // may write (F-L10)
inline constexpr FunctionOption immutable = FunctionOption::immutable;
inline constexpr FunctionOption stable = FunctionOption::stable;

namespace fn_detail {

// A column's or parameter's type in the registry.
struct NativeType {
    TypeId type{TypeId::unknown};   // unknown: any (Value)
    bool nullable{};                // std::optional<T>, or Value
    std::string_view cxx;           // its C++ type's name (CREATE's messages)
};

class RowsOut;

using Invoke = Expected<Value> (*)(FunctionContext&, std::span<const Value>, RowsOut*);

}   // namespace fn_detail

// A registered C++ function, as the engine reads it.
struct NativeFunction {
    std::string_view name;
    std::vector<fn_detail::NativeType> params;
    fn_detail::NativeType result;       // void: TypeId::unknown and `returns_void`
    bool returns_void{};
    bool set{};                         // a RowSink: `cols` its columns
    std::vector<fn_detail::NativeType> cols;
    bool strict{};                      // a parameter that cannot hold NULL
    uint8_t options{};
    fn_detail::Invoke invoke{};
};

// The function registered under `name`; null: none. The registry is complete
// before main() (registrations are static objects) and read-only after.
const NativeFunction* find_native_function(std::string_view name) noexcept;
// Every registration, by name (pg_proc's tests, the docs' listings).
std::vector<const NativeFunction*> native_functions();
void register_native_function(const NativeFunction* f) noexcept;

namespace fn_detail {

// A sink's rows: each a vector of values, their bytes kept by the context.
class RowsOut {
public:
    virtual ~RowsOut() = default;
    virtual Expected<void> push(std::span<const Value> row) = 0;
};

template <typename T> struct Param { using type = T; static constexpr bool nullable = false; };
template <typename T> struct Param<std::optional<T>> { using type = T; static constexpr bool nullable = true; };
template <> struct Param<Value> { using type = Value; static constexpr bool nullable = true; };

template <typename T> using Bare = std::remove_cvref_t<T>;

template <typename T> inline constexpr bool is_context = std::is_same_v<T, FunctionContext&>;
template <typename T> struct IsSink : std::false_type {};
template <typename... Ts> struct IsSink<RowSink<Ts...>&> : std::true_type {};
template <typename T> inline constexpr bool is_sink = IsSink<T>::value;

template <typename T> struct Result { using type = T; static constexpr bool expected = false; };
template <typename T> struct Result<Expected<T>> { using type = T; static constexpr bool expected = true; };

consteval std::string_view text_of_int(size_t n)
{
    std::string s;
    do {
        s.insert(s.begin(), char('0' + n % 10));
        n /= 10;
    } while (n);
    return std::define_static_string(s);
}

template <typename T>
consteval std::string_view unmapped_param(size_t position)
{
    std::string s = "a SQL function's parameter ";
    s += text_of_int(position);
    s += " has the C++ type `";
    s += std::meta::display_string_of(^^T);
    s += "`, which has no SQL type (memoria/sql/functions.hpp: SqlMap)";
    return std::define_static_string(s);
}

template <typename T>
consteval std::string_view unmapped_result()
{
    std::string s = "a SQL function's result has the C++ type `";
    s += std::meta::display_string_of(^^T);
    s += "`, which has no SQL type (memoria/sql/functions.hpp: SqlMap)";
    return std::define_static_string(s);
}

template <typename T>
consteval std::string_view unmapped_column(size_t position)
{
    std::string s = "a RowSink's column ";
    s += text_of_int(position);
    s += " has the C++ type `";
    s += std::meta::display_string_of(^^T);
    s += "`, which has no SQL type (memoria/sql/functions.hpp: SqlMap)";
    return std::define_static_string(s);
}

// A type's name in CREATE's messages: the mapping's spelling (int32_t, not int).
template <typename T>
consteval std::string_view cxx_name_of()
{
    using P = Param<T>;
    if constexpr (std::is_same_v<T, Value>) return SqlMap<Value>::cxx;
    else if constexpr (P::nullable) {
        std::string s = "std::optional<";
        s += SqlMap<typename P::type>::cxx;
        s += ">";
        return std::define_static_string(s);
    }
    else return SqlMap<T>::cxx;
}
template <typename T>
inline constexpr std::string_view cxx_name = cxx_name_of<T>();

template <typename T>
NativeType native_type_of()
{
    return NativeType{SqlMap<typename Param<T>::type>::type, Param<T>::nullable, cxx_name<T>};
}

template <typename T>
T arg_of(const Value& v)
{
    using P = Param<T>;
    if constexpr (std::is_same_v<T, Value>) return v;
    else if constexpr (P::nullable) {
        if (v.null) return std::nullopt;
        return SqlMap<typename P::type>::in(v);
    }
    else return SqlMap<T>::in(v);
}

template <typename T>
Value value_of(const T& x, TypeId declared, FunctionContext& c)
{
    using P = Param<T>;
    if constexpr (std::is_same_v<T, Value>) return x;
    else if constexpr (P::nullable) {
        if (!x) return Value::null_of(declared);
        return SqlMap<typename P::type>::out(*x, c);
    }
    else return SqlMap<T>::out(x, c);
}

}   // namespace fn_detail

template <typename... Ts>
class RowSink {
    FunctionContext& c_;
    fn_detail::RowsOut& out_;

public:
    RowSink(FunctionContext& c, fn_detail::RowsOut& out) noexcept: c_(c), out_(out) {}

    // A row: its columns' values in the declared order.
    Expected<void> operator()(const Ts&... xs)
    {
        const Value row[] = {fn_detail::value_of<Ts>(xs, TypeId::unknown, c_)...};
        return out_.push(std::span<const Value>(row, sizeof...(Ts)));
    }
};

namespace fn_detail {

template <typename R, typename... A>
consteval bool any_misplaced_context()
{
    constexpr bool c[] = {false, is_context<A>...};
    for (size_t i = 2; i < sizeof...(A) + 1; i++) {
        if (c[i]) return true;
    }
    return false;
}

template <typename... A>
consteval size_t sinks()
{
    return (size_t(0) + ... + size_t(is_sink<A>));
}

template <typename... A>
consteval bool sink_last()
{
    constexpr bool s[] = {false, is_sink<A>...};
    return sizeof...(A) > 0 && s[sizeof...(A)];
}

template <typename T> struct SinkOf;
template <typename... Ts> struct SinkOf<RowSink<Ts...>&> {
    static std::vector<NativeType> cols() { return {native_type_of<Ts>()...}; }
    template <size_t... I>
    static consteval bool check(std::index_sequence<I...>)
    {
        (static_assert_column<Ts, I + 1>(), ...);
        return true;
    }
    template <typename T, size_t I>
    static consteval void static_assert_column()
    {
        static_assert(SqlMapped<typename Param<T>::type>, unmapped_column<T>(I));
    }
    static constexpr bool ok = check(std::index_sequence_for<Ts...>{});
};

template <auto F> struct Native;

template <typename R, typename... A, R (*F)(A...)>
struct Native<F> {
    using Args = std::tuple<A...>;
    static constexpr size_t n = sizeof...(A);
    static constexpr bool has_context = n > 0 && is_context<std::tuple_element_t<0, Args>>;
    static constexpr bool has_sink = sinks<A...>() > 0;
    static constexpr size_t sql_args = n - size_t(has_context) - size_t(has_sink);
    using Res = typename Result<R>::type;

    static_assert(!any_misplaced_context<R, A...>(),
                  "FunctionContext& is a SQL function's first parameter (memoria/sql/functions.hpp)");
    static_assert(sinks<A...>() <= 1 && (sinks<A...>() == 0 || sink_last<A...>()),
                  "a RowSink& is a set-returning SQL function's last parameter, and its only one");
    static_assert(!has_sink || std::is_void_v<Res>,
                  "a set-returning SQL function (one with a RowSink& parameter) returns void or Expected<void>: its rows go to the sink");

    template <size_t I>
    static consteval bool check_param()
    {
        using T = Bare<std::tuple_element_t<I, Args>>;
        if constexpr (is_context<std::tuple_element_t<I, Args>> || is_sink<std::tuple_element_t<I, Args>>) return true;
        else {
            static_assert(SqlMapped<typename Param<T>::type>, unmapped_param<T>(I + 1 - size_t(has_context)));
            return SqlMapped<typename Param<T>::type>;
        }
    }
    template <size_t... I>
    static consteval bool check_params(std::index_sequence<I...>) { return (true && ... && check_param<I>()); }
    static constexpr bool params_ok = check_params(std::index_sequence_for<A...>{});

    static consteval bool check_result()
    {
        if constexpr (std::is_void_v<Res>) return true;
        else {
            static_assert(SqlMapped<typename Param<Res>::type>, unmapped_result<Res>());
            return SqlMapped<typename Param<Res>::type>;
        }
    }
    static constexpr bool result_ok = check_result();
    // The signature's checks (their static_asserts) before anything else of it.
    static constexpr bool ok = params_ok && result_ok;

    template <size_t I>
    static void add_param(std::vector<NativeType>& out)
    {
        using E = std::tuple_element_t<I, Args>;
        if constexpr (!is_context<E> && !is_sink<E>) out.push_back(native_type_of<Bare<E>>());
    }

    template <size_t I>
    static decltype(auto) arg(FunctionContext& c, std::span<const Value> args, RowsOut* out)
    {
        using E = std::tuple_element_t<I, Args>;
        if constexpr (is_context<E>) return (c);
        else if constexpr (is_sink<E>) {
            return Bare<E>(c, *out);
        }
        else return arg_of<Bare<E>>(args[I - size_t(has_context)]);
    }

    template <size_t... I>
    static Expected<Value> call(FunctionContext& c, std::span<const Value> args, RowsOut* out, std::index_sequence<I...>)
    {
        // A sink is made before the call and passed by reference.
        if constexpr (has_sink) {
            using S = Bare<std::tuple_element_t<n - 1, Args>>;
            S sink(c, *out);
            auto pick = [&]<size_t J>() -> decltype(auto) {
                if constexpr (J == n - 1) return (sink);
                else return arg<J>(c, args, out);
            };
            if constexpr (Result<R>::expected) {
                auto r = F(pick.template operator()<I>()...);
                if (!r) return Unexpected(std::move(r.error()));
            }
            else F(pick.template operator()<I>()...);
            return Value();
        }
        else if constexpr (std::is_void_v<Res>) {
            if constexpr (Result<R>::expected) {
                auto r = F(arg<I>(c, args, out)...);
                if (!r) return Unexpected(std::move(r.error()));
            }
            else F(arg<I>(c, args, out)...);
            return Value();
        }
        else if constexpr (Result<R>::expected) {
            auto r = F(arg<I>(c, args, out)...);
            if (!r) return Unexpected(std::move(r.error()));
            return value_of<Res>(*r, TypeId::unknown, c);
        }
        else return value_of<Res>(F(arg<I>(c, args, out)...), TypeId::unknown, c);
    }

    static Expected<Value> invoke(FunctionContext& c, std::span<const Value> args, RowsOut* out)
    {
        return call(c, args, out, std::index_sequence_for<A...>{});
    }

    static NativeFunction make(std::string_view name, uint8_t options)
    {
        NativeFunction f;
        f.name = name;
        [&]<size_t... I>(std::index_sequence<I...>) { (add_param<I>(f.params), ...); }(std::index_sequence_for<A...>{});
        if constexpr (std::is_void_v<Res>) f.returns_void = !has_sink;
        else f.result = native_type_of<Res>();
        if constexpr (has_sink) {
            using S = std::tuple_element_t<n - 1, Args>;
            static_assert(SinkOf<S>::ok);
            f.set = true;
            f.cols = SinkOf<S>::cols();
        }
        f.strict = false;
        for (const auto& p: f.params) f.strict = f.strict || !p.nullable;
        f.options = options;
        f.invoke = &invoke;
        return f;
    }
};

template <auto F, FunctionOption... O>
struct Registrar {
    static constexpr uint8_t options = (uint8_t(0) | ... | uint8_t(O));
    static_assert(!(options & uint8_t(FunctionOption::writes)) || !(options & (uint8_t(FunctionOption::immutable) | uint8_t(FunctionOption::stable))),
                  "a SQL function that writes (sql::writes) is volatile: not sql::immutable or sql::stable");
    static_assert((options & 6) != 6, "a SQL function is sql::immutable or sql::stable, not both");

    // The registration lives with its Registrar, a static object (K-R10: one
    // made by new was never freed). The registry is made by the first
    // registration, so it outlives them all at exit.
    NativeFunction fn;

    explicit Registrar(std::string_view name) noexcept
    {
        if constexpr (Native<F>::ok) {
            fn = Native<F>::make(name, options);
            register_native_function(&fn);
        }
    }
};

}   // namespace fn_detail
}   // namespace memoria::sql

#define MEMORIA_SQL_FN_CAT2(a, b) a##b
#define MEMORIA_SQL_FN_CAT(a, b) MEMORIA_SQL_FN_CAT2(a, b)

// Registers the C++ function FN under NAME, its options after it:
// MEMORIA_SQL_FUNCTION("lookup", lookup, sql::writes). At namespace scope.
#define MEMORIA_SQL_FUNCTION(NAME, FN, ...)                                                     \
    static const ::memoria::sql::fn_detail::Registrar<&FN __VA_OPT__(, ) __VA_ARGS__>          \
        MEMORIA_SQL_FN_CAT(memoria_sql_function_, __COUNTER__){NAME}
