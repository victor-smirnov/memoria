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

// Writ keys (writ_key_dt.hpp, writ_keys.hpp): a key of a declared type made
// from a Writ value, the keys' order, the key type in a container's
// declaration, and a Map, a Set and a Multimap of Writ keys that take keys
// of their type only.

#include <memoria/api/map/map_api.hpp>
#include <memoria/core/datatypes/catalog.hpp>
#include <memoria/api/map/map_writ.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/multimap/multimap_writ.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/reflection/type_signature.hpp>
#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/core/tools/writ_keys.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <logos/writ/clone.hpp>
#include <logos/writ/document.hpp>
#include <logos/writ/typed_array.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/semantics.hpp>
#include <logos/writ/type_codes.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <unordered_set>
#include <cstring>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <random>
#include <set>
#include <vector>

using namespace memoria;
namespace writ = logos::writ;

namespace {

using KeyMap = Map<WritKey, WritDoc>;
using KeySet = Set<WritKey>;
using KeyMultimap = Multimap<WritKey, UBigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;

template <typename T>
T ok(Expected<T>&& r)
{
    if (!r) {
        FAIL(fmt::format("{}", r.error()));
    }
    return std::move(*r);
}

// Values made in a document of their own, kept while the test runs.
struct Values {
    writ::WritCtr doc = *writ::WritCtr::make(4096);

    writ::AnyVal i(int64_t v) { return ok(detail::dt_make_int(doc.arena(), v)); }
    writ::AnyVal u(uint64_t v) { return ok(detail::dt_make_uint(doc.arena(), v)); }
    writ::AnyVal d(double v) { return ok(detail::dt_make_f64(doc.arena(), v)); }
    writ::AnyVal s(std::string_view v) { return ok(detail::dt_make_str(doc.arena(), v)); }
    writ::AnyVal b(bool v) { return writ::AnyVal::pod_bool(v, uint8_t(writ::tc::WA_BOOL)); }
};

WritKeyImage key(const DatatypeDescr& type, writ::AnyVal v) {
    return ok(writ_key_image(type, v));
}

// The error fn() throws, as text ("none" when it does not throw).
std::string error_of(const std::function<void ()>& fn)
{
    try {
        fn();
    }
    catch (const ErrorException& ex) {
        return std::to_string(static_cast<uint64_t>(error_code(ex.error())));
    }
    return "none";
}

std::string code(ErrorCode code) {
    return std::to_string(static_cast<uint64_t>(code));
}

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

// A document of one integer, as image words.
std::vector<uint64_t> doc_words(int64_t v)
{
    auto doc = *writ::WritCtr::make(256);
    doc.set_root(*doc.make_int(v));
    auto image = ok(writ_image(doc));
    auto bytes = writ_image_bytes(image);
    std::vector<uint64_t> words(bytes.size() / sizeof(uint64_t));
    std::memcpy(words.data(), bytes.data(), bytes.size());
    return words;
}

WritDocView doc_view(const std::vector<uint64_t>& words) {
    return WritDocView(words.data(), words.size());
}

}

TEST_CASE("writ keys: key types", "[writ-key]")
{
    CHECK(ok(writ_key_type(WritKey::of<BigInt>()))->type_hash == TypeHash<BigInt>::Value);
    CHECK(ok(writ_key_type(WritKey::of<Varchar>()))->type_hash == TypeHash<Varchar>::Value);
    CHECK(ok(writ_key_type(WritKey::of<UUID>()))->type_hash == TypeHash<UUID>::Value);

    // Not declared, not in the catalog, not ordered.
    CHECK(error_code(writ_key_type(WritKey()).error()) == ErrorCode::INVALID_ARGUMENT);
    CHECK(error_code(writ_key_type(WritKey(999999)).error()) == ErrorCode::INVALID_ARGUMENT);
    CHECK(error_code(writ_key_type(WritKey::of<WritDoc>()).error()) == ErrorCode::INVALID_ARGUMENT);
}

TEST_CASE("writ keys: a value converted to the key type", "[writ-key]")
{
    Values v;
    const auto& big = datatype_of<BigInt>();
    const auto& tiny = datatype_of<TinyInt>();
    const auto& real = datatype_of<Real>();
    const auto& str = datatype_of<Varchar>();

    // An integer of 56 bits is the image's one word; a wider one is boxed.
    CHECK(key(big, v.i(5)).words().size() == 1);
    CHECK(key(big, v.i(std::numeric_limits<int64_t>::min())).words().size() > 1);
    CHECK(key(big, v.u(7)).view() == key(big, v.i(7)).view());

    // Converted, or refused: out of range, a float to an integer, a string
    // to a number.
    CHECK(key(tiny, v.i(-128)).view() == key(big, v.i(-128)).view());
    CHECK(error_code(writ_key_image(tiny, v.i(128)).error()) == ErrorCode::INVALID_ARGUMENT);
    CHECK(error_code(writ_key_image(big, v.d(1.0)).error()) == ErrorCode::INVALID_ARGUMENT);
    CHECK(error_code(writ_key_image(big, v.s("1")).error()) == ErrorCode::INVALID_ARGUMENT);
    CHECK(error_code(writ_key_image(str, v.i(1)).error()) == ErrorCode::INVALID_ARGUMENT);

    // An integer to a float of the type's width, exactly.
    auto r = key(real, v.i(3));
    CHECK(from_writ<Real>(writ_key_value(r)) == 3.0f);
    CHECK(error_code(writ_key_image(real, v.i((1 << 24) + 1)).error()) == ErrorCode::INVALID_ARGUMENT);

    // A key reads back as its value.
    CHECK(from_writ<Varchar>(writ_key_value(key(str, v.s("abc")))).value() == U8StringView("abc"));
    CHECK(fmt::format("{}", key(str, v.s("abc")).view()) == "\"abc\"");
    CHECK(fmt::format("{}", key(big, v.i(-42)).view()) == "-42");

    // A key of a type that is not ordered is refused.
    CHECK(error_code(writ_key_image(datatype_of<WritDoc>(), v.i(1)).error()) == ErrorCode::INVALID_ARGUMENT);
}

TEST_CASE("writ keys: the keys' order is the values' Writ order", "[writ-key]")
{
    Values v;

    auto check_sorted = [](const std::vector<WritKeyImage>& keys) {
        for (size_t c = 0; c < keys.size(); c++) {
            for (size_t d = 0; d < keys.size(); d++) {
                INFO(c << " " << d);
                CHECK(keys[c].view().compare(keys[d].view()) == (c < d ? -1 : (c > d ? 1 : 0)));
                CHECK((keys[c].view() < keys[d].view()) == (c < d));
                CHECK((keys[c].view() == keys[d].view()) == (c == d));
            }
        }
    };

    const auto& big = datatype_of<BigInt>();
    std::vector<WritKeyImage> ints;
    for (int64_t x: {std::numeric_limits<int64_t>::min(), -(int64_t(1) << 55) - 1, -(int64_t(1) << 55), int64_t(-1),
                     int64_t(0), int64_t(1), (int64_t(1) << 55) - 1, int64_t(1) << 55, std::numeric_limits<int64_t>::max()}) {
        ints.push_back(key(big, v.i(x)));
    }
    check_sorted(ints);

    const auto& ubig = datatype_of<UBigInt>();
    check_sorted({key(ubig, v.u(0)), key(ubig, v.u(1ull << 62)), key(ubig, v.u(std::numeric_limits<uint64_t>::max()))});

    const auto& dbl = datatype_of<Double>();
    check_sorted({key(dbl, v.d(-std::numeric_limits<double>::infinity())), key(dbl, v.d(-1.5)), key(dbl, v.d(0.0)),
                  key(dbl, v.d(1e-300)), key(dbl, v.d(2.0)), key(dbl, v.d(std::numeric_limits<double>::infinity())),
                  key(dbl, v.d(std::nan("")))});
    // -0.0 and +0.0: one key, of other images.
    CHECK(key(dbl, v.d(-0.0)).view() == key(dbl, v.d(0.0)).view());

    const auto& str = datatype_of<Varchar>();
    check_sorted({key(str, v.s("")), key(str, v.s("a")), key(str, v.s("a\x01")), key(str, v.s("ab")),
                  key(str, v.s(std::string(100, 'b'))), key(str, v.s("\xff"))});

    const auto& boolean = datatype_of<Boolean>();
    check_sorted({key(boolean, v.b(false)), key(boolean, v.b(true))});
}

TEST_CASE("writ keys: a key image checked against the key type", "[writ-key]")
{
    Values v;
    const auto& big = datatype_of<BigInt>();
    const auto& str = datatype_of<Varchar>();

    auto k = key(str, v.s("a string key"));
    CHECK(writ_key_check(str, k));
    CHECK(error_code(writ_key_check(big, k).error()) == ErrorCode::INVALID_ARGUMENT);
    CHECK(writ_key_check(big, key(big, v.i(1ll << 60))));

    // Not an image: empty, cut short.
    CHECK(error_code(writ_key_check(big, WritKeyView()).error()) == ErrorCode::INVALID_ARGUMENT);
    WritKeyView cut(k.words().data(), 1);
    CHECK(!writ_key_check(str, cut));
}

TEST_CASE("writ keys: the key type in a container's declaration", "[writ-key]")
{
    auto sig = make_datatype_signature(KeyMap(WritKey::of<BigInt>(), WritDoc()));
    // The factory's name has no key type, the declaration has it.
    CHECK(sig.name() == make_datatype_signature<KeyMap>().name());
    CHECK(sig.name() == "memoria::Map<memoria::WritKey, memoria::WritDoc>");
    INFO(sig.declaration());
    CHECK(sig.declaration().to_std_string().find(fmt::format("WritKey({}ull)", TypeHash<BigInt>::Value))
          != std::string::npos);
    CHECK(TypeDeclText<KeyMap>::make(sig).key() == WritKey::of<BigInt>());

    uint64_t uuid = TypeHash<UUID>::Value;
    auto sig2 = make_datatype_signature(KeyMap(WritKey(uuid), WritDoc()));
    CHECK(ok(writ_key_of_declaration(sig2.declaration(), 0)) == WritKey(uuid));

    // Without the key type: an undeclared key.
    CHECK(TypeDeclText<KeyMap>::make(make_datatype_signature<KeyMap>()).key() == WritKey());

    // A Set's and a Multimap's, the same way.
    auto sig3 = make_datatype_signature(KeySet(WritKey::of<Varchar>()));
    CHECK(sig3.name() == "memoria::Set<memoria::WritKey>");
    CHECK(TypeDeclText<KeySet>::make(sig3).key() == WritKey::of<Varchar>());
    auto sig4 = make_datatype_signature(KeyMultimap(WritKey::of<Double>(), UBigInt()));
    CHECK(sig4.name() == "memoria::Multimap<memoria::WritKey, memoria::UBigInt>");
    CHECK(TypeDeclText<KeyMultimap>::make(sig4).key() == WritKey::of<Double>());

    CHECK(error_code(writ_key_of_declaration("memoria::Map<memoria::BigInt, memoria::WritDoc>", 0).error())
          == ErrorCode::PARSE_ERROR);
    CHECK(error_code(writ_key_of_declaration("memoria::Map<memoria::WritKey(1,2), memoria::WritDoc>", 0).error())
          == ErrorCode::PARSE_ERROR);
}

TEST_CASE("writ keys: a Map of Writ keys", "[writ-key]")
{
    Values v;
    auto store = create_memory_store();

    // Created with a key type, an ordered one.
    {
        (void)(store->write([&](auto& snp) {
            CHECK(error_of([&]{ create(snp, KeyMap(), ctr_id(1)); }) == code(ErrorCode::INVALID_ARGUMENT));
            CHECK(error_of([&]{ create(snp, KeyMap(WritKey::of<WritDoc>(), WritDoc()), ctr_id(1)); })
                  == code(ErrorCode::INVALID_ARGUMENT));
            snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
        }));
    }

    const auto& dbl = datatype_of<Double>();
    const auto& str = datatype_of<Varchar>();
    auto value = doc_words(1);
    auto other = key(str, v.s("1.5"));
    value_or_throw(store->write([&](auto& snp) {
        auto map = create(snp, KeyMap(WritKey::of<Double>(), WritDoc()), ctr_id(2));

        CHECK_FALSE(map->upsert_key(key(dbl, v.d(1.5)), doc_view(value)));
        CHECK(map->upsert_key(key(dbl, v.d(1.5)), doc_view(value)));

        // A key of another type is refused, before a mutation: in an update, a
        // removal, a search.
        CHECK(error_of([&]{ map->upsert_key(other, doc_view(value)); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&]{ map->remove_key(other); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&]{ map->find(other); }) == code(ErrorCode::INVALID_ARGUMENT));
        // The snapshot is usable.
        CHECK(map->size() == 1);
        CHECK(map->find(key(dbl, v.d(1.5)))->is_found(key(dbl, v.d(1.5))));

        // A batch: integers converted to doubles as they are appended.
        std::vector<std::vector<uint64_t>> docs;
        for (int c = 0; c < 200; c++) {
            docs.push_back(doc_words(c));
        }
        map->append([&](auto& input) {
            for (int c = 0; c < 200; c++) {
                input.keys().append(v.i(c + 10));
                input.values().append(doc_view(docs[static_cast<size_t>(c)]));
            }
            return true;
        });
        CHECK(map->size() == 201);

        auto ii = map->find(key(dbl, v.d(15.0)));
        CHECK(ii->is_found(key(dbl, v.i(15))));

        // A value that is not of the key type fails the batch, not the
        // snapshot: what the batch inserted before is removed.
        CHECK(error_of([&]{
            map->append([&](auto& input) {
                input.keys().append(v.s("not a double"));
                input.values().append(doc_view(value));
                return true;
            });
        }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(map->size() == 201);

        // In the third buffer, after two buffers of keys inserted at the start
        // (they are removed by position). Keys out of order are refused by
        // the container itself (api/common/ordered_batch.hpp).
        int calls = 0;
        CHECK(error_of([&]{
            map->prepend([&](auto& input) {
                if (++calls == 3) {
                    input.keys().append(v.i(1));
                    input.keys().append(v.s("not a double"));
                    return true;
                }
                for (int c = 0; c < 300; c++) {
                    input.keys().append(v.i(-100000 + (calls - 1) * 300 + c));
                    input.values().append(doc_view(value));
                }
                return false;
            });
        }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(calls == 3);
        CHECK(map->size() == 201);
        CHECK(map->find(key(dbl, v.d(1.5)))->is_found(key(dbl, v.d(1.5))));
        for (int c = 0; c < 200; c++) {
            REQUIRE(map->find(key(dbl, v.i(c + 10)))->is_found(key(dbl, v.i(c + 10))));
        }
        map->upsert_key(key(dbl, v.d(-1.0)), doc_view(value));
        CHECK(map->size() == 202);
    }));

    // The keys in order, of the key type.
    value_or_throw(store->write([&](auto& snp) {
        auto map = create(snp, KeyMap(WritKey::of<Double>(), WritDoc()), ctr_id(3));
        for (int c = 200; c > 0; c--) {
            map->upsert_key(key(dbl, v.i(c * 7 % 201)), doc_view(value));
        }
        snp.set_as_master();
    }));

    // Reopened: the key type is the container's.
    (void)(store->write([&](auto& snp2) {
        auto map2 = find<KeyMap>(snp2, ctr_id(3));
        CHECK(map2->size() == 200);
        CHECK(error_of([&]{ map2->find(other); }) == code(ErrorCode::INVALID_ARGUMENT));

        double prev = -1;
        size_t n = 0;
        map2->for_each([&](auto k, auto) {
            double d = from_writ<Double>(writ_key_value(k)).value();
            CHECK(d > prev);
            prev = d;
            n++;
        });
        CHECK(n == 200);
        snp2.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("writ keys: a Set of Writ keys", "[writ-key]")
{
    Values v;
    auto store = create_memory_store();

    {
        (void)(store->write([&](auto& snp) {
            CHECK(error_of([&]{ create(snp, KeySet(), ctr_id(1)); }) == code(ErrorCode::INVALID_ARGUMENT));
            snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
        }));
    }

    const auto& big = datatype_of<BigInt>();
    const auto& str = datatype_of<Varchar>();
    auto other = key(str, v.s("-5"));
    value_or_throw(store->write([&](auto& snp) {
        auto set = create(snp, KeySet(WritKey::of<BigInt>()), ctr_id(2));

        CHECK_FALSE(set->upsert(key(big, v.i(-5))));
        CHECK(set->upsert(key(big, v.i(-5))));

        // A key of another type is refused before a mutation.
        CHECK(error_of([&]{ set->upsert(other); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&]{ set->remove(other); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&]{ set->contains(other); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&]{ set->find(other); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&]{ set->insert(other, [](auto&) { return true; }); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(set->size() == 1);
        CHECK(set->contains(key(big, v.i(-5))));

        // A batch: values converted as they are appended (unsigned to BigInt).
        set->append([&](auto& input) {
            for (uint64_t c = 0; c < 300; c++) {
                input.append(v.u(c));
            }
            return true;
        });
        CHECK(set->size() == 301);
        CHECK(set->contains(key(big, v.i(299))));

        // Out of the key type's range: the batch fails, the snapshot does not.
        CHECK(error_of([&]{
            set->append([&](auto& input) {
                input.append(v.u(std::numeric_limits<uint64_t>::max()));
                return true;
            });
        }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(set->size() == 301);

        // After buffers inserted: they are removed.
        int calls = 0;
        CHECK(error_of([&]{
            set->append([&](auto& input) {
                for (uint64_t c = 0; c < 500; c++) {
                    input.append(v.u(1000 + uint64_t(calls) * 1000 + c));
                }
                if (++calls == 4) {
                    input.append(v.s("not an integer"));
                }
                return false;
            });
        }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(calls == 4);
        CHECK(set->size() == 301);
        CHECK_FALSE(set->contains(key(big, v.i(1000))));
        CHECK(set->contains(key(big, v.i(299))));
        CHECK_FALSE(set->upsert(key(big, v.i(1000))));
        CHECK(set->size() == 302);
    }));

    // Keys in order, removed by key.
    value_or_throw(store->write([&](auto& snp) {
        auto set = create(snp, KeySet(WritKey::of<BigInt>()), ctr_id(3));
        for (int c = 0; c < 500; c++) {
            set->upsert(key(big, v.i(int64_t(c * 7 % 500) - 250)));
        }
        CHECK(set->remove(key(big, v.i(0))));
        CHECK_FALSE(set->remove(key(big, v.i(0))));
        snp.set_as_master();
    }));

    (void)(store->write([&](auto& snp2) {
        auto set2 = find<KeySet>(snp2, ctr_id(3));
        CHECK(set2->size() == 499);
        CHECK(error_of([&]{ set2->contains(other); }) == code(ErrorCode::INVALID_ARGUMENT));

        int64_t prev = std::numeric_limits<int64_t>::min();
        size_t n = 0;
        set2->for_each([&](auto k) {
            int64_t i = from_writ<BigInt>(writ_key_value(k)).value();
            CHECK(i > prev);
            prev = i;
            n++;
        });
        CHECK(n == 499);

        // read_to(): the keys as a batch of the key type.
        BatchDTBuffer<WritKey> buffer;
        set2->read_to(buffer, 10, 20);
        REQUIRE(buffer.size() == 20);
        CHECK(buffer.key_type() == &big);
        CHECK(from_writ<BigInt>(writ_key_value(buffer.get(0))).value() == -240);
        snp2.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("writ keys: a Multimap of Writ keys", "[writ-key]")
{
    Values v;
    auto store = create_memory_store();

    {
        (void)(store->write([&](auto& snp) {
            CHECK(error_of([&]{ create(snp, KeyMultimap(WritKey::of<WritDoc>(), UBigInt()), ctr_id(1)); })
                  == code(ErrorCode::INVALID_ARGUMENT));
            snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
        }));
    }

    const auto& str = datatype_of<Varchar>();
    const auto& big = datatype_of<BigInt>();
    auto other = key(big, v.i(7));
    auto k7 = key(str, v.s("key-007"));
    value_or_throw(store->write([&](auto& snp) {
        auto mm = create(snp, KeyMultimap(WritKey::of<Varchar>(), UBigInt()), ctr_id(2));

        auto doc = [](int64_t i) {
            auto d = *writ::WritCtr::make(256);
            d.set_root(*d.make_int(i));
            return d;
        };

        for (int c = 0; c < 100; c++) {
            auto k = key(str, v.s(fmt::format("key-{:03}", c * 37 % 100)));
            CHECK_FALSE(ok(writ_upsert(*mm, k.view(), doc(c))));
        }
        CHECK(ok(writ_upsert(*mm, key(str, v.s("key-007")).view(), doc(-7))));
        CHECK(mm->size() == 100);

        // A key of another type is refused before a mutation.
        CHECK_FALSE(writ_upsert(*mm, other.view(), doc(1)));
        CHECK(error_of([&]{ mm->remove(other); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&]{ mm->remove_all(k7, other); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&]{ mm->remove_from(other); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&]{ mm->remove_before(other); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&]{ mm->contains(other); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&]{ mm->find_key(other); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(mm->size() == 100);

        // A key in a batch of another type is refused as it is appended.
        CHECK(error_of([&]{
            mm->append_entries([&](auto& input) {
                input.symbols().append_run(0, 1);
                input.keys().append(other.view());
                return true;
            });
        }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(mm->size() == 100);

        // After keys and their values were inserted.
        int calls = 0;
        CHECK(error_of([&]{
            mm->append_entries([&](auto& input) {
                if (++calls == 3) {
                    input.symbols().append_run(0, 1);
                    input.keys().append(other.view());
                    return true;
                }
                for (uint64_t c = 0; c < 50; c++) {
                    input.symbols().append_run(0, 1);
                    input.keys().append(v.s(fmt::format("zz-{}-{:03}", calls, c)));
                    input.symbols().append_run(1, 100);
                    for (uint64_t d = 0; d < 100; d++) {
                        input.values().append(d);
                    }
                }
                return false;
            });
        }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(calls == 3);
        CHECK(mm->size() == 100);
        CHECK_FALSE(mm->contains(key(str, v.s("zz-1-000"))));

        // An upsert whose producer fails leaves the key's document.
        CHECK_THROWS_AS(
            mm->upsert(k7, [&](auto& input) {
                input.symbols().append_run(0, 1);
                input.keys().append(k7.view());
                input.symbols().append_run(1, 1);
                input.values().append(uint64_t(1));
                throw std::runtime_error("the producer fails");
                return true;
            }), std::runtime_error);

        {
            // A document read in place, released before the leaf changes (Q-R18).
            auto found = ok(writ_find(*mm, k7.view()));
            REQUIRE(found);
            CHECK(writ::Object(found->root(), nullptr).as_i64() == -7);
        }
        CHECK(mm->size() == 100);

        // Removals by key range: [key-010, key-020).
        CHECK(mm->remove(k7));
        CHECK(mm->remove_all(key(str, v.s("key-010")), key(str, v.s("key-020"))));
        CHECK(mm->size() == 89);
        snp.set_as_master();
    }));

    (void)(store->write([&](auto& snp2) {
        auto mm2 = find<KeyMultimap>(snp2, ctr_id(2));
        CHECK(mm2->size() == 89);
        CHECK_FALSE(mm2->contains(k7));
        CHECK_FALSE(mm2->contains(key(str, v.s("key-015"))));
        CHECK(error_of([&]{ mm2->contains(other); }) == code(ErrorCode::INVALID_ARGUMENT));
        for (int c = 20; c < 100; c++) {
            auto k = key(str, v.s(fmt::format("key-{:03}", c)));
            auto d = ok(writ_find(*mm2, k.view()));
            REQUIRE(d);
            CHECK(writ::Object(d->root(), nullptr).as_i64() == int64_t(c * 73 % 100));
        }
        snp2.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("writ keys: a Multimap's keys removed by position", "[writ-key]")
{
    Values v;
    auto store = create_memory_store();
    const auto& big = datatype_of<BigInt>();
    value_or_throw(store->write([&](auto& snp) {
        auto mm = create(snp, KeyMultimap(WritKey::of<BigInt>(), UBigInt()), ctr_id(1));

        std::vector<uint64_t> values(30, 7);
        for (int c = 0; c < 100; c++) {
            mm->upsert(key(big, v.i(c)), Span<const uint64_t>(values.data(), values.size()));
        }

        // A batch of keys out of order is refused by the container
        // (api/common/ordered_batch.hpp), and changes nothing.
        CHECK(error_of([&]{
            mm->append_entries([&](auto& input) {
                for (int c = 0; c < 400; c++) {
                    input.symbols().append_run(0, 1);
                    input.keys().append(v.i(-c));
                    input.symbols().append_run(1, 30);
                    input.values().append(Span<const uint64_t>(values.data(), values.size()));
                }
                return true;
            });
        }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(mm->size() == 100);

        // Before key 50, only keys between 49 and 50: none fit.
        CHECK(error_of([&]{
            mm->insert_entries(key(big, v.i(50)), [&](auto& input) {
                input.symbols().append_run(0, 1);
                input.keys().append(v.i(60));
                input.symbols().append_run(1, 1);
                input.values().append(Span<const uint64_t>(values.data(), 1));
                return true;
            });
        }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(mm->size() == 100);

        // Keys after the container's, removed by position.
        mm->append_entries([&](auto& input) {
            for (int c = 0; c < 400; c++) {
                input.symbols().append_run(0, 1);
                input.keys().append(v.i(100 + c));
                input.symbols().append_run(1, 30);
                input.values().append(Span<const uint64_t>(values.data(), values.size()));
            }
            return true;
        });
        CHECK(mm->size() == 500);

        // A range out of bounds is refused before a mutation.
        CHECK(error_of([&]{ mm->remove_keys(100, 501); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(error_of([&]{ mm->remove_keys(10, 5); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(mm->size() == 500);

        mm->remove_keys(100, 500);
        CHECK(mm->size() == 100);
        CHECK_FALSE(mm->contains(key(big, v.i(100))));
        mm->remove_keys(10, 10);
        CHECK(mm->size() == 100);

        // A range in the middle, with the values.
        for (int c = 0; c < 100; c++) {
            REQUIRE(mm->contains(key(big, v.i(c))));
        }
        mm->remove_keys(20, 30);
        CHECK(mm->size() == 90);
        CHECK_FALSE(mm->contains(key(big, v.i(25))));
        CHECK(mm->contains(key(big, v.i(30))));
        auto vv = mm->find_key(key(big, v.i(30)))->values_chunk();
        CHECK(vv->size() == 30);

        snp.set_as_master();
    }));
    (void)(store->write([&](auto& snp2) {
        auto mm2 = find<KeyMultimap>(snp2, ctr_id(1));
        CHECK(mm2->size() == 90);
        snp2.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// C16 (docs/sql-engine-design.md, 12.1): an image's root read in place, its
// objects where they are, whether the image is 8-aligned or copied to be.
TEST_CASE("writ documents: an image read in place", "[writ-key]")
{
    Values v;
    auto* arr = ok(writ::ObjectArray::create(v.doc.arena(), 3));
    REQUIRE(arr->push_back(v.i(-7), v.doc.arena()));
    REQUIRE(arr->push_back(v.s("a string of some length"), v.doc.arena()));
    REQUIRE(arr->push_back(v.d(2.5), v.doc.arena()));
    writ::AnyVal root;
    root.set_ref(arr);
    v.doc.set_root(root);

    auto image = ok(writ_image(v.doc));
    const auto bytes = writ_image_bytes(image);
    REQUIRE(bytes.size() % sizeof(uint64_t) == 0);
    std::vector<uint64_t> words(bytes.size() / sizeof(uint64_t));
    std::memcpy(words.data(), bytes.data(), bytes.size());

    auto check = [&](std::span<const uint64_t> image_words) {
        std::vector<uint64_t> buffer;
        const auto aligned = writ_image_aligned(image_words, buffer);
        CHECK(reinterpret_cast<uintptr_t>(aligned.data()) % 8 == 0);
        const writ::AnyVal r = ok(writ_image_root(aligned));
        CHECK(writ::writ_equal(r, root));
    };
    check(words);

    // Misaligned: the words one byte on.
    std::vector<uint8_t> raw(bytes.size() + 1);
    std::memcpy(raw.data() + 1, bytes.data(), bytes.size());
    check({reinterpret_cast<const uint64_t*>(raw.data() + 1), words.size()});

    CHECK(ok(writ_image_root({})).is_null());

    // Words that are not an image (M-R20): refused, not read.
    // The image cut short: its root's references point past its end.
    REQUIRE(words.size() > 4);
    std::vector<uint64_t> cut(words.begin(), words.begin() + 4);
    CHECK(!writ_image_root(cut));
}

// WritKeyView::compare's tuple path (integers and strings compared in place)
// orders as writ_order: random tuples of every class of element.
TEST_CASE("writ keys: tuples compare as writ_order", "[writ-key]")
{
    Values v;
    std::mt19937_64 rng(12345);
    auto element = [&](auto& self, int depth) -> writ::AnyVal {
        switch (rng() % (depth > 1 ? 9 : 10)) {
            case 0: return writ::AnyVal{};
            case 1: return v.i(int64_t(rng() % 7) - 3);
            case 2: return v.i(int64_t(rng() % 3) + (int64_t(1) << 60));      // an I64, not a pod
            case 3: return v.u(uint64_t(rng() % 3) + (uint64_t(1) << 63));
            case 4: return v.d(double(int64_t(rng() % 7) - 3) / 2);
            case 5: return v.s(std::string(rng() % 3, char('a' + rng() % 3)));
            case 6: return v.b(rng() % 2);
            case 7: return v.i(-int64_t(rng() % 3) - (int64_t(1) << 60));
            case 8: return v.s(std::string(1, char('a' + rng() % 2)) + "xyz");
            default: {
                auto* arr = ok(writ::ObjectArray::create(v.doc.arena(), 3));
                const size_t n = rng() % 3;
                for (size_t c = 0; c < n; c++) {
                    REQUIRE(arr->push_back(self(self, depth + 1), v.doc.arena()));
                }
                writ::AnyVal a;
                a.set_ref(arr);
                return a;
            }
        }
    };
    auto tuple = [&] {
        auto* arr = ok(writ::ObjectArray::create(v.doc.arena(), 4));
        const size_t n = rng() % 4;
        for (size_t c = 0; c < n; c++) {
            REQUIRE(arr->push_back(element(element, 1), v.doc.arena()));
        }
        writ::AnyVal a;
        a.set_ref(arr);
        return a;
    };
    const auto& type = datatype_of<WritTuple>();
    std::vector<std::pair<writ::AnyVal, WritKeyImage>> keys;
    for (int c = 0; c < 400; c++) {
        auto t = tuple();
        keys.emplace_back(t, key(type, t));
    }
    size_t compared = 0;
    for (const auto& [a, ka]: keys) {
        for (const auto& [b, kb]: keys) {
            auto o = writ::writ_order(a, b);
            REQUIRE(o.has_value());
            const int c = ka.view().compare(kb.view());
            REQUIRE(c == *o);
            compared++;
        }
    }
    CHECK(compared == 160000);
}

namespace {

WritKeyImage q18_bin_key(const std::vector<uint8_t>& b)
{
    auto doc = *writ::WritCtr::make(4096);
    auto* arr = *writ::TypedArray<uint8_t>::create_from(doc.arena(), b.data(), b.size());
    writ::AnyVal a;
    a.set_ref(arr);
    return value_or_throw(writ_key_image(datatype_of<Binary>(), a));
}

WritKeyImage q18_interval_key(int64_t us, int32_t days, int32_t months)
{
    uint8_t b[16];
    std::memcpy(b, &us, 8);
    std::memcpy(b + 8, &days, 4);
    std::memcpy(b + 12, &months, 4);
    auto doc = *writ::WritCtr::make(256);
    auto v = value_or_throw(detail::dt_user_value(doc.arena(), WritUserCode<Interval>, b));
    return value_or_throw(writ_key_image(datatype_of<Interval>(), v));
}

}

// Q-R18: Binary keys bytewise, then by length (they were by the images'
// words: [1] < [0,1], a set by length first).
TEST_CASE("writ keys: Binary keys in bytewise order (review Q-R18)", "[writ-key]")
{
    CHECK(q18_bin_key({1}).view().compare(q18_bin_key({0, 1}).view()) > 0);
    CHECK(q18_bin_key({0, 1}).view().compare(q18_bin_key({1, 0}).view()) < 0);
    CHECK(q18_bin_key({0}).view().compare(q18_bin_key({0, 0}).view()) < 0);

    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto set = create(snp, KeySet(WritKey::of<Binary>()), ctr_id(30));
        std::mt19937_64 rnd(18);
        std::set<std::vector<uint8_t>> model;
        for (int i = 0; i < 600; i++) {
            std::vector<uint8_t> b(rnd() % 4);
            for (auto& x: b) x = uint8_t(rnd() % 3);
            model.insert(b);
            set->upsert(q18_bin_key(b).view());
        }
        std::vector<std::vector<uint8_t>> expected(model.begin(), model.end());
        std::vector<std::vector<uint8_t>> got;
        set->for_each([&](auto k) {
            auto v = writ_key_value(k);
            const auto* arr = reinterpret_cast<const writ::TypedArray<uint8_t>*>(v.resolve());
            got.emplace_back(arr->data(), arr->data() + arr->size());
        });
        CHECK(got == expected);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// Q-R18: Interval keys equal by their span hash alike (by their bytes they
// did not: an unordered_set of 1 mon, 30 days, 29 days 24h held three).
TEST_CASE("writ keys: equal Interval keys hash alike (review Q-R18)", "[writ-key]")
{
    auto a = q18_interval_key(0, 0, 1), b = q18_interval_key(0, 30, 0), c = q18_interval_key(86400000000ll, 29, 0);
    REQUIRE(a.view() == b.view());
    REQUIRE(a.view() == c.view());
    CHECK(a.view().hash() == b.view().hash());
    CHECK(a.view().hash() == c.view().hash());
    std::unordered_set<WritKeyView> s{a.view(), b.view(), c.view()};
    CHECK(s.size() == 1);
}

// Q-R18: a document of a Real (a boxed f32) is read back (it was written
// 4-aligned, every read refused it: "misaligned ref").
TEST_CASE("writ documents: a Real in a document read back (review Q-R18)", "[writ-key]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto m = create(snp, Map<BigInt, WritDoc>(), ctr_id(31));
        auto mm = create(snp, Multimap<UBigInt, UBigInt>(), ctr_id(32));

        auto d = *writ::WritCtr::make(256);
        auto arr = *d.make_array(4);
        REQUIRE(arr.push_back(value_or_throw(to_writ<Real>(d.arena(), 2.5f))));
        REQUIRE(arr.push_back(value_or_throw(to_writ<Real>(d.arena(), 3.5f))));
        d.set_root(arr.to_anyval());
        REQUIRE(writ_upsert(*m, 1, d));
        REQUIRE(writ_upsert(*mm, 1, d));
        auto check = [&](auto found) {
            REQUIRE(found);
            REQUIRE(*found);
            CHECK(writ::writ_equal((*found)->root(), d.root()));
        };
        check(writ_find(*m, 1));
        check(writ_find(*mm, 1));
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// ------------------------------------------------ M-R8 (docs/memoria-review.md)

namespace {

// [next, next] down `depth` levels to an integer: each array's two slots
// point to the one below.
writ::AnyVal shared_chain(writ::Arena& arena, int depth)
{
    writ::AnyVal below = writ::AnyVal::pod_bool(true, uint8_t(writ::tc::WA_BOOL));
    for (int c = 0; c < depth; c++) {
        auto* arr = ok(writ::ObjectArray::create(arena, 2));
        REQUIRE(arr->push_back(below, arena));
        REQUIRE(arr->push_back(below, arena));
        writ::AnyVal a;
        a.set_ref(arr);
        below = a;
    }
    return below;
}

}

TEST_CASE("M-R8: a tuple key image that shares objects is refused", "[writ-key][memoria-review]")
{
    // The order's and the hash's walks double at each level: 60 levels took
    // 2^60 steps in the key check, on the store's thread.
    const auto& type = datatype_of<WritTuple>();
    auto builder = ok(WritKeyBuilder::make(64 * 1024));

    auto* arena = ok(builder.start(64 * 1024));
    auto deep = builder.finish(type, shared_chain(*arena, 60));
    REQUIRE(!deep);
    CHECK(error_code(deep.error()) == ErrorCode::INVALID_ARGUMENT);

    // A shorter one, built by hand (without the builder's check) and checked
    // as a stored key: 255 objects reached in an image of a few dozen words.
    // (Sharing that does not multiply the walk past the image's size passes:
    // it costs no more than a tree of that size.)
    auto doc = *writ::WritCtr::make(4096, writ::ArenaMode::GrowableSingleChunk);
    doc.set_root(shared_chain(doc.arena(), 8));
    REQUIRE(doc.arena().pad_to_word());
    WritKeyView view(reinterpret_cast<const uint64_t*>(doc.blob_data()), doc.blob_size() / sizeof(uint64_t));
    auto checked = writ_key_check(type, view);
    REQUIRE(!checked);
    CHECK(error_code(checked.error()) == ErrorCode::INVALID_ARGUMENT);
}

// Datatype::parse() refuses an argument that is not a number (31xyz): the
// reviewer's candidate did not reproduce; kept as a test.
TEST_CASE("M-R8: a WritKey declaration's argument is digits and an integer suffix", "[writ-key][memoria-review]")
{
    CHECK(ok(writ_key_of_declaration("memoria::Map<memoria::WritKey(31ull), memoria::WritDoc>", 0)) == WritKey(31));
    CHECK(ok(writ_key_of_declaration("memoria::Map<memoria::WritKey(31), memoria::WritDoc>", 0)) == WritKey(31));
    auto bad = writ_key_of_declaration("memoria::Map<memoria::WritKey(31xyz), memoria::WritDoc>", 0);
    CHECK((!bad && error_code(bad.error()) == ErrorCode::PARSE_ERROR));
}

TEST_CASE("M-R8: a builder's value that outgrew start()'s reserve is refused", "[writ-key][memoria-review]")
{
    const auto& type = datatype_of<Varchar>();
    auto builder = ok(WritKeyBuilder::make(64));
    auto* arena = ok(builder.start(64));
    auto small = ok(detail::dt_make_str(*arena, "x"));
    auto big = ok(detail::dt_make_str(*arena, std::string(64 * 1024, 'y')));   // moves the chunk
    (void)big;
    auto r = builder.finish(type, small);
    REQUIRE(!r);
    CHECK(error_code(r.error()) == ErrorCode::INVALID_ARGUMENT);
}

// M-R16: an edited document's arena keeps what it no longer reaches. AS_IS
// (the default) writes it with the document; COMPACT writes only what the
// root reaches, so a value removed by the edit is not in the store.
TEST_CASE("M-R16: WritImageMode::COMPACT writes no dead content", "[writ-key][memoria-review]")
{
    using Docs = Map<BigInt, WritDoc>;
    auto doc = *writ::WritCtr::make(4096);
    auto root = *doc.make_object_map(4);
    REQUIRE(root.put("name", doc.make_string("order 1")->to_anyval()));
    REQUIRE(root.put("secret", doc.make_string("SECRET-0123456789")->to_anyval()));
    doc.set_root(root.to_anyval());
    REQUIRE(root.put("secret", doc.make_string("removed")->to_anyval()));
    // An image is whole words: one that ends inside a word is compactified
    // in either mode. A pad until it ends on a word.
    for (size_t k = 1; doc.blob_size() % sizeof(uint64_t) != 0 && k < 64; k++) {
        REQUIRE(root.put("pad", doc.make_string(std::string(k, 'p'))->to_anyval()));
    }
    REQUIRE(doc.blob_size() % sizeof(uint64_t) == 0);
    REQUIRE(doc.arena().chunk_count() == 1);

    auto has_secret = [](std::span<const uint8_t> bytes) {
        std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        return text.find("SECRET-0123456789") != std::string_view::npos;
    };
    const size_t compact_size = ok(writ::compactify(doc)).blob_size();

    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Docs(), ctr_id(31));
        CHECK_FALSE(ok(writ_upsert(*map, 1, doc)));
        CHECK_FALSE(ok(writ_upsert(*map, 2, doc, WritImageMode::COMPACT)));

        auto as_is = ok(writ_find(*map, 1));
        auto compact = ok(writ_find(*map, 2));
        REQUIRE(as_is);
        REQUIRE(compact);
        CHECK(has_secret(writ_image_bytes(*as_is)));
        CHECK_FALSE(has_secret(writ_image_bytes(*compact)));
        CHECK(writ_image_bytes(*compact).size() == compact_size);
        CHECK(writ_image_bytes(*compact).size() < writ_image_bytes(*as_is).size());
        for (auto* d: {&*as_is, &*compact}) {
            auto s = d->root_object().get("secret");
            REQUIRE(s);
            CHECK(s->as_str() == std::optional<std::string_view>("removed"));
        }
    }));
}

// M-R16: with a Logos that refuses writes into borrowed bytes
// (LOGOS_WRIT_BORROWED_READ_ONLY), a document writ_find() reads in place
// cannot change the store's block: put() fails and the block is as it was.
TEST_CASE("M-R16: a document read in place refuses writes", "[writ-key][memoria-review]")
{
    if constexpr (!writ_borrowed_read_only) {
        SKIP("this Logos does not refuse writes into borrowed bytes (no LOGOS_WRIT_BORROWED_READ_ONLY)");
    }
    else {
        using Docs = Map<BigInt, WritDoc>;
        auto doc = *writ::WritCtr::make(4096);
        auto root = *doc.make_object_map(4);
        REQUIRE(root.put("name", doc.make_string("order 1")->to_anyval()));
        doc.set_root(root.to_anyval());

        auto store = create_memory_store();
        (void)(store->write([&](auto& snp) {
            auto map = create(snp, Docs(), ctr_id(32));
            CHECK_FALSE(ok(writ_upsert(*map, 1, doc)));
            WritRead how{};
            auto found = ok(writ_find(*map, 1, &how));
            REQUIRE(found);
            REQUIRE(how == WritRead::IN_PLACE);
            auto bytes = writ_image_bytes(*found);
            const std::vector<uint8_t> before(bytes.begin(), bytes.end());

            // Object only reads; a View made from the root writes.
            writ::MapView map_view(found->root(), found->holder());
            CHECK_FALSE(map_view.put("name", writ::AnyVal::pod(1, uint8_t(writ::tc::WA_BOOL))));
            CHECK_FALSE(map_view.put("added", writ::AnyVal::pod(1, uint8_t(writ::tc::WA_BOOL))));

            auto again = ok(writ_find(*map, 1));
            REQUIRE(again);
            auto after = writ_image_bytes(*again);
            CHECK(std::vector<uint8_t>(after.begin(), after.end()) == before);

            // The same of a multimap's document (its value column, in place).
            auto mm = create(snp, Multimap<UBigInt, UBigInt>(), ctr_id(33));
            CHECK_FALSE(ok(writ_upsert(*mm, 1, doc)));
            WritRead mhow{};
            auto mfound = ok(writ_find(*mm, 1, &mhow));
            REQUIRE(mfound);
            REQUIRE(mhow == WritRead::IN_PLACE);
            auto mbytes = writ_image_bytes(*mfound);
            const std::vector<uint8_t> mbefore(mbytes.begin(), mbytes.end());
            writ::MapView mview(mfound->root(), mfound->holder());
            CHECK_FALSE(mview.put("name", writ::AnyVal::pod(1, uint8_t(writ::tc::WA_BOOL))));
            auto magain = ok(writ_find(*mm, 1));
            REQUIRE(magain);
            auto mafter = writ_image_bytes(*magain);
            CHECK(std::vector<uint8_t>(mafter.begin(), mafter.end()) == mbefore);
        }));
    }
}
