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

// kb/versioned-kv.md: an ordered map whose every committed state stays
// readable, with a branch, saved to a file and loaded back.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/memoria.hpp>

#include <cstdio>
#include <string>

using namespace memoria;

namespace {

using Prices = Map<Varchar, Varchar>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;

int failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAILED: %s\n", what);
        failures++;
    }
}

bool has(auto& map, const std::string& key, const std::string& value) {
    auto ii = map->find(key);
    return ii->is_found(key) && ii->current_value() == value;
}

bool lacks(auto& map, const std::string& key) {
    return !map->find(key)->is_found(key);
}

}

int main() {
    InitMemoriaExplicit();

    const CtrID prices_id = CtrID::make_random();
    auto store = create_memory_store();

    // Version 1: a write transaction on a child of the (empty) master: it
    // commits when the lambda returns, and becomes the master.
    auto v1_id = value_or_throw(store->write([&](auto& v1) {
        auto prices = create(v1, Prices(), prices_id);
        prices->upsert_key("apple", "10");
        prices->upsert_key("pear", "7");
        v1.set_as_master();
        return v1.snapshot_id();
    }));
    auto v1 = store->find(v1_id);

    // Version 2 on the master: a change of version 1. Its unchanged nodes are
    // shared with version 1 (copy on write).
    value_or_throw(store->write([&](auto& v2) {
        auto p2 = find<Prices>(v2, prices_id);
        p2->upsert_key("apple", "12");
        p2->remove_key("pear");
        v2.set_as_master();
    }));

    // A branch from version 1: another line of history, named.
    value_or_throw(v1->write([&](auto& what_if) {
        auto p3 = find<Prices>(what_if, prices_id);
        p3->upsert_key("pear", "5");
        what_if.set_as_branch("what-if");
    }));

    // Every committed state stays readable.
    auto old = store->find(v1_id);
    auto p_old = find<Prices>(old, prices_id);
    expect(has(p_old, "apple", "10") && has(p_old, "pear", "7"), "version 1 is as it was committed");

    auto master = store->master();
    auto p_master = find<Prices>(master, prices_id);
    expect(has(p_master, "apple", "12") && lacks(p_master, "pear"), "the master is version 2");

    auto branch = store->find_branch("what-if");
    auto p_branch = find<Prices>(branch, prices_id);
    expect(has(p_branch, "apple", "10") && has(p_branch, "pear", "5"), "the branch has its own change only");

    // The whole store, every version, to a file (when no snapshot is being
    // written), and back.
    store->store("prices.mms");
    auto loaded = load_memory_store("prices.mms");
    auto l_master = loaded->master();
    auto lp_master = find<Prices>(l_master, prices_id);
    auto l_branch = loaded->find_branch("what-if");
    auto lp_branch = find<Prices>(l_branch, prices_id);
    expect(has(lp_master, "apple", "12") && has(lp_branch, "pear", "5"), "the loaded store has every version");

    if (failures == 0) std::puts("versioned-kv: ok");
    return failures == 0 ? 0 : 1;
}
