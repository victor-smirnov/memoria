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

// An API profile's bindings, value types and policies
// (profiles/bindings.hpp, api/common/dt_input.hpp, docs/ctr-api-design.md,
// section 4): what the core API profile takes, the conversions' laws, the
// messages of broken descriptions, and the containers' API over them.

#include <memoria/api/common/dt_input.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/bindings.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <string>
#include <string_view>

using namespace memoria;
using namespace memoria::profiles;

namespace {

using P = CoreApiProfile;

// ---------------------------------------------------------------------------
// What the core API profile takes.

// Integers: of every width, where every value fits.
static_assert(ValueFor<int, BigInt, P>);
static_assert(ValueFor<short, BigInt, P>);
static_assert(ValueFor<uint32_t, BigInt, P>);
static_assert(ValueFor<int64_t, BigInt, P>);
static_assert(ValueFor<const int&, BigInt, P>);
static_assert(ValueFor<uint8_t, UTinyInt, P>);      // the view itself (unsigned char)
static_assert(ValueFor<uint16_t, UBigInt, P>);
static_assert(!ValueFor<uint64_t, BigInt, P>);      // 2^63 does not fit
static_assert(!ValueFor<int, UBigInt, P>);          // -1 does not fit
static_assert(!ValueFor<int64_t, Integer, P>);
static_assert(!ValueFor<long long, Integer, P>);

// Neither booleans, nor characters, nor reals are integers.
static_assert(!ValueFor<bool, BigInt, P>);
static_assert(!ValueFor<char, BigInt, P>);
static_assert(!ValueFor<char8_t, BigInt, P>);
static_assert(ValueFor<int8_t, BigInt, P>);         // signed char: a number
static_assert(ValueFor<uint8_t, Integer, P>);
static_assert(!ValueFor<double, BigInt, P>);
static_assert(ValueFor<bool, Boolean, P>);

// Reals: where every value is kept.
static_assert(ValueFor<float, Double, P>);
static_assert(ValueFor<double, Double, P>);
static_assert(ValueFor<float, Real, P>);
static_assert(!ValueFor<double, Real, P>);
static_assert(!ValueFor<long double, Double, P>);
static_assert(!ValueFor<int, Double, P>);

// Strings: what converts to a string view.
static_assert(ValueFor<std::string, Varchar, P>);
static_assert(ValueFor<std::string_view, Varchar, P>);
static_assert(ValueFor<const char*, Varchar, P>);
static_assert(ValueFor<char[4], Varchar, P>);
static_assert(ValueFor<U8StringView, Varchar, P>);
static_assert(ValueFor<HeldView<Varchar>, Varchar, P>);
static_assert(ValueFor<std::pmr::string, Varchar, P>);  // by the binding only
static_assert(!memoria::detail::OwnKindOf<std::pmr::string, Varchar>);
static_assert(!ValueFor<std::nullptr_t, Varchar, P>);
static_assert(!ValueFor<int, Varchar, P>);
static_assert(!ValueFor<std::string, BigInt, P>);

// Datatypes without bindings take their own kinds only.
static_assert(ValueFor<UUID, UUID, P>);
static_assert(ValueFor<int64_t, Timestamp, P>);     // the view itself
static_assert(!ValueFor<int, Timestamp, P>);
static_assert(!ValueFor<std::string, UUID, P>);

// The core profile names no value types; Varchar's own is std::string.
static_assert(std::same_as<ApiValueT<P, Varchar>, std::string>);
static_assert(std::same_as<ApiValueT<P, BigInt>, int64_t>);
static_assert(std::same_as<ApiValueT<P, WritKey>, DTOwned<WritKey>>);
static_assert(api_batch_entries<P> == 1024);

// ---------------------------------------------------------------------------
// Descriptions of tests.

inline constexpr ApiProfileDesc with_value_type {
    .name        = "WithValueType",
    .bindings    = rule::rules({
        rule::apply(^^bind, {rule::fixed(^^std::pmr::string), rule::fixed(^^Varchar)}),
        rule::apply(^^bind, {rule::fixed(^^any_integer), rule::fixed(^^Integer)}),
    }),
    .value_types = rule::rules({
        rule::apply(^^value_type, {rule::fixed(^^Varchar), rule::fixed(^^U8String)}),
    }),
};

static_assert(binds(with_value_type, ^^std::pmr::string, ^^Varchar));
static_assert(binds(with_value_type, ^^const std::pmr::string&, ^^Varchar));
static_assert(!binds(with_value_type, ^^std::string_view, ^^Varchar));
static_assert(binds(with_value_type, ^^unsigned short, ^^Integer));
static_assert(!binds(with_value_type, ^^int, ^^BigInt));
static_assert(binding_of(with_value_type, ^^int, ^^Integer) == 1);
static_assert(value_type_of(with_value_type, ^^Varchar) == ^^U8String);
static_assert(value_type_of(with_value_type, ^^BigInt) == std::meta::info{});
static_assert(api_rules_error(with_value_type).empty());
static_assert(datatypes_error(with_value_type).empty());

// A binding of T itself comes before a family's.
inline constexpr ApiProfileDesc exact_first {
    .name     = "ExactFirst",
    .bindings = rule::rules({
        rule::apply(^^bind, {rule::fixed(^^any_integer), rule::fixed(^^BigInt)}),
        rule::apply(^^bind, {rule::fixed(^^long), rule::fixed(^^BigInt)}),
    }),
};

static_assert(binding_of(exact_first, ^^long, ^^BigInt) == 1);
static_assert(binding_of(exact_first, ^^short, ^^BigInt) == 0);

inline constexpr ApiProfileDesc not_two_types {
    .name     = "NotTwoTypes",
    .bindings = rule::rules({
        rule::apply(^^bind, {rule::fixed(^^int), rule::fixed(^^BigInt)}),
        rule::apply(^^bind, {rule::fixed(^^int)}),
    }),
};

inline constexpr ApiProfileDesc slot_in_binding {
    .name     = "SlotInBinding",
    .bindings = rule::rules({
        rule::apply(^^bind, {rule::slot("ctr_id"), rule::fixed(^^BigInt)}),
    }),
};

inline constexpr ApiProfileDesc repeated {
    .name     = "Repeated",
    .bindings = rule::rules({
        rule::apply(^^bind, {rule::fixed(^^int), rule::fixed(^^BigInt)}),
        rule::apply(^^bind, {rule::fixed(^^short), rule::fixed(^^BigInt)}),
        rule::apply(^^bind, {rule::fixed(^^int), rule::fixed(^^BigInt)}),
    }),
};

inline constexpr ApiProfileDesc two_value_types {
    .name        = "TwoValueTypes",
    .value_types = rule::rules({
        rule::apply(^^value_type, {rule::fixed(^^Varchar), rule::fixed(^^U8String)}),
        rule::apply(^^value_type, {rule::fixed(^^Varchar), rule::fixed(^^std::string)}),
    }),
};

inline constexpr ApiProfileDesc wrong_template {
    .name        = "WrongTemplate",
    .value_types = rule::rules({
        rule::apply(^^bind, {rule::fixed(^^Varchar), rule::fixed(^^std::string)}),
    }),
};

inline constexpr ApiProfileDesc not_a_datatype {
    .name     = "NotADatatype",
    .bindings = rule::rules({
        rule::apply(^^bind, {rule::fixed(^^int), rule::fixed(^^BigInt)}),
        rule::apply(^^bind, {rule::fixed(^^int), rule::fixed(^^std::string)}),
    }),
};

inline constexpr ApiProfileDesc value_type_not_of_a_datatype {
    .name        = "ValueTypeOfNothing",
    .value_types = rule::rules({
        rule::apply(^^value_type, {rule::fixed(^^std::string), rule::fixed(^^std::string)}),
    }),
};

template <const ApiProfileDesc& D>
constexpr std::string_view rules_error_of = static_string(api_rules_error(D));

template <const ApiProfileDesc& D>
constexpr std::string_view datatypes_error_of = static_string(datatypes_error(D));

// The rules a map's or a set's API takes, as requires-expressions: a type
// ValueFor rejects is not taken by a conversion of the virtual's parameter.
template <typename MapT, typename K, typename V>
concept UpsertsKey = requires(MapT& m, const K& k, const V& v) { m.upsert_key(k, v); };

template <typename MapT, typename K>
concept FindsKey = requires(const MapT& m, const K& k) { m.find(k); };

template <typename SetT, typename K>
concept SetUpserts = requires(SetT& s, const K& k) { s.upsert(k); };

using MapII = ICtrApi<Map<BigInt, BigInt>, P>;
using MapSS = ICtrApi<Map<Varchar, Varchar>, P>;
using SetS  = ICtrApi<Set<Varchar>, P>;

static_assert(UpsertsKey<MapII, int64_t, int64_t>);     // the virtual
static_assert(UpsertsKey<MapII, int, short>);
static_assert(!UpsertsKey<MapII, uint64_t, int64_t>);
static_assert(!UpsertsKey<MapII, int64_t, double>);
static_assert(!UpsertsKey<MapII, int64_t, bool>);
static_assert(FindsKey<MapII, unsigned>);
static_assert(!FindsKey<MapII, unsigned long>);
static_assert(UpsertsKey<MapSS, std::string, const char*>);
static_assert(UpsertsKey<MapSS, std::pmr::string, std::string_view>);
static_assert(!UpsertsKey<MapSS, std::string, int>);
static_assert(SetUpserts<SetS, std::string>);
static_assert(SetUpserts<SetS, char[3]>);
static_assert(!SetUpserts<SetS, int>);

static_assert(std::same_as<decltype(std::declval<MapSS&>().remove_and_return(std::string())),
                           Optional<std::string>>);

using CtrID = ApiProfileCtrID<P>;

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

}

TEST_CASE("profile bindings: the messages of broken descriptions", "[profiles][bindings]")
{
    CHECK(rules_error_of<not_two_types> == "binding 1 is not bind<T, DT> of two types");
    CHECK(rules_error_of<slot_in_binding> == "binding 0 is not bind<T, DT> of two types");
    CHECK(rules_error_of<repeated> == "binding 2 repeats binding 0: int to memoria::BigInt");
    CHECK(rules_error_of<two_value_types> == "value types 0 and 1 are both of memoria::Varchar");
    CHECK(rules_error_of<wrong_template> == "value type 0 is not value_type<DT, V> of two types");

    CHECK(rules_error_of<not_a_datatype>.empty());
    CHECK(datatypes_error_of<not_a_datatype>.starts_with("API profile 'NotADatatype': binding 1 binds int to std::"));
    CHECK(datatypes_error_of<not_a_datatype>.ends_with(", which is not a datatype"));
    CHECK(datatypes_error_of<value_type_not_of_a_datatype>.starts_with(
          "API profile 'ValueTypeOfNothing': value type 0 is of std::"));
}

TEST_CASE("profile bindings: conversions keep the value; checked ones refuse to lose it", "[profiles][bindings]")
{
    // dt_input: the value itself.
    CHECK(dt_input<BigInt, P>(-5) == -5);
    CHECK(dt_input<BigInt, P>(std::numeric_limits<uint32_t>::max()) == 4294967295ll);
    CHECK(dt_input<Double, P>(0.1f) == static_cast<double>(0.1f));

    std::string s = "abc";
    CHECK(dt_input<Varchar, P>(s).data() == s.data());      // a view of it, not a copy
    std::pmr::string ps = "pmr";
    CHECK(dt_input<Varchar, P>(ps) == "pmr");
    CHECK(dt_input<Varchar, P>("lit") == "lit");

    // dt_cast: a value exactly when nothing is lost.
    CHECK(*dt_cast<Integer>(int64_t{1} << 20) == (1 << 20));
    auto big = dt_cast<Integer>(int64_t{1} << 40);
    REQUIRE_FALSE(big.has_value());
    CHECK(has_error_code(big.error(), ErrorCode::INVALID_ARGUMENT));
    CHECK_FALSE(dt_cast<UBigInt>(-1).has_value());
    CHECK(*dt_cast<UBigInt>(7) == 7u);
    CHECK_FALSE(dt_cast<BigInt>(std::numeric_limits<uint64_t>::max()).has_value());
    CHECK(*dt_cast<BigInt>(uint64_t{1} << 62) == (int64_t{1} << 62));

    CHECK(*dt_cast<Real>(0.5) == 0.5f);
    CHECK_FALSE(dt_cast<Real>(0.1).has_value());
    CHECK_FALSE(dt_cast<Real>(1e300).has_value());
    CHECK(std::isinf(*dt_cast<Real>(std::numeric_limits<double>::infinity())));
    CHECK(std::isnan(*dt_cast<Real>(std::nan(""))));
}

TEST_CASE("profile bindings: the containers' API takes what the profile binds", "[profiles][bindings][ctr-api]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        auto strings = create(snp, Map<Varchar, Varchar>(), ctr_id(1));
        std::pmr::string pk = "pmr-key";
        strings->upsert_key(pk, "a literal");
        strings->upsert_key(std::string("std-key"), std::string_view("a view"));
        strings->upsert_key("literal-key", pk);

        CHECK(strings->size() == 3);
        CHECK(strings->find(std::string_view("pmr-key"))->current_value() == "a literal");
        CHECK(strings->find(pk)->is_found(U8StringView("pmr-key")));

        Optional<std::string> prev = strings->replace_and_return("std-key", std::string("replaced"));
        REQUIRE(prev.has_value());
        CHECK(prev.value() == "a view");
        CHECK(strings->remove_and_return(std::string("literal-key")).value() == "pmr-key");
        CHECK(strings->remove_key(pk));
        CHECK(strings->size() == 1);

        auto numbers = create(snp, Map<BigInt, BigInt>(), ctr_id(2));
        short sk = 3;
        unsigned uv = 4000000000u;
        numbers->upsert_key(sk, uv);
        numbers->upsert_key(int8_t{-1}, 1);
        CHECK(numbers->find(3)->current_value() == 4000000000ll);
        CHECK(numbers->remove_and_return(int8_t{-1}).value() == 1);

        // What may lose goes through dt_cast, explicitly.
        uint64_t wide = 77;
        numbers->upsert_key(*dt_cast<BigInt>(wide), 0);
        CHECK(numbers->find(77)->is_found(77));

        auto set = create(snp, Set<Varchar>(), ctr_id(3));
        set->upsert("x");
        set->upsert(std::pmr::string("y"));
        CHECK(set->contains(std::string("x")));
        CHECK(set->remove(std::string_view("y")));
        CHECK(set->size() == 1);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
