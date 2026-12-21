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

// kb/embedded-ordered-store.md: an ordered map in a file of an SWMR store,
// committed with a consistency point, closed, opened again and read.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/memoria.hpp>

#include <cstdio>
#include <filesystem>
#include <format>
#include <string>

using namespace memoria;

namespace {

using Orders = Map<Varchar, Varchar>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;

}

int main() {
    InitMemoriaExplicit();

    const std::string file = "orders.mma";
    std::filesystem::remove(file);
    const CtrID orders_id = CtrID::make_random();

    {
        // The file is created with its size, in MiB.
        auto store = create_swmr_store(file, SWMRParams(64));
        value_or_throw(store->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto orders = create(snp, Orders(), orders_id);
            for (int i = 0; i < 10000; i++) {
                orders->upsert_key(std::format("order-{:06}", i), std::format("item-{}", i % 97));
            }
            // Durable at a consistency point: this commit makes one.
        }));
        store->close();
    }

    {
        auto store = open_swmr_store(file);
        if (store->needs_recovery()) {
            std::fputs("FAILED: a clean close needs no recovery\n", stderr);
            return 1;
        }
        // Readers open committed snapshots; there is one writer at a time.
        auto snp = store->open();
        auto orders = find<Orders>(snp, orders_id);
        auto ii = orders->find("order-001234");
        const bool ok = orders->size() == 10000 && ii->is_found("order-001234") &&
                        ii->current_value() == std::format("item-{}", 1234 % 97);
        store->close();
        if (!ok) {
            std::fputs("FAILED: the reopened store does not have what was committed\n", stderr);
            return 1;
        }
    }

    std::puts("embedded-ordered-store: ok");
    return 0;
}
