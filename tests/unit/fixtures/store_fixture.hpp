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

// Small stores of every kind with known content, for the Datascope store relation
// tests and the datascope CTest sessions (tools/datascope/tests). No Catch2 here:
// a failure throws std::runtime_error.
//
// Containers (Set<Varchar>, fixed ids, so outputs are deterministic):
//   a  3000 entries in the first data snapshot, then 3500: a multi-level tree;
//      property label=alpha and reference peer -> b
//   b  10 entries, 50 at the main head (SWMR)
//   c  only on the branch feature: 200, then 300 entries
//
// SWMR (Cow, CowLite): init snapshot, then on main a, b (CP), a += 500 (CP); branch
// feature from main: c (CP), c += 100 and a += 100 (CP); on main b += 40 without a
// consistency point, so close() adds a system snapshot. 7 snapshots in all.
// Memory store: root; s1 = a, b (master); s2 = a += 500 (master); f1 from s1 = b +=
// 100 (branch feature); s3 from s2 = c 200 (master); f2 from f1 = c 300 (feature).
// LMDB: one committed state, a (3500) and b (10).
// OLTP: as LMDB, the head (one linear branch, no history); b += 40 after
// it, uncommitted to a consistency point but made one by close().

#include <memoria/profiles/core_api/core_api_profile.hpp>
#include <memoria/api/store/swmr_store_api.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace memoria::fixture {

using CtrID = ApiProfileCtrID<CoreApiProfile>;
using SnapshotID = ApiProfileSnapshotID<CoreApiProfile>;

enum class Kind { swmr_cow, swmr_cowlite, lmdb, memory, oltp };

// The names introspect::store::to_string(StoreKind) gives.
const char* kind_name(Kind k);
// The kinds with their own history (oltp, the head only, has its own test).
std::vector<Kind> all_kinds();

CtrID ctr_a();
CtrID ctr_b();
CtrID ctr_c();

struct Committed {
    SnapshotID id;
    std::string branch;
    // Sizes of the Set<Varchar> containers as the store reports them right
    // after the commit.
    std::map<CtrID, std::uint64_t> sizes;
};

struct Store {
    Kind kind;
    std::string path;
    std::vector<Committed> committed;   // in commit order
};

// Initializes Memoria (once) and builds the store at `path`, which must not exist.
Store build(Kind kind, const std::string& path);

}
