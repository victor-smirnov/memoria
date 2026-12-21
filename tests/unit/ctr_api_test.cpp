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

// The containers' API (containers-api/include/memoria/api): the contracts
// every container shares, checked on each.

#include <memoria/api/set/set_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/vector/vector_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <string>
#include <vector>

using namespace memoria;

namespace {

using CtrID = ApiProfileCtrID<CoreApiProfile>;

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

std::string key(int c) {
    return fmt::format("k{:05}", c);
}

std::string value(int c) {
    return fmt::format("value-{}-{}", c, std::string(static_cast<size_t>(c % 17), '*'));
}

}

TEST_CASE("Map: the value remove_and_return() returns outlives the removal", "[ctr-api][map]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(1));

        // Owned by the snapshot: changes of the leaf are in place.
        for (int c = 0; c < 10; c++) {
            map->upsert_key(key(c), value(c));
        }

        auto removed = map->remove_and_return(key(4));
        REQUIRE(removed.has_value());
        CHECK(removed.value() == value(4));
        CHECK(map->size() == 9);

        CHECK_FALSE(map->remove_and_return(key(4)).has_value());
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("Map: the value replace_and_return() returns is the previous one", "[ctr-api][map]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(2));

        for (int c = 0; c < 10; c++) {
            map->upsert_key(key(c), value(c));
        }

        auto prev = map->replace_and_return(key(3), std::string("a much longer value than the one it replaces"));
        REQUIRE(prev.has_value());
        CHECK(prev.value() == value(3));

        auto ii = map->find(key(3));
        REQUIRE(ii->is_found(key(3)));
        CHECK(ii->current_value() == "a much longer value than the one it replaces");

        CHECK_FALSE(map->replace_and_return(key(100), std::string("new")).has_value());
        CHECK(map->size() == 11);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("Map: with_value() sees the value it replaces", "[ctr-api][map]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(3));

        for (int c = 0; c < 10; c++) {
            map->upsert_key(key(c), value(c));
        }

        std::string seen;
        map->with_value(key(5), [&](Optional<DTRef<Varchar>> prev) -> Optional<DTRef<Varchar>> {
            seen = std::string(prev.value());
            return Optional<DTRef<Varchar>>{};
        });
        CHECK(seen == value(5));
        CHECK(map->size() == 9);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("Map: with_value() may return the value it got", "[ctr-api][map]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(4));

        for (int c = 0; c < 10; c++) {
            map->upsert_key(key(c), value(c));
        }

        map->with_value(key(5), [&](Optional<DTRef<Varchar>> prev) { return prev; });

        auto ii = map->find(key(5));
        REQUIRE(ii->is_found(key(5)));
        CHECK(ii->current_value() == value(5));
        CHECK(map->size() == 10);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("for_each_remaining() visits the entries from the chunk's one to the end", "[ctr-api][chunk]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(5));
        auto set = create(snp, Set<Varchar>(), ctr_id(6));

        // Several leaves.
        const int n = 3000;
        for (int c = 0; c < n; c++) {
            map->upsert_key(key(c), value(c));
            set->upsert(key(c));
        }
        REQUIRE(map->tree_height() > 1);

        for (int from: {0, 1, 1234, n - 1}) {
            INFO("from " << from);

            int next = from;
            map->find(key(from))->for_each_remaining([&](const auto& k, const auto& v) {
                CHECK(k == key(next));
                CHECK(v == value(next));
                next++;
            });
            CHECK(next == n);

            next = from;
            set->find(key(from))->for_each_remaining([&](const auto& k) {
                CHECK(k == key(next));
                next++;
            });
            CHECK(next == n);
        }

        // From after the end: nothing.
        int visited = 0;
        map->seek_entry(n)->for_each_remaining([&](const auto&, const auto&) { visited++; });
        set->seek_entry(n)->for_each_remaining([&](const auto&) { visited++; });
        CHECK(visited == 0);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("last_entry() is the last entry, or the chunk after the end of an empty container", "[ctr-api][chunk]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(7));
        auto set = create(snp, Set<Varchar>(), ctr_id(8));

        CHECK_FALSE(is_valid_chunk(map->last_entry()));
        CHECK_FALSE(is_valid_chunk(set->last_entry()));
        CHECK(map->last_entry()->is_after_end());
        CHECK(set->last_entry()->is_after_end());

        for (int c = 0; c < 5; c++) {
            map->upsert_key(key(c), value(c));
            set->upsert(key(c));
        }

        REQUIRE(is_valid_chunk(map->last_entry()));
        CHECK(map->last_entry()->current_key() == key(4));
        REQUIRE(is_valid_chunk(set->last_entry()));
        CHECK(set->last_entry()->current_key() == key(4));
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("A mutation of a container of a read-only snapshot is refused", "[ctr-api]")
{
    auto store = create_memory_store();
    auto id = value_or_throw(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(9));
        map->upsert_key(key(1), value(1));
        return snp.snapshot_id();
    }));

    auto ro = store->find(id);
    auto rmap = find<Map<Varchar, Varchar>>(ro, ctr_id(9));
    CHECK(rmap->size() == 1);

    // A committed snapshot's container is const (docs/write-transactions.md,
    // the memory store's read view): a mutation does not compile.
    STATIC_CHECK(std::is_const_v<typename decltype(rmap)::element_type>);
}
