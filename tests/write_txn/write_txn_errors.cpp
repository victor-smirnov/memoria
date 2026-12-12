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

// Compile-fail tests of the write transactions' diagnostics
// (docs/write-transactions.md): each WRITE_TXN_ERROR value is a use of the
// writer API that is gone, and CMakeLists.txt expects its message in the
// compiler's output. Without WRITE_TXN_ERROR the file compiles: write() and
// write_branch_from() are the way.

#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/api/map/map_api.hpp>

#ifndef WRITE_TXN_ERROR
#define WRITE_TXN_ERROR 0
#endif

namespace memoria::write_txn_errors {

using P = CoreApiProfile;
using MapT = Map<BigInt, BigInt>;

[[maybe_unused]] void swmr(ISWMRStore<P>& store, const ApiProfileCtrID<P>& id)
{
#if WRITE_TXN_ERROR == 0
    (void)store.write([&](auto& ctx) { create(ctx, MapT(), id)->upsert_key(1, 1); });
    (void)store.write("b", [&](auto& ctx) { (void)find<MapT>(ctx, id); });
    (void)store.write_branch_from("main", "c", [&](auto& ctx) { return ctx.snapshot_id(); });
#elif WRITE_TXN_ERROR == 1
    auto w = store.begin();
#elif WRITE_TXN_ERROR == 2
    auto w = store.begin("b");
#elif WRITE_TXN_ERROR == 3
    auto w = store.branch_from("main", "c");
#elif WRITE_TXN_ERROR == 5
    (void)store.write([&](auto& ctx) { auto copy = ctx; });
#endif
}

[[maybe_unused]] void swmr_writer(ISWMRStoreWritableSnapshot<P>& w)
{
#if WRITE_TXN_ERROR == 6
    w.commit(ConsistencyPoint::YES);
#elif WRITE_TXN_ERROR == 7
    w.prepare(ConsistencyPoint::YES);
#elif WRITE_TXN_ERROR == 8
    w.rollback();
#else
    (void)w;
#endif
}

[[maybe_unused]] void memory(IMemoryStore<P>& store)
{
#if WRITE_TXN_ERROR == 0
    (void)store.write([&](auto& ctx) { ctx.set_as_master(); });
    (void)store.master()->write([&](auto& ctx) { ctx.set_as_branch("b"); });
#elif WRITE_TXN_ERROR == 9
    auto w = store.master()->branch();
#endif
}

[[maybe_unused]] void memory_writer(IMemoryWritableSnapshot<P>& w)
{
#if WRITE_TXN_ERROR == 10
    w.rollback();
#elif WRITE_TXN_ERROR == 11
    w.commit();
#else
    (void)w;
#endif
}

}

int main() { return 0; }
