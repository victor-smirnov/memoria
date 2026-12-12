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

template <typename StorePtr>
void record(StorePtr& store, const SnapshotID& id, const std::string& branch, Store& out) {
    auto ro = store->open(id);
    out.committed.push_back(Committed{id, branch, sizes(ro)});
}

// fn in a write transaction committed with `cp`, persistent; returns the
// snapshot's ID.
template <typename Fn>
auto txn(ConsistencyPoint cp, Fn&& fn) {
    return [cp, &fn](auto& snp) {
        snp.set_transient(false);
        snp.set_consistency_point(cp);
        fn(snp);
        return snp.snapshot_id();
    };
}

void build_swmr(Kind kind, Store& out) {
    auto store = kind == Kind::swmr_cow ? create_swmr_store(out.path, SWMRParams(32))
                                        : create_lite_swmr_store(out.path, SWMRParams(32));
    auto id = value_or_throw(store->write(txn(ConsistencyPoint::YES, [&](auto& snp) {
        fill(snp, ctr_a(), "a", 0, 3000, true);
        fill(snp, ctr_b(), "b", 0, 10, true);
        label_a(snp);
    })));
    record(store, id, "main", out);

    id = value_or_throw(store->write(txn(ConsistencyPoint::YES, [&](auto& snp) {
        fill(snp, ctr_a(), "a", 3000, 3500, false);
    })));
    record(store, id, "main", out);

    id = value_or_throw(store->write_branch_from("main", "feature", txn(ConsistencyPoint::YES, [&](auto& snp) {
        fill(snp, ctr_c(), "c", 0, 200, true);
    })));
    record(store, id, "feature", out);

    id = value_or_throw(store->write_branch_from("feature", "feature", txn(ConsistencyPoint::YES, [&](auto& snp) {
        fill(snp, ctr_c(), "c", 200, 300, false);
        fill(snp, ctr_a(), "a-feature", 0, 100, false);
    })));
    record(store, id, "feature", out);

    id = value_or_throw(store->write(txn(ConsistencyPoint::NO, [&](auto& snp) {
        fill(snp, ctr_b(), "b", 10, 50, false);
    })));
    record(store, id, "main", out);
    store->close();
}

void build_lmdb(Store& out) {
    auto store = create_lmdb_store(out.path, 64);
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        fill(snp, ctr_a(), "a", 0, 3000, true);
        fill(snp, ctr_b(), "b", 0, 10, true);
        label_a(snp);
    }));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        fill(snp, ctr_a(), "a", 3000, 3500, false);
    }));
    auto ro = store->open();
    out.committed.push_back(Committed{ro->snapshot_id(), "", sizes(ro)});
}

void build_oltp(Store& out) {
    auto store = create_oltp_store(out.path, SWMRParams(32));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        fill(snp, ctr_a(), "a", 0, 3000, true);
        fill(snp, ctr_b(), "b", 0, 10, true);
        label_a(snp);
    }));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        fill(snp, ctr_a(), "a", 3000, 3500, false);
    }));
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::NO);
        fill(snp, ctr_b(), "b", 10, 50, false);
    }));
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
    // A write transaction on a child of `from`, recorded.
    auto step = [&](auto from, const std::string& branch, auto&& fn) {
        auto id = value_or_throw(from->write([&](auto& snp) {
            fn(snp);
            return snp.snapshot_id();
        }));
        auto ro = store->find(id);
        out.committed.push_back(Committed{id, branch, sizes(ro)});
        return id;
    };

    auto s1 = step(store->master(), "master", [&](auto& snp) {
        fill(snp, ctr_a(), "a", 0, 3000, true);
        fill(snp, ctr_b(), "b", 0, 10, true);
        label_a(snp);
        snp.set_as_master();
    });
    auto s2 = step(store->master(), "master", [&](auto& snp) {
        fill(snp, ctr_a(), "a", 3000, 3500, false);
        snp.set_as_master();
    });
    auto f1 = step(store->find(s1), "feature", [&](auto& snp) {
        fill(snp, ctr_b(), "b-feature", 0, 100, false);
        snp.set_as_branch("feature");
    });
    step(store->find(s2), "master", [&](auto& snp) {
        fill(snp, ctr_c(), "c", 0, 200, true);
        snp.set_as_master();
    });
    step(store->find(f1), "feature", [&](auto& snp) {
        fill(snp, ctr_c(), "c", 0, 300, true);
        snp.set_as_branch("feature");
    });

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
