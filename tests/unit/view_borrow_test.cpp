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

// Views an iterator hands out (DTView, DTSpan) point into its leaf and borrow
// it while any of them is alive: a change of the leaf in place, which shifts
// its zones, panics (MEMORIA_PKD_CHECKS). The views an iterator keeps
// (its current key) are checked when used: zones of the leaf
// must not have shifted since they were taken. A leaf the change copies first
// (copy on write) is not changed, and its views stay valid.

#include <memoria/api/set/set_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <memoria/core/tools/assert.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <string>

using namespace memoria;

#ifdef MEMORIA_PKD_CHECKS

namespace {

using CtrID = ApiProfileCtrID<CoreApiProfile>;

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

}

TEST_CASE("A change of a leaf in place while a view of it is alive panics", "[pkd-ref][view-borrow]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto set = create(snp, Set<Varchar>(), ctr_id(1));

        // The leaf is the snapshot's own now: further changes are in place.
        for (int c = 0; c < 10; c++) {
            set->upsert(fmt::format("k{:03}", 2 * c));
        }

        SECTION("a key")
        {
            auto ii = set->find(std::string("k004"));
            auto key = ii->current_key();
            CHECK(key == "k004");

            AssertionScope scope;
            CHECK_THROWS_AS(set->upsert(std::string("k005")), AssertionFailure);
        }

        SECTION("a span of keys")
        {
            auto ii = set->find(std::string("k004"));
            auto keys = ii->keys();
            CHECK(keys.size() == 10);

            AssertionScope scope;
            CHECK_THROWS_AS(set->upsert(std::string("k005")), AssertionFailure);
        }

        SECTION("views released first")
        {
            auto ii = set->find(std::string("k004"));
            {
                auto key = ii->current_key();
                auto keys = ii->keys();
                CHECK(key == "k004");
            }

            set->upsert(std::string("k005"));
            CHECK(set->size() == 11);
            CHECK(set->contains(std::string("k005")));
        }
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("An iterator's cached views used after a change of its leaf in place panic", "[pkd-ref][view-borrow]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto set = create(snp, Set<Varchar>(), ctr_id(4));
        for (int c = 0; c < 10; c++) {
            set->upsert(fmt::format("k{:03}", 2 * c));
        }

        SECTION("the current key")
        {
            auto ii = set->find(std::string("k004"));
            set->upsert(std::string("k005"));

            AssertionScope scope;
            CHECK_THROWS_AS(ii->current_key(), AssertionFailure);
        }

        SECTION("a span of keys taken again")
        {
            // A chunk keeps no span of its keys: keys() reads the leaf as it is.
            auto ii = set->find(std::string("k004"));
            CHECK(ii->keys().size() == 10);
            set->upsert(std::string("k005"));
            CHECK(ii->keys().size() == 11);
        }

        SECTION("an iterator found after the change")
        {
            set->upsert(std::string("k005"));
            auto ii = set->find(std::string("k004"));
            CHECK(ii->current_key() == "k004");
            CHECK(ii->keys().size() == 11);
        }
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("A Map iterator's cached value used after a change of its leaf in place panics", "[pkd-ref][view-borrow]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(5));
        for (int c = 0; c < 10; c++) {
            map->upsert_key(fmt::format("k{:03}", 2 * c), fmt::format("v{}", c));
        }

        auto ii = map->find(std::string("k004"));
        map->upsert_key(std::string("k005"), std::string("v"));

        AssertionScope scope;
        CHECK_THROWS_AS(ii->current_value(), AssertionFailure);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("A view of a leaf the change copies first stays valid", "[pkd-ref][view-borrow]")
{
    auto store = create_memory_store();
    auto snp1_id = value_or_throw(store->write([&](auto& snp1) {
        auto set1 = create(snp1, Set<Varchar>(), ctr_id(2));
        for (int c = 0; c < 10; c++) {
            set1->upsert(fmt::format("k{:03}", 2 * c));
        }
        return snp1.snapshot_id();
    }));
    auto snp1 = store->find(snp1_id);

    (void)(snp1->write([&](auto& snp2) {
        auto set2 = find<Set<Varchar>>(snp2, ctr_id(2));

        auto ii = set2->find(std::string("k004"));
        auto key = ii->current_key();

        set2->upsert(std::string("k005"));
        CHECK(set2->size() == 11);
        CHECK(key == "k004");

        // The iterator's leaf is the old one, unchanged: its cached key is valid.
        CHECK(ii->current_key() == "k004");
        snp2.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("A Map's values borrow the leaf too", "[pkd-ref][view-borrow]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(3));
        for (int c = 0; c < 10; c++) {
            map->upsert_key(fmt::format("k{:03}", 2 * c), fmt::format("v{}", c));
        }

        auto ii = map->find(std::string("k004"));
        auto value = ii->current_value();
        CHECK(value == "v2");

        AssertionScope scope;
        CHECK_THROWS_AS(map->upsert_key(std::string("k005"), std::string("v")), AssertionFailure);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

#endif
