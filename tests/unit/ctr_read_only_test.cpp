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

// The read/write split (docs/ctr-api-design.md, section 9): a container of a
// read-only snapshot is const; its queries, ranges and sources are the
// writable one's, a mutation does not compile.

#include <memoria/api/common/ctr_compose.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/vector/vector_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/memoria.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <random>
#include <ranges>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace memoria;
namespace rng = std::ranges;
namespace vw = std::views;
namespace fs = std::filesystem;

namespace {

using P = CoreApiProfile;
using CtrID = ApiProfileCtrID<P>;
using MapT = Map<Varchar, BigInt>;

using ROMap = CtrSharedPtr<const ICtrApi<MapT, P>>;
using RWMap = CtrSharedPtr<ICtrApi<MapT, P>>;
using ROVec = CtrSharedPtr<const ICtrApi<Vector<UTinyInt>, P>>;
using Entries = std::vector<std::pair<std::string, int64_t>>;

// The read-only snapshot's find gives const containers.
static_assert(std::same_as<decltype(find<MapT>(std::declval<SnpSharedPtr<ISWMRStoreReadOnlySnapshot<P>>>(),
                                               std::declval<const CtrID&>())), ROMap>);
static_assert(std::same_as<decltype(find<MapT>(std::declval<SnpSharedPtr<ISWMRStoreWritableSnapshot<P>>>(),
                                               std::declval<const CtrID&>())), RWMap>);

// Queries, ranges and sources: of both.
template <typename C>
concept Readable = requires(C& c) {
    ctr::entries(c);
    ctr::chunks(c);
    ctr::source(c);
    ctr::get(c, std::string("k"));
    ctr::lower_bound(c, std::string("k"));
    c->size();
    c->find(std::string("k"));
};
static_assert(Readable<ROMap> && Readable<RWMap>);
static_assert(Readable<const RWMap>);       // a const pointer is not a const container

// Mutations: of the writable one only, at L0 and at L3.
template <typename C>
concept Mutable = requires(C& c, Entries& e, RWMap& other) {
    c->upsert_key(std::string("k"), int64_t{1});
    c->remove_key(std::string("k"));
    ctr::append(c, e);
    ctr::prepend(c, e);
    ctr::upsert(c, e);
    ctr::erase(c, uint64_t{0}, uint64_t{1});
    ctr::clear(c);
    ctr::concat(c, other);
};
static_assert(Mutable<RWMap>);
static_assert(!Mutable<ROMap>);
// Each one alone (Mutable is a conjunction).
template <typename C> concept Appendable = requires(C& c, Entries& e) { ctr::append(c, e); };
template <typename C> concept Clearable = requires(C& c) { ctr::clear(c); };
template <typename C> concept KeyRemovable = requires(C& c) { c->remove_key(std::string("k")); };
template <typename C> concept PosInsertable = requires(C& c, std::vector<uint8_t>& v) { ctr::insert(c, uint64_t{0}, v); };
static_assert(!Appendable<ROMap> && Appendable<RWMap>);
static_assert(!Clearable<ROMap>);
static_assert(!KeyRemovable<ROMap>);
static_assert(!PosInsertable<ROVec> && PosInsertable<CtrSharedPtr<ICtrApi<Vector<UTinyInt>, P>>>);

// A read-only container is a source for a writable one.
template <typename W, typename R>
concept SourceOf = requires(W& w, R& r) { ctr::concat(w, r); ctr::append(w, ctr::source(r)); };
static_assert(SourceOf<RWMap, ROMap>);

class TempDir {
    fs::path path_;
public:
    TempDir() {
        std::random_device rd;
        path_ = fs::temp_directory_path() / ("memoria-ro-" + std::to_string(rd()) + std::to_string(::getpid()));
        fs::create_directories(path_);
    }
    ~TempDir() noexcept {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    fs::path operator/(const std::string& name) const { return path_ / name; }
};

std::string skey(int c) { return fmt::format("k{:06}", c); }

}

TEST_CASE("read-only: a committed SWMR snapshot's containers are const and read as the writable ones",
          "[ctr-read-only]")
{
    TempDir dir;
    auto file = dir / "store.mma";
    auto store = create_swmr_store(file.string(), SWMRParams(64));
    const CtrID id = CtrID::make_random();

    using SetT = Set<Varchar>;
    std::vector<std::string> all;
    for (int c = 0; c < 5000; c++) {
        all.push_back(skey(c));
    }
    {
        value_or_throw(store->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            ctr::build(snp, SetT(), id, all);
        }));
    }

    auto ro = store->open();
    auto set = find<SetT>(ro, id);
    static_assert(std::same_as<decltype(set), CtrSharedPtr<const ICtrApi<SetT, P>>>);
    REQUIRE(set);
    CHECK(set->size() == all.size());
    CHECK((ctr::entries(set) | rng::to<std::vector<std::string>>()) == all);
    CHECK(ctr::contains(set, skey(4321)));
    CHECK(ctr::lower_bound(set, std::string("k004321x")).position() == 4322);

    // Its entries into a writable snapshot's container.
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto copy = create(snp, SetT(), CtrID::make_random());
        ctr::append(copy, ctr::source(set, 0, 100));
        CHECK(copy->size() == 100);
    }));
}
