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

#include "store_fixture.hpp"

#include <memoria/api/set/set_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/memoria.hpp>

#include <filesystem>
#include <stdexcept>

namespace memoria::fixture {

namespace {

using SetT = Set<Varchar>;

void init() {
    static bool done = [] {
        InitMemoriaExplicit();
        return true;
    }();
    (void)done;
}

CtrID fixed_id(std::uint64_t k) {
    UID256 id(0x0a11ce0000000000ull + k, 0x0b0b000000000000ull + k, 0x0c0c000000000000ull + k, 0x0d0d000000000000ull + k);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

void require(bool cond, const char* what) {
    if (!cond) throw std::runtime_error(std::string("store fixture: ") + what);
}

template <typename SnpPtr>
void fill(SnpPtr& snp, const CtrID& id, const std::string& prefix, int from, int to, bool create_ctr) {
    auto ctr = create_ctr ? create(snp, SetT(), id) : find<SetT>(snp, id);
    require(static_cast<bool>(ctr), "container not found");
    for (int c = from; c < to; c++) ctr->upsert(prefix + " :: entry " + std::to_string(c));
}

// Container a's property and reference, set where a is created.
template <typename SnpPtr>
void label_a(SnpPtr& snp) {
    auto ctr = snp->find(ctr_a());
    require(static_cast<bool>(ctr), "container a not found");
    ctr->set_ctr_property("label", "alpha");
    ctr->set_ctr_reference("peer", ctr_b());
}

template <typename SnpPtr>
std::map<CtrID, std::uint64_t> sizes(SnpPtr& snp) {
    const U8String set_type = make_datatype_signature<SetT>().name();
    std::map<CtrID, std::uint64_t> out;
    for (const CtrID& id: snp->container_names()) {
        auto type = snp->ctr_type_name_for(id);
        if (!type || *type != set_type) continue;
        auto ctr = find<SetT>(snp, id);
        out[id] = static_cast<std::uint64_t>(ctr->size());
    }
    return out;
}

template <typename StorePtr, typename SnpPtr>
void commit(StorePtr& store, SnpPtr& snp, ConsistencyPoint cp, const std::string& branch, Store& out) {
    snp->set_transient(false);
    snp->commit(cp);
    auto id = snp->snapshot_id();
    auto ro = store->open(id);
    out.committed.push_back(Committed{id, branch, sizes(ro)});
}

void build_swmr(Kind kind, Store& out) {
    auto store = kind == Kind::swmr_cow ? create_swmr_store(out.path, SWMRParams(32))
                                        : create_lite_swmr_store(out.path, SWMRParams(32));
    {
        auto snp = store->begin();
        fill(snp, ctr_a(), "a", 0, 3000, true);
        fill(snp, ctr_b(), "b", 0, 10, true);
        label_a(snp);
        commit(store, snp, ConsistencyPoint::YES, "main", out);
    }
    {
        auto snp = store->begin();
        fill(snp, ctr_a(), "a", 3000, 3500, false);
        commit(store, snp, ConsistencyPoint::YES, "main", out);
    }
    {
        auto snp = store->branch_from("main", "feature");
        fill(snp, ctr_c(), "c", 0, 200, true);
        commit(store, snp, ConsistencyPoint::YES, "feature", out);
    }
    {
        auto snp = store->branch_from("feature", "feature");
        fill(snp, ctr_c(), "c", 200, 300, false);
        fill(snp, ctr_a(), "a-feature", 0, 100, false);
        commit(store, snp, ConsistencyPoint::YES, "feature", out);
    }
    {
        auto snp = store->begin();
        fill(snp, ctr_b(), "b", 10, 50, false);
        commit(store, snp, ConsistencyPoint::NO, "main", out);
    }
    store->close();
}

void build_lmdb(Store& out) {
    auto store = create_lmdb_store(out.path, 64);
    {
        auto snp = store->begin();
        fill(snp, ctr_a(), "a", 0, 3000, true);
        fill(snp, ctr_b(), "b", 0, 10, true);
        label_a(snp);
        snp->commit(ConsistencyPoint::YES);
    }
    {
        auto snp = store->begin();
        fill(snp, ctr_a(), "a", 3000, 3500, false);
        snp->commit(ConsistencyPoint::YES);
    }
    auto ro = store->open();
    out.committed.push_back(Committed{ro->snapshot_id(), "", sizes(ro)});
}

void build_oltp(Store& out) {
    auto store = create_oltp_store(out.path, SWMRParams(32));
    {
        auto snp = store->begin();
        fill(snp, ctr_a(), "a", 0, 3000, true);
        fill(snp, ctr_b(), "b", 0, 10, true);
        label_a(snp);
        snp->commit(ConsistencyPoint::YES);
    }
    {
        auto snp = store->begin();
        fill(snp, ctr_a(), "a", 3000, 3500, false);
        snp->commit(ConsistencyPoint::YES);
    }
    {
        auto snp = store->begin();
        fill(snp, ctr_b(), "b", 10, 50, false);
        snp->commit(ConsistencyPoint::NO);
    }
    store->close();

    // close() made a consistency point, the only snapshot an open has.
    store = open_oltp_store(out.path);
    auto ro = store->open();
    out.committed.push_back(Committed{ro->snapshot_id(), "main", sizes(ro)});
    ro.reset();
    store->close();
}

void build_memory(Store& out) {
    auto store = create_memory_store();
    auto done = [&](auto& snp, const std::string& branch) {
        snp->commit();
        out.committed.push_back(Committed{snp->uuid(), branch, sizes(snp)});
    };

    auto s1 = store->master()->branch();
    fill(s1, ctr_a(), "a", 0, 3000, true);
    fill(s1, ctr_b(), "b", 0, 10, true);
    label_a(s1);
    done(s1, "master");
    s1->set_as_master();

    auto s2 = store->master()->branch();
    fill(s2, ctr_a(), "a", 3000, 3500, false);
    done(s2, "master");
    s2->set_as_master();

    auto f1 = s1->branch();
    fill(f1, ctr_b(), "b-feature", 0, 100, false);
    done(f1, "feature");
    f1->set_as_branch("feature");

    auto s3 = s2->branch();
    fill(s3, ctr_c(), "c", 0, 200, true);
    done(s3, "master");
    s3->set_as_master();

    auto f2 = f1->branch();
    fill(f2, ctr_c(), "c", 0, 300, true);
    done(f2, "feature");
    f2->set_as_branch("feature");

    store->store(out.path);
}

}

const char* kind_name(Kind k) {
    switch (k) {
        case Kind::swmr_cow: return "swmr-cow";
        case Kind::swmr_cowlite: return "swmr-cowlite";
        case Kind::lmdb: return "lmdb";
        case Kind::memory: return "memory";
        case Kind::oltp: return "oltp";
    }
    return "unknown";
}

std::vector<Kind> all_kinds() { return {Kind::swmr_cow, Kind::swmr_cowlite, Kind::lmdb, Kind::memory}; }

CtrID ctr_a() { return fixed_id(1); }
CtrID ctr_b() { return fixed_id(2); }
CtrID ctr_c() { return fixed_id(3); }

Store build(Kind kind, const std::string& path) {
    init();
    require(!std::filesystem::exists(path), "the store file exists already");
    Store out{kind, path, {}};
    switch (kind) {
        case Kind::swmr_cow:
        case Kind::swmr_cowlite: build_swmr(kind, out); break;
        case Kind::lmdb: build_lmdb(out); break;
        case Kind::memory: build_memory(out); break;
        case Kind::oltp: build_oltp(out); break;
    }
    return out;
}

}
