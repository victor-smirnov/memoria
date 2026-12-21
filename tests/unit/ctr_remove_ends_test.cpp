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

// remove_from() and remove_up_to() of a tree a committed snapshot holds:
// copy on write, so the old snapshot keeps its entries (they changed the
// committed leaf in place, a panic in a copy-on-write store), in every
// SWMR store kind, at positions at and around the leaves' boundaries.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <map>
#include <string>
#include <vector>

using namespace memoria;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Entries = std::map<int64_t, int64_t>;

CtrID map_id() {
    UID256 id(0x0fb4000000000001ull, 0x0fb4000000000001ull, 0x0fb4000000000001ull, 0x0fb4000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

Entries read(const SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>>& snp)
{
    Entries out;
    auto map = find<MapT>(snp, map_id());
    REQUIRE(map);
    map->for_each([&](auto k, auto v) {
        out[k] = v;
    });
    return out;
}

std::string check(const SharedPtr<ISWMRStore<CoreApiProfile>>& st)
{
    std::string errors;
    st->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR) {
            errors += msg.to_std_string() + "; ";
        }
    });
    return errors;
}

// The positions where the leaves begin, and their neighbours.
std::vector<int64_t> positions(const SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>>& snp, int64_t size)
{
    std::vector<int64_t> out{0, 1, size - 1, size};
    auto map = find<MapT>(snp, map_id());
    int n = 0;
    for (auto chunk = map->first_entry(); is_valid_chunk(chunk) && n < 6; chunk = chunk->next_chunk(), n++) {
        int64_t at = chunk->chunk_offset();
        for (int64_t d: {-1, 0, 1}) {
            if (at + d >= 0 && at + d <= size) {
                out.push_back(at + d);
            }
        }
    }
    out.push_back(size / 2);
    return out;
}

}

TEST_CASE("remove_from and remove_up_to copy a committed tree's paths", "[store][swmr]")
{
    introspect::store::init_memoria();
    constexpr int64_t SIZE = 30000;

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        store::AlignedBuffer region(64ull << 20);
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 4ull << 20), kind);

        Entries full;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = create(snp, MapT(), map_id());
                for (int64_t k = 0; k < SIZE; k++) {
                    map->upsert_key(k * 2, k);
                    full[k * 2] = k;
                }
            }));
        }

        const auto cuts = positions(st->open(), SIZE);
        for (int64_t cut: cuts)
        {
            for (bool tail: {true, false})
            {
                INFO("cut " << cut << (tail ? " remove_from" : " remove_up_to"));
                auto reader = st->open();
                Entries expected = full;
                {
                    value_or_throw(st->write([&](auto& snp) {
                        snp.set_consistency_point(ConsistencyPoint::NO);
                        auto map = find<MapT>(snp, map_id());
                        if (tail) {
                            map->remove_from(cut);
                            expected.erase(std::next(expected.begin(), cut), expected.end());
                        }
                        else {
                            map->remove_up_to(cut);
                            expected.erase(expected.begin(), std::next(expected.begin(), cut));
                        }
                    }));
                }
                CHECK(read(st->open()) == expected);
                CHECK(read(reader) == full);
                reader.reset();
                const std::string errors = check(st);
                INFO(errors);
                REQUIRE(errors.empty());

                // Back to the full map for the next cut.
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::NO);
                    auto map = find<MapT>(snp, map_id());
                    for (auto [k, v]: full) {
                        if (!expected.count(k)) {
                            map->upsert_key(k, v);
                        }
                    }
                }));
            }
        }
        REQUIRE(read(st->open()) == full);
        const std::string errors = check(st);
        INFO(errors);
        REQUIRE(errors.empty());
        st->close();
    }
}

// remove(from, to) and the batches (prepend, append, insert before a key) in
// a snapshot over a committed tree, at the leaves' boundaries: the old
// snapshot keeps its entries, the new one has the model's, check() is clean.
TEST_CASE("ranges and batches at the leaves' boundaries of a committed tree", "[store][swmr]")
{
    introspect::store::init_memoria();
    constexpr int64_t SIZE = 30000;

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        store::AlignedBuffer region(64ull << 20);
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 4ull << 20), kind);

        Entries full;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = create(snp, MapT(), map_id());
                for (int64_t k = 0; k < SIZE; k++) {
                    map->upsert_key(k * 4 + 100, k);
                    full[k * 4 + 100] = k;
                }
            }));
        }
        const auto cuts = positions(st->open(), SIZE);

        // Runs `op` in a new snapshot, checks, and puts the full map back.
        auto round = [&](const std::string& what, auto&& op) {
            INFO(what);
            auto reader = st->open();
            Entries expected = full;
            {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::NO);
                    auto map = find<MapT>(snp, map_id());
                    op(map, expected);
                }));
            }
            CHECK(read(st->open()) == expected);
            CHECK(read(reader) == full);
            reader.reset();
            const std::string errors = check(st);
            INFO(errors);
            REQUIRE(errors.empty());

            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::NO);
                auto map = find<MapT>(snp, map_id());
                for (auto [k, v]: expected) {
                    if (!full.count(k)) {
                        map->remove_key(k);
                    }
                }
                for (auto [k, v]: full) {
                    auto ii = expected.find(k);
                    if (ii == expected.end() || ii->second != v) {
                        map->upsert_key(k, v);
                    }
                }
            }));
        };

        for (int64_t a: cuts) {
            for (int64_t b: cuts) {
                if (a < b && b - a < 2000) {
                    round("remove " + std::to_string(a) + ".." + std::to_string(b), [&](auto& map, Entries& e) {
                        map->remove(a, b);
                        e.erase(std::next(e.begin(), a), std::next(e.begin(), b));
                    });
                }
            }
        }

        for (int64_t n: {1, 50, 300}) {
            round("prepend " + std::to_string(n), [&](auto& map, Entries& e) {
                map->prepend([&](auto& buf) {
                    for (int64_t c = 0; c < n; c++) {
                        int64_t k = c - 1000;
                        buf.keys().append(k);
                        buf.values().append(-c);
                        e[k] = -c;
                    }
                    return true;
                });
            });
            round("append " + std::to_string(n), [&](auto& map, Entries& e) {
                map->append([&](auto& buf) {
                    for (int64_t c = 0; c < n; c++) {
                        int64_t k = SIZE * 4 + 1000 + c;
                        buf.keys().append(k);
                        buf.values().append(-c);
                        e[k] = -c;
                    }
                    return true;
                });
            });
            for (int64_t at: cuts) {
                if (at <= 0 || at >= SIZE) {
                    continue;
                }
                const int64_t before = std::next(full.begin(), at)->first;
                round("insert " + std::to_string(n) + " before position " + std::to_string(at), [&](auto& map, Entries& e) {
                    map->insert(before - 1, [&](auto& buf) {
                        // Keys between the entry before and `before`: 3 of
                        // them, then the batch ends.
                        for (int64_t c = 0; c < std::min<int64_t>(n, 3); c++) {
                            int64_t k = before - 3 + c;
                            buf.keys().append(k);
                            buf.values().append(-k);
                            e[k] = -k;
                        }
                        return true;
                    });
                });
            }
        }

        REQUIRE(read(st->open()) == full);
        st->close();
    }
}


// Arguments out of range: an empty range, a range that ends before it
// starts, positions below 0 and past the end, an empty tree. Out-of-range
// arguments are refused before anything changes and leave the snapshot
// usable; ranges inside the tree remove what they say.
TEST_CASE("range removals with degenerate arguments", "[ctr][store]")
{
    introspect::store::init_memoria();

    struct Case { const char* name; int kind; int64_t a, b; };
    // kind: 0 remove(a, b), 1 remove_from(a), 2 remove_up_to(a)
    const int64_t N = 1000;
    const Case cases[] = {
        {"remove(5, 5)", 0, 5, 5},
        {"remove(0, 0)", 0, 0, 0},
        {"remove(N, N)", 0, N, N},
        {"remove(7, 3)", 0, 7, 3},
        {"remove(-1, 3)", 0, -1, 3},
        {"remove(0, N + 10)", 0, 0, N + 10},
        {"remove_from(N)", 1, N, 0},
        {"remove_from(N + 5)", 1, N + 5, 0},
        {"remove_from(-3)", 1, -3, 0},
        {"remove_from(0)", 1, 0, 0},
        {"remove_up_to(0)", 2, 0, 0},
        {"remove_up_to(-3)", 2, -3, 0},
        {"remove_up_to(N)", 2, N, 0},
        {"remove_up_to(N + 5)", 2, N + 5, 0},
    };

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    for (int64_t size: {int64_t{0}, N})
    for (const Case& cs: cases)
    {
        INFO("kind " << static_cast<int>(kind) << ", size " << size << ", " << cs.name);
        store::AlignedBuffer region(64ull << 20);
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = create(snp, MapT(), map_id());
                for (int64_t k = 0; k < size; k++) {
                    map->upsert_key(k * 2, k);
                    model[k * 2] = k;
                }
            }));
        }

        auto done = st->write([&](auto& snp) -> Expected<void> {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = find<MapT>(snp, map_id());
            // Positions from N on count from the tree's end.
            auto at = [&](int64_t p) { return p >= N ? p - N + size : p; };
            const int64_t a = at(cs.a), b = at(cs.b);
            const bool valid = cs.kind == 0 ? (a >= 0 && a <= b && b <= size) : (a >= 0 && a <= size);
            bool threw = false;
            try {
                if (cs.kind == 0) { map->remove(a, b); }
                else if (cs.kind == 1) { map->remove_from(a); }
                else { map->remove_up_to(a); }
            }
            catch (const std::exception& ex) {
                threw = true;
                // The message names the call and the range.
                const std::string what = ex.what();
                INFO(what);
                CHECK(what.find("remove: the range [") != std::string::npos);
            }
            INFO("a " << a << ", b " << b);
            CHECK(threw == !valid);
            CHECK_FALSE(snp.is_failed());
            if (snp.is_failed()) {
                return make_error(ErrorCode::CONFLICT, "the mutation failed");
            }

            if (valid) {
                auto lo = std::next(model.begin(), cs.kind == 2 ? 0 : a);
                auto hi = cs.kind == 0 ? std::next(model.begin(), b) : cs.kind == 1 ? model.end() : std::next(model.begin(), a);
                model.erase(lo, hi);
            }
            map->upsert_key(-10, -10);
            model[-10] = -10;
            return {};
        });
        if (!done) {
            continue;
        }

        CHECK(read(st->open()) == model);
        const std::string errors = check(st);
        INFO(errors);
        CHECK(errors.empty());
    }
}
