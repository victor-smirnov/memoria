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

// The containers' review (docs/sql-ctr-review.md): Map, Set and Vector at
// the edges of their contracts (docs/ctr-api-design.md).

#include <memoria/api/common/ctr_compose.hpp>
#include <memoria/api/common/ctr_sources.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/vector/vector_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/core/tools/fixed_array.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <functional>
#include <map>
#include <ranges>
#include <set>
#include <string>
#include <vector>

using namespace memoria;
namespace rng = std::ranges;
namespace vw = std::views;

namespace {

using P = CoreApiProfile;
using CtrID = ApiProfileCtrID<P>;
using CtrSizeT = ApiProfileCtrSizeT<P>;

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

std::string error_of(const std::function<void ()>& fn)
{
    try {
        fn();
    }
    catch (const ErrorException& ex) {
        return std::to_string(static_cast<uint64_t>(error_code(ex.error())));
    }
    catch (const std::exception& ex) {
        return ex.what();
    }
    return "none";
}

std::string code(ErrorCode code) {
    return std::to_string(static_cast<uint64_t>(code));
}

std::string lkey(int c) {
    return fmt::format("a-key-long-enough-for-the-heap-{:06}", c);
}

template <typename CtrPtr>
auto entries_of(const CtrPtr& c) {
    return ctr::entries(c) | rng::to<std::vector>();
}

}

// Q-R2: a source of keys made on the fly (a transform's values, not
// references): its keys outlive the use.
TEST_CASE("upsert_sorted() of a source of temporaries", "[ctr-review]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto set = create(snp, Set<Varchar>(), ctr_id(1));
        std::set<std::string> model;
        for (int c = 0; c < 3000; c += 3) {
            set->upsert(U8StringView(lkey(c)));
            model.insert(lkey(c));
        }
        auto src = vw::iota(0, 3000) | vw::transform([](int c) { return lkey(c); });
        for (int c = 0; c < 3000; c++) {
            model.insert(lkey(c));
        }
        ctr::upsert_sorted(set, src);
        std::vector<std::string> got;
        for (const auto& k: entries_of(set)) {
            got.push_back(std::string(k));
        }
        CHECK(got == std::vector<std::string>(model.begin(), model.end()));

        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(2));
        std::map<std::string, std::string> mmodel;
        for (int c = 0; c < 3000; c += 5) {
            map->upsert_key(U8StringView(lkey(c)), U8StringView("old"));
            mmodel[lkey(c)] = "old";
        }
        auto msrc = vw::iota(0, 3000) | vw::transform([](int c) { return std::pair{lkey(c), lkey(c + 1)}; });
        for (int c = 0; c < 3000; c++) {
            mmodel[lkey(c)] = lkey(c + 1);
        }
        ctr::upsert_sorted(map, msrc);
        CHECK((entries_of(map) | rng::to<std::map<std::string, std::string>>()) == mmodel);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// Q-R2: a source out of order where its earlier key is in the container.
TEST_CASE("upsert_sorted() out of order over found keys", "[ctr-review]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto set = create(snp, Set<Varchar>(), ctr_id(3));
        set->upsert(U8StringView("k10"));
        set->upsert(U8StringView("k20"));
        const auto invalid = code(ErrorCode::INVALID_ARGUMENT);
        using Keys = std::vector<std::string>;
        CHECK(error_of([&] { ctr::upsert_sorted(set, Keys{"k20", "k05"}); }) == invalid);
        CHECK(error_of([&] { ctr::upsert_sorted(set, Keys{"k20", "k20"}); }) == invalid);
        CHECK(error_of([&] { ctr::upsert_sorted(set, Keys{"k05", "k20", "k15"}); }) == invalid);

        auto map = create(snp, Map<BigInt, BigInt>(), ctr_id(4));
        map->upsert_key(20, 1);
        CHECK(error_of([&] {
            ctr::upsert_sorted(map, std::vector<std::pair<int64_t, int64_t>>{{20, 2}, {20, 3}});
        }) == invalid);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// Q-R2: keys of FixedArray<16> (no <=>) are checked as the others.
TEST_CASE("a Set<FixedArray<16>> batch out of order", "[ctr-review]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto set = create(snp, Set<FixedArray<16>>(), ctr_id(5));
        FixedArray<16> k1{}, k2{};
        for (int c = 0; c < 16; c++) {
            k1[c] = 1;
            k2[c] = 2;
        }
        const auto invalid = code(ErrorCode::INVALID_ARGUMENT);
        CHECK(error_of([&] { ctr::append(set, std::vector<FixedArray<16>>{k2, k1}); }) == invalid);
        CHECK(error_of([&] { ctr::append(set, std::vector<FixedArray<16>>{k1, k1}); }) == invalid);
        CHECK(set->size() == 0);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// Q-R2: Vector::set() past the end.
TEST_CASE("Vector::set() past the end", "[ctr-review]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto vec = create(snp, Vector<UTinyInt>(), ctr_id(6));
        CHECK(error_of([&] { vec->set(0, 7); }) == code(ErrorCode::INVALID_ARGUMENT));
        ctr::append(vec, vw::repeat(uint8_t{1}, 10));
        CHECK(error_of([&] { vec->set(10, 7); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(vec->size() == 10);
        CHECK(!snp.is_failed());

        auto svec = create(snp, Vector<Varchar>(), ctr_id(7));
        ctr::append(svec, std::vector<std::string>{"a", "b"});
        CHECK(error_of([&] { svec->set(2, U8StringView("c")); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(svec->size() == 2);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// Q-R2: an entry too large for a leaf is refused before the mutation, the
// snapshot usable (as Map's upsert_key()). In a batch it is open.
TEST_CASE("an entry larger than a leaf in a Set, a Vector", "[ctr-review]")
{
    auto store = create_memory_store();
    const std::string huge(1 << 20, 'x');
    {
        (void)(store->write([&](auto& snp) {
            auto set = create(snp, Set<Varchar>(), ctr_id(8));
            set->upsert(U8StringView("a"));
            CHECK(error_of([&] { set->upsert(U8StringView(huge)); }) == code(ErrorCode::INVALID_ARGUMENT));
            CHECK_FALSE(snp.is_failed());
            snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
        }));
    }
    {
        (void)(store->write([&](auto& snp) {
            auto vec = create(snp, Vector<Varchar>(), ctr_id(9));
            ctr::append(vec, std::vector<std::string>{"a"});
            CHECK(error_of([&] { vec->set(0, U8StringView(huge)); }) == code(ErrorCode::INVALID_ARGUMENT));
            CHECK_FALSE(snp.is_failed());
            snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
        }));
    }
}

// Q-R2: with_value()'s function returns a view of the same leaf for a new
// key.
TEST_CASE("Map::with_value() of a new key given another key's value", "[ctr-review]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(11));
        for (int c = 0; c < 20; c += 2) {
            map->upsert_key(U8StringView(lkey(c)), U8StringView(lkey(c) + "-value"));
        }
        map->with_value(U8StringView(lkey(5)), [&](auto) {
            return ctr::get(map, lkey(4));
        });
        auto got = ctr::get(map, lkey(5));
        REQUIRE(got);
        CHECK(std::string(*got) == lkey(4) + "-value");
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// Q-R2: insert(before, ...) with keys already there, or a `before` of
// another type: the API's error.
TEST_CASE("Map::insert() and Set::insert() before a found key", "[ctr-review]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<BigInt, BigInt>(), ctr_id(12));
        map->upsert_key(10, 1);
        const auto res = error_of([&] {
            map->insert(10, [&](auto& b) {
                b.keys().append(int64_t{5});
                b.values().append(int64_t{5});
                return true;
            });
        });
        INFO(res);
        CHECK(res == code(ErrorCode::INVALID_ARGUMENT));
        CHECK_FALSE(snp.is_failed());

        auto set = create(snp, Set<Varchar>(), ctr_id(13));
        set->upsert(U8StringView("k10"));
        const auto res2 = error_of([&] {
            set->insert(U8StringView("k10"), [&](auto& b) {
                b.append(U8StringView("k05"));
                return true;
            });
        });
        INFO(res2);
        CHECK(res2 == code(ErrorCode::INVALID_ARGUMENT));
        CHECK_FALSE(snp.is_failed());
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// Q-R4: long keys (an SQL index's of long strings: a common prefix of 2 KB
// or 4 KB, a distinct tail), upserted one by one and as a batch.
TEST_CASE("Set<Varchar> of long keys", "[ctr-review]")
{
    for (size_t len: {size_t(2040), size_t(3000), size_t(4000)}) {
        INFO("length " << len);
        auto store = create_memory_store();
        (void)(store->write([&](auto& snp) {
            auto set = create(snp, Set<Varchar>(), ctr_id(20));
            std::set<std::string> model;
            for (int c = 0; c < 100; c++) {
                std::string k = std::string(len, 'q') + fmt::format("{:08}", c);
                const auto res = error_of([&] { set->upsert(U8StringView(k)); });
                INFO("key " << c << ": " << res);
                if (res != "none") {
                    CHECK(res == code(ErrorCode::INVALID_ARGUMENT));
                    break;
                }
                model.insert(k);
            }
            CHECK(set->size() == model.size());
            for (const auto& k: model) {
                CHECK(set->contains(U8StringView(k)));
            }
            CHECK_FALSE(snp.is_failed());

            auto set2 = create(snp, Set<Varchar>(), ctr_id(21));
            std::vector<std::string> keys;
            for (int c = 0; c < 100; c++) {
                keys.push_back(std::string(len, 'q') + fmt::format("{:08}", c));
            }
            const auto res = error_of([&] { ctr::append(set2, keys); });
            INFO(res);
            if (res == "none") {
                CHECK(set2->size() == keys.size());
            }
            snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
        }));
    }
}

// Q-R4: keys of the largest length a set takes, many of them with a common
// prefix (branches of four keys), inserted, found, removed.
TEST_CASE("Set<Varchar> of keys of the largest length", "[ctr-review]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        size_t largest = 0;
        {
            auto probe = create(snp, Set<Varchar>(), ctr_id(30));
            for (size_t len = 64; len < 20000; len += 8) {
                const std::string k(len, 'p');
                if (error_of([&] { probe->upsert(U8StringView(k)); }) != "none") {
                    break;
                }
                largest = len;
            }
        }
        INFO("largest " << largest);
        REQUIRE(largest > 256);
        for (int round = 0; round < 2; round++) {
            auto set = create(snp, Set<Varchar>(), ctr_id(31 + round));
            std::set<std::string> model;
            for (int c = 0; c < 400; c++) {
                const int n = round == 0 ? c : (c * 7919) % 400;
                std::string k = std::string(largest - 8, 'q') + fmt::format("{:08}", n);
                REQUIRE(error_of([&] { set->upsert(U8StringView(k)); }) == "none");
                model.insert(k);
            }
            CHECK(set->size() == model.size());
            std::vector<std::string> got;
            for (const auto& k: entries_of(set)) {
                got.push_back(std::string(k));
            }
            CHECK(got == std::vector<std::string>(model.begin(), model.end()));
            int removed = 0;
            for (const auto& k: model) {
                if (removed++ % 3 == 0) {
                    CHECK(set->remove(U8StringView(k)));
                }
            }
            CHECK(set->size() == model.size() - (model.size() + 2) / 3);
        }
        // A batch of them.
        auto set = create(snp, Set<Varchar>(), ctr_id(40));
        std::vector<std::string> keys;
        for (int c = 0; c < 400; c++) {
            keys.push_back(std::string(largest - 8, 'q') + fmt::format("{:08}", c));
        }
        CHECK(error_of([&] { ctr::append(set, keys); }) == "none");
        CHECK(set->size() == keys.size());
        keys.push_back(std::string(largest + 8, 'z'));
        auto set2 = create(snp, Set<Varchar>(), ctr_id(41));
        CHECK(error_of([&] { ctr::append(set2, keys); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(set2->size() == 0);
        CHECK_FALSE(snp.is_failed());
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// Q-R17: next(n) from before the start: the first step is to the first
// entry (it was to the second), in a Map and in a multimap's values.
TEST_CASE("next(n) from before the start", "[ctr-review]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        std::vector<std::pair<int64_t, int64_t>> model;
        for (int64_t i = 0; i < 100000; i++) model.emplace_back(i * 2, i);
        auto map = ctr::build(snp, Map<BigInt, BigInt>(), ctr_id(20), model);
        auto bs = map->seek_entry(0)->prev();
        REQUIRE(bs);
        REQUIRE(bs->is_before_start());
        auto f = bs->next();
        REQUIRE(f);
        CHECK(f->entry_offset() == 0);
        CHECK(bs->next(5)->entry_offset() == 4);
        CHECK(bs->next(0)->is_before_start());
        // A count near 2^64 is past the end, not wrapped into the container.
        auto far = map->seek_entry(10)->next(~CtrSizeT{});
        CHECK((!far || far->is_after_end()));
        if (far) CHECK(far->entry_offset() == 100000);

        auto mm = create(snp, Multimap<UBigInt, UBigInt>(), ctr_id(21));
        std::vector<uint64_t> run(5000);
        for (size_t i = 0; i < run.size(); i++) run[i] = i;
        mm->upsert(10, Span<const uint64_t>(run.data(), run.size()));
        auto vbs = mm->find_key(10)->values_chunk()->next(3)->prev(4);
        REQUIRE(vbs);
        REQUIRE(vbs->is_before_start());
        auto v0 = vbs->next();
        REQUIRE(v0);
        CHECK(v0->entry_offset() == 0);
        CHECK(v0->current_value() == 0u);
        CHECK(vbs->next(7)->current_value() == 6u);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// Q-R17: a multimap's values walked by chunks backwards ends (prev_chunk()
// at a part's start was the chunk itself), and chunk_offset() is the part's
// offset in the run.
TEST_CASE("a multimap's values walked by chunks both ways", "[ctr-review]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto mm = create(snp, Multimap<UBigInt, UBigInt>(), ctr_id(22));
        std::vector<uint64_t> run(50000);
        for (size_t i = 0; i < run.size(); i++) run[i] = i;
        mm->upsert(10, Span<const uint64_t>(run.data(), run.size()));

        std::vector<std::pair<CtrSizeT, size_t>> parts;
        auto c = mm->find_key(10)->values_chunk();
        while (c && !c->is_after_end()) {
            CHECK(c->entry_offset() == c->chunk_offset() + c->entry_offset_in_chunk());
            CHECK(c->current_value() == static_cast<uint64_t>(c->entry_offset()));
            parts.emplace_back(c->chunk_offset(), c->chunk_size());
            c = c->next_chunk();
        }
        REQUIRE(parts.size() > 2);
        CtrSizeT sum{};
        for (auto& [off, size]: parts) {
            CHECK(off == sum);
            sum += size;
        }
        CHECK(sum == 50000);

        // Backwards from the last part's middle: each part's start, then none.
        auto b = mm->find_key(10)->values_chunk()->next(49990);
        size_t steps = 0;
        for (size_t i = parts.size() - 1; i-- > 0;) {
            b = b->prev_chunk();
            REQUIRE(b);
            CHECK(b->entry_offset() == parts[i].first);
            CHECK(b->entry_offset_in_chunk() == 0u);
            steps++;
        }
        CHECK(steps == parts.size() - 1);
        CHECK(!b->prev_chunk());
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// Q-R17: Vector::insert() past the end is refused (it was an append), as
// remove() and set() refuse a position out of range.
TEST_CASE("Vector::insert() past the end", "[ctr-review]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto vec = create(snp, Vector<UTinyInt>(), ctr_id(23));
        ctr::append(vec, vw::repeat(uint8_t{1}, 20000));
        const uint8_t x[3] = {1, 2, 3};
        CHECK(error_of([&] { vec->insert(20005, Span<const uint8_t>(x, 3)); }) == code(ErrorCode::INVALID_ARGUMENT));
        CHECK(vec->size() == 20000);
        CHECK(!snp.is_failed());
        vec->insert(20000, Span<const uint8_t>(x, 3));
        CHECK(vec->size() == 20003);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

// Q-R17: a handle of a container dropped in its snapshot: NOT_FOUND, "has
// been dropped" (it was a null root dereferenced).
TEST_CASE("a container's handle after drop_ctr()", "[ctr-review]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<BigInt, BigInt>(), ctr_id(24));
        map->upsert_key(1, 1);
        REQUIRE(snp.drop_ctr(ctr_id(24)));
        CHECK(error_of([&] { (void)map->size(); }) == code(ErrorCode::NOT_FOUND));
        CHECK(error_of([&] { (void)ctr::contains(map, int64_t{1}); }) == code(ErrorCode::NOT_FOUND));
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}


// ---------------------------------------------------------------- M-R11 (docs/memoria-review.md)

// The pre-check sized its trial leaf at the root's new block size, while
// the split that makes room gives a new leaf the old leaf's size: an entry
// that fits the new size but not the old was taken, failed inside the
// mutation and failed the snapshot.
TEST_CASE("M-R11: an entry larger than the old leaves after set_new_block_size()", "[ctr-review][memoria-review]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto map = create(snp, Map<Varchar, Varchar>(), ctr_id(31));
        map->set_new_block_size(4096);
        for (int c = 0; c < 200; c += 2) {
            map->upsert_key(U8StringView(lkey(c)), U8StringView(lkey(c) + "-value"));
        }
        map->set_new_block_size(65536);
        const std::string big(10000, 'v');
        const auto res = error_of([&] { map->upsert_key(U8StringView(lkey(51)), U8StringView(big)); });
        INFO(res);
        CHECK_FALSE(snp.is_failed());
        if (res.empty()) {
            auto got = ctr::get(map, lkey(51));
            REQUIRE(got);
            CHECK(std::string(*got) == big);
        }
        for (int c = 0; c < 200; c += 2) {
            auto got = ctr::get(map, lkey(c));
            REQUIRE(got);
            CHECK(std::string(*got) == lkey(c) + "-value");
        }
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
