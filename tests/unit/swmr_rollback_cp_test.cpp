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

// CL2 (docs/msqld-cluster-design.md): every store kind can drop its last
// consistency point and open at the one before it, the OLTP store too (its
// eviction queue releases nothing CP2 reaches); a two-phase prepare leaves
// its head in doubt across a crash, and the open's decision keeps it or drops
// it. The laws, over crash images (the device's bytes, the cache's dirty
// blocks lost): (R1) a rollback opens exactly the state of the previous
// consistency point, commits without one made after the last included, and
// the store checks clean and takes commits after; (R2) a second rollback in
// a row has nothing to return to (CONFLICT); (P1) a head in doubt opens only
// with a decision; kept: the prepared state, dropped: the parent's; an
// inspection reads the parent's; (P2) a two-phase prepare over a head that is
// no consistency point is refused (an abort would lose other commits).

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::store;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Entries = std::map<int64_t, int64_t>;
using StoreP = SharedPtr<ISWMRStore<CoreApiProfile>>;

constexpr uint64_t RegionSize = 64ull << 20;

CtrID map_id() {
    UID256 id(0x0fb5000000000002ull, 0x0fb5000000000002ull, 0x0fb5000000000002ull, 0x0fb5000000000002ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

Entries read(const SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>>& snp)
{
    Entries out;
    auto map = find<MapT>(snp, map_id());
    REQUIRE(map);
    map->for_each([&](auto k, auto v) { out[k] = v; });
    return out;
}

std::string check(const StoreP& st)
{
    std::string errors;
    st->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR) errors += msg.to_std_string() + "; ";
    });
    return errors;
}

// Every commit rewrites 400 keys: the blocks it frees are reused soon.
template <typename Snp>
void change(Snp& snp, int c, Entries& model)
{
    auto map = find<MapT>(snp, map_id());
    for (int64_t k = 0; k < 400; k++) {
        const int64_t key = (k * 7919 + c * 104729) % 20000;
        map->upsert_key(key, key + c);
        model[key] = key + c;
    }
}

void commit(const StoreP& st, int c, ConsistencyPoint cp, Entries& model)
{
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(cp);
        change(snp, c, model);
    }));
}

// The device's bytes now: what a crash leaves (the cache's dirty blocks lost).
struct Image {
    AlignedBuffer bytes{RegionSize};
    explicit Image(const AlignedBuffer& region) {
        std::copy(region.span().begin(), region.span().end(), bytes.span().begin());
    }
};

StoreP open_image(Image& img, SWMRProfileKind kind, const SWMRParams& params)
{
    return open_device_swmr_store(std::make_unique<RamDevice>(img.bytes.span()), kind, params);
}

std::string open_error(Image& img, SWMRProfileKind kind, const SWMRParams& params)
{
    try {
        auto st = open_image(img, kind, params);
        st->close();
        return {};
    }
    catch (const std::exception& e) {
        return e.what();
    }
}

const char* name_of(SWMRProfileKind k)
{
    return k == SWMRProfileKind::COW ? "cow" : k == SWMRProfileKind::COW_LITE ? "cowlite" : "oltp";
}

constexpr SWMRProfileKind Kinds[] = {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP};

}

TEST_CASE("CL2: a store rolls back its last consistency point", "[store][swmr][cl2]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: Kinds) {
        INFO("kind " << name_of(kind));
        AlignedBuffer region(RegionSize);
        auto st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            create(snp, MapT(), map_id());
        }));
        // CP2: two commits without a point, then one.
        commit(st, 1, ConsistencyPoint::NO, model);
        commit(st, 2, ConsistencyPoint::NO, model);
        commit(st, 3, ConsistencyPoint::YES, model);
        const Entries cp2 = model;
        // CP1, then commits without a point that reuse what CP1 freed.
        commit(st, 4, ConsistencyPoint::NO, model);
        commit(st, 5, ConsistencyPoint::YES, model);
        const Entries cp1 = model;
        for (int c = 6; c < 14; c++) commit(st, c, ConsistencyPoint::NO, model);

        Image img(region);
        st.reset();

        {
            // A plain open: the last consistency point.
            Image plain(img.bytes);
            auto s = open_image(plain, kind, SWMRParams());
            CHECK(read(s->open()) == cp1);
            s->close();
        }

        // R1: the previous one, its blocks intact; then commits go on.
        {
            auto s = open_image(img, kind, SWMRParams().rollback_last_consistency_point());
            CHECK(read(s->open()) == cp2);
            const std::string errors = check(s);
            INFO(errors);
            CHECK(errors.empty());
            Entries after = cp2;
            for (int c = 20; c < 26; c++) commit(s, c, c % 2 ? ConsistencyPoint::YES : ConsistencyPoint::NO, after);
            CHECK(read(s->open()) == after);
            s->close();
            auto again = open_image(img, kind, SWMRParams());
            CHECK(read(again->open()) == after);
            CHECK(check(again).empty());
            again->close();
        }
    }
}

TEST_CASE("CL2: a second rollback in a row has nothing to return to", "[store][swmr][cl2]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: Kinds) {
        INFO("kind " << name_of(kind));
        AlignedBuffer region(RegionSize);
        auto st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            create(snp, MapT(), map_id());
        }));
        commit(st, 1, ConsistencyPoint::YES, model);
        commit(st, 2, ConsistencyPoint::YES, model);
        Image img(region);
        st.reset();
        auto s = open_image(img, kind, SWMRParams().rollback_last_consistency_point());
        // A crash right after: the rolled-back state, nothing written since
        // (a close would make a consistency point of its own).
        Image crashed(img.bytes);
        s.reset();
        const std::string e = open_error(crashed, kind, SWMRParams().rollback_last_consistency_point());
        CHECK(e.find("no consistency point before its last one") != std::string::npos);
    }
}

TEST_CASE("CL2: a two-phase prepare's head is in doubt until an open decides", "[store][swmr][cl2]")
{
    introspect::store::init_memoria();
    const UUID mark(0x1234567890abcdefull, 0x0fedcba987654321ull);
    for (SWMRProfileKind kind: Kinds)
    for (bool committed: {false, true}) {
        INFO("kind " << name_of(kind) << (committed ? ", committed" : ", prepared only"));
        AlignedBuffer region(RegionSize);
        auto st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            create(snp, MapT(), map_id());
        }));
        commit(st, 1, ConsistencyPoint::YES, model);
        const Entries parent = model;

        auto w = store::internal::begin(*st);
        change(w, 2, model);
        store::internal::prepare_two_phase(w, mark);
        if (committed) store::internal::commit(w);
        const Entries prepared = model;
        Image img(region);
        if (committed) {
            // The commit published the head: the store reads it.
            CHECK(read(st->open()) == prepared);
        }
        w = {};
        st.reset();

        // P1: no decision, no writable open.
        {
            Image copy(img.bytes);
            const std::string e = open_error(copy, kind, SWMRParams());
            CHECK(e.find("in doubt") != std::string::npos);
        }
        // An inspection presumes the abort.
        {
            Image copy(img.bytes);
            auto s = open_device_swmr_store(std::make_unique<RamDevice>(copy.bytes.span()), kind, SWMRParams().inspect());
            CHECK(read(s->open()) == parent);
        }
        // Kept.
        {
            Image copy(img.bytes);
            UUID seen;
            auto s = open_image(copy, kind, SWMRParams().resolve_in_doubt([&](const UUID& m) { seen = m; return true; }));
            CHECK(seen == mark);
            CHECK(read(s->open()) == prepared);
            CHECK(check(s).empty());
            Entries after = prepared;
            commit(s, 3, ConsistencyPoint::YES, after);
            s->close();
            // The next consistency point has no mark: no decision asked.
            auto again = open_image(copy, kind, SWMRParams());
            CHECK(read(again->open()) == after);
            again->close();
        }
        // Dropped.
        {
            Image copy(img.bytes);
            auto s = open_image(copy, kind, SWMRParams().resolve_in_doubt([](const UUID&) { return false; }));
            CHECK(read(s->open()) == parent);
            const std::string errors = check(s);
            INFO(errors);
            CHECK(errors.empty());
            Entries after = parent;
            commit(s, 4, ConsistencyPoint::YES, after);
            s->close();
            auto again = open_image(copy, kind, SWMRParams());
            CHECK(read(again->open()) == after);
            again->close();
        }
    }
}

TEST_CASE("CL2: a two-phase prepare needs the last consistency point as its parent", "[store][swmr][cl2]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: Kinds) {
        INFO("kind " << name_of(kind));
        AlignedBuffer region(RegionSize);
        auto st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            create(snp, MapT(), map_id());
        }));
        commit(st, 1, ConsistencyPoint::NO, model);
        const Entries before = model;
        auto w = store::internal::begin(*st);
        Entries scratch = model;
        change(w, 2, scratch);
        std::string error;
        try {
            store::internal::prepare_two_phase(w, UUID(1, 2));
        }
        catch (const std::exception& e) {
            error = e.what();
        }
        CHECK(error.find("its parent is not the store's last consistency point") != std::string::npos);
        store::internal::rollback(w);
        w = {};
        CHECK(read(st->open()) == before);
        st->close();
    }
}
