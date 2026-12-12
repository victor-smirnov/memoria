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

// The laws of write transactions (docs/write-transactions.md, W1-W6) on every
// store: SWMR (Cow, CowLite), OLTP, LMDB, memory.

#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/memoria.hpp>
#include <memoria/fibers/fibers.hpp>

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <filesystem>
#include <functional>
#include <random>
#include <stdexcept>
#include <string>

using namespace memoria;

namespace fs = std::filesystem;

namespace {

using MapT = Map<BigInt, BigInt>;
using Profile = CoreApiProfile;
using CtrID = ApiProfileCtrID<Profile>;
using BasicStorePtr = SharedPtr<IBasicSWMRStore<Profile>>;
using MemoryStorePtr = SharedPtr<IMemoryStore<Profile>>;

void init_memoria()
{
    static bool done = [] {
        InitMemoriaExplicit();
        return true;
    }();
    (void)done;
}

class TempDir {
    fs::path path_;
public:
    TempDir()
    {
        std::random_device rd;
        path_ = fs::temp_directory_path() / ("memoria-wtx-" + std::to_string(rd()) + "-" + std::to_string(::getpid()));
        fs::create_directories(path_);
    }
    ~TempDir() noexcept
    {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    const fs::path& path() const noexcept { return path_; }
};

bool is_conflict(const Error& e) {
    return error_category(e) == ErrorCategory::CONFLICT;
}

// The SWMR family (SWMR, OLTP, LMDB) through IBasicSWMRStore.
struct BasicHarness {
    const char* name;
    std::function<BasicStorePtr(const fs::path&)> make;
    bool waits_on_fibers;   // W6: LMDB's writer lock is the thread's

    BasicStorePtr store;

    template <typename Fn>
    auto write(Fn&& fn) { return store->write(std::forward<Fn>(fn)); }

    // -1: no such container.
    int64_t size(const CtrID& id)
    {
        auto snp = store->open();
        if (!snp->ctr_type_name_for(id)) {
            return -1;
        }
        return find<MapT>(snp, id)->size();
    }
};

// The memory store: a write's snapshot becomes the master.
struct MemoryHarness {
    const char* name;
    std::function<MemoryStorePtr()> make;

    MemoryStorePtr store;

    template <typename Fn>
    auto write(Fn&& fn) {
        return store->write([&](auto& ctx) {
            ctx.set_as_master();
            return fn(ctx);
        });
    }

    int64_t size(const CtrID& id)
    {
        auto snp = store->master();
        auto ctr = find<MapT>(snp, id);
        return ctr ? ctr->size() : -1;
    }
};

template <typename H>
void fill(H& h, const CtrID& id, int64_t n)
{
    auto r = h.write([&](auto& ctx) {
        auto ctr = find_or_create(ctx, MapT(), id);
        for (int64_t k = 0; k < n; k++) {
            ctr->upsert_key(k, k);
        }
    });
    REQUIRE(r);
}

template <typename H>
void check_laws(H& h)
{
    const CtrID id = CtrID::make_random();
    fill(h, id, 10);
    REQUIRE(h.size(id) == 10);

    SECTION("W1, W5: a value commits and is returned") {
        Expected<int> r = h.write([&](auto& ctx) {
            find<MapT>(ctx, id)->upsert_key(100, 1);
            return 42;
        });
        REQUIRE(r);
        CHECK(*r == 42);
        CHECK(h.size(id) == 11);
    }

    SECTION("W1, W5: an Expected value commits") {
        Expected<int> r = h.write([&](auto& ctx) -> Expected<int> {
            find<MapT>(ctx, id)->upsert_key(100, 1);
            return 7;
        });
        REQUIRE(r);
        CHECK(*r == 7);
        CHECK(h.size(id) == 11);
    }

    SECTION("W1, W5: an error rolls back and is returned") {
        Expected<int> r = h.write([&](auto& ctx) -> Expected<int> {
            find<MapT>(ctx, id)->upsert_key(100, 1);
            return make_error(ErrorCode::NOT_FOUND, "the user's error");
        });
        REQUIRE(!r);
        CHECK(error_code(r.error()) == ErrorCode::NOT_FOUND);
        CHECK(h.size(id) == 10);
    }

    SECTION("W1: an exception rolls back and is rethrown") {
        bool caught = false;
        try {
            (void)h.write([&](auto& ctx) {
                find<MapT>(ctx, id)->upsert_key(100, 1);
                throw std::runtime_error("the user's exception");
            });
        }
        catch (const std::runtime_error& ex) {
            caught = std::string(ex.what()) == "the user's exception";
        }
        CHECK(caught);
        CHECK(h.size(id) == 10);
        // The store takes writers again.
        fill(h, id, 12);
        CHECK(h.size(id) == 12);
    }

    SECTION("W1: abort() rolls back and is returned") {
        auto r = h.write([&](auto& ctx) {
            find<MapT>(ctx, id)->upsert_key(100, 1);
            ctx.abort(make_error(ErrorCode::CONFLICT, "aborted"));
        });
        REQUIRE(!r);
        CHECK(h.size(id) == 10);
    }

    SECTION("W2: a handle used after the transaction is refused") {
        CtrSharedPtr<ICtrApi<MapT, Profile>> escaped;
        REQUIRE(h.write([&](auto& ctx) { escaped = find<MapT>(ctx, id); }));
        auto r = catch_as_error([&] { escaped->upsert_key(200, 1); });
        REQUIRE(!r);
        INFO(to_string(r.error()));
        CHECK(is_conflict(r.error()));
        escaped.reset();
        CHECK(h.size(id) == 10);
    }

    SECTION("W3: a mutation from another fiber is refused") {
        Optional<Error> refused;
        REQUIRE(h.write([&](auto& ctx) {
            auto ctr = find<MapT>(ctx, id);
            fibers::fiber other([&] {
                auto r = catch_as_error([&] { ctr->upsert_key(300, 1); });
                if (!r) {
                    refused = std::move(r.error());
                }
            });
            REQUIRE(other.join());
        }));
        REQUIRE(refused);
        CHECK(is_conflict(*refused));
        CHECK(h.size(id) == 10);
    }
}

}

TEST_CASE("Write transactions: laws on the SWMR stores", "[store][write-txn]")
{
    init_memoria();
    BasicHarness kinds[] = {
        {"Cow", [](const fs::path& p) -> BasicStorePtr { return create_swmr_store(U8String((p / "s").string()), SWMRParams(64)); }, true, {}},
        {"CowLite", [](const fs::path& p) -> BasicStorePtr { return create_lite_swmr_store(U8String((p / "s").string()), SWMRParams(64)); }, true, {}},
        {"OLTP", [](const fs::path& p) -> BasicStorePtr { return create_oltp_store(U8String((p / "s").string()), SWMRParams(64)); }, true, {}},
        {"LMDB", [](const fs::path& p) -> BasicStorePtr { return create_lmdb_store(U8String((p / "s.mdb").string()), 64); }, false, {}},
    };
    for (auto& h: kinds) {
        DYNAMIC_SECTION(h.name) {
            TempDir dir;
            h.store = h.make(dir.path());
            check_laws(h);

            SECTION("W4: a write() inside a write() of the same store is refused") {
                Optional<Error> nested;
                REQUIRE(h.write([&](auto&) {
                    auto r = h.write([&](auto&) {});
                    if (!r) {
                        nested = std::move(r.error());
                    }
                }));
                REQUIRE(nested);
                CHECK(is_conflict(*nested));
            }

            if (h.waits_on_fibers) {
                SECTION("W6: a write() on another fiber waits for the running one") {
                    const CtrID id = CtrID::make_random();
                    fill(h, id, 0);
                    std::string order;
                    fibers::fiber a([&] {
                        REQUIRE(h.write([&](auto& ctx) {
                            order += "a";
                            fibers::this_fiber::yield();
                            find<MapT>(ctx, id)->upsert_key(1, 1);
                            order += "A";
                        }));
                    });
                    fibers::fiber b([&] {
                        REQUIRE(h.write([&](auto& ctx) {
                            order += "b";
                            find<MapT>(ctx, id)->upsert_key(2, 2);
                        }));
                    });
                    REQUIRE(a.join());
                    REQUIRE(b.join());
                    CHECK(order == "aAb");
                    CHECK(h.size(id) == 2);
                }
            }
            h.store.reset();
        }
    }
}

TEST_CASE("Write transactions: laws on the memory stores", "[store][write-txn]")
{
    init_memoria();
    MemoryHarness kinds[] = {
        {"Cow", [] { return create_memory_store(); }, {}},
    };
    for (auto& h: kinds) {
        DYNAMIC_SECTION(h.name) {
            h.store = h.make();
            check_laws(h);

            SECTION("W4: store() inside a write() is refused, not hung") {
                TempDir dir;
                Optional<Error> refused;
                REQUIRE(h.write([&](auto&) {
                    auto r = catch_as_error([&] { h.store->store(U8String((dir.path() / "image").string())); });
                    if (!r) {
                        refused = std::move(r.error());
                    }
                }));
                REQUIRE(refused);
                CHECK(is_conflict(*refused));
            }

            SECTION("W4: the memory store's writers are concurrent: a nested write() of another snapshot") {
                const CtrID id = CtrID::make_random();
                REQUIRE(h.write([&](auto&) {
                    auto inner = h.store->write([&](auto& ctx) { create(ctx, MapT(), id)->upsert_key(1, 1); });
                    REQUIRE(inner);
                }));
            }

            SECTION("TxnCtx: set_as_branch() names the committed snapshot") {
                const CtrID id = CtrID::make_random();
                REQUIRE(h.store->write([&](auto& ctx) {
                    create(ctx, MapT(), id)->upsert_key(1, 1);
                    ctx.set_as_branch("feature");
                }));
                auto snp = h.store->find_branch("feature");
                REQUIRE(snp);
                CHECK(find<MapT>(snp, id)->size() == 1);
            }
            h.store.reset();
        }
    }
}
