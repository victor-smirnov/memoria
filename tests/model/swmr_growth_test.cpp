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

// A store that grows (docs/swmr-file-growth-design.md, F2): SWMR Cow and
// CowLite and the OLTP store start at 2 MiB and take more data than that in
// commits of random upserts, some of them consistency points. The file grows
// several times, and its counters run is replaced (G4). After every commit
// the head is the model's; every few commits the file is copied while the
// store is open (a crash: the copy opens at the last consistency point) and
// the copy is opened, checked and read; the store is checked, closed and
// opened again. A store with a bound grows up to it and then fails with
// OUT_OF_SPACE, and a rollback leaves it as it was. Every store trims its
// free space at every consistency point (docs/raw-device-design.md, R4).

#include "store_model_support.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>

namespace memoria::tests::model {
namespace {

enum class GrowthKind { cow, cowlite, oltp };

const char* kind_name(GrowthKind k) {
    return k == GrowthKind::cow ? "cow" : k == GrowthKind::cowlite ? "cowlite" : "oltp";
}

// A store of any of the three kinds.
struct GrowthStore {
    SharedPtr<ISWMRStore<Profile>> swmr;
    SharedPtr<IOLTPStore<Profile>> oltp;

    // A trim pass over every free run at every consistency point
    // (docs/raw-device-design.md, R4): a hole in the file reads as zeros, so
    // a pass that discards a block a snapshot reaches fails the reads.
    static SWMRParams trimming(SWMRParams params) {
        return params.trim(SWMRTrimPolicy{.mode = SWMRTrimMode::ON, .min_run = 4096, .after = 0});
    }

    static GrowthStore create(GrowthKind k, const std::string& path, const SWMRParams& given) {
        const SWMRParams params = trimming(given);
        GrowthStore st;
        switch (k) {
            case GrowthKind::cow: st.swmr = create_swmr_store(path, params); break;
            case GrowthKind::cowlite: st.swmr = create_lite_swmr_store(path, params); break;
            case GrowthKind::oltp: st.oltp = create_oltp_store(path, params); break;
        }
        return st;
    }

    static GrowthStore open(GrowthKind k, const std::string& path, const SWMRParams& given = SWMRParams()) {
        const SWMRParams params = trimming(given);
        GrowthStore st;
        switch (k) {
            case GrowthKind::cow: st.swmr = open_swmr_store(path, params); break;
            case GrowthKind::cowlite: st.swmr = open_lite_swmr_store(path, params); break;
            case GrowthKind::oltp: st.oltp = open_oltp_store(path, params); break;
        }
        return st;
    }

    // fn in a write transaction committed with `cp` (docs/write-transactions.md).
    template <typename Fn>
    Expected<void> write(ConsistencyPoint cp, Fn&& fn) {
        auto body = [&](auto& ctx) { ctx.set_consistency_point(cp); fn(ctx); };
        return swmr ? swmr->write(body) : oltp->write(body);
    }
    ROSnapshotPtr head() { return swmr ? swmr->open() : oltp->open(); }

    std::string check() {
        std::string errors;
        auto consumer = [&](CheckSeverity sev, const U8String& msg) {
            if (sev == CheckSeverity::ERROR && errors.size() < 2000) {
                errors += msg.to_std_string() + "; ";
            }
        };
        if (swmr) swmr->check(consumer);
        else oltp->check(consumer);
        return errors;
    }

    void close() {
        if (swmr) swmr->close();
        if (oltp) oltp->close();
        swmr.reset();
        oltp.reset();
    }
};

std::string growth_path(const std::string& name) {
    return (std::filesystem::temp_directory_path() / (name + "-" + std::to_string(::getpid()) + ".mma")).string();
}

void remove_file(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

template <typename TxnCtxT>
void upsert_keys(Rng& rng, TxnCtxT& snp, Entries& entries, size_t keys)
{
    auto map = memoria::find<MapT>(snp, ctr_id(1));
    for (size_t c = 0; c < keys; c++) {
        int64_t k = static_cast<int64_t>(rng(4'000'000));
        int64_t v = k * 7 + static_cast<int64_t>(c);
        map->upsert_key(k, v);
        entries[k] = v;
    }
}

void growth_test(GrowthKind kind, uint64_t seed0)
{
    const std::string test = std::string("model.store.growth.") + kind_name(kind);
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        const std::string path = growth_path(test);
        const std::string copy = path + ".copy";
        remove_file(path);
        const uint64_t start = 2 << 20;

        GrowthStore st = GrowthStore::create(kind, path, SWMRParams(2));
        Content head;
        value_or_throw(st.write(ConsistencyPoint::YES, [&](auto& snp) {
            memoria::create(snp, MapT(), ctr_id(1));
            head[1] = {};
        }));
        Content durable = head;

        const size_t commits = scaled(240);
        for (size_t c = 0; c < commits; c++)
        {
            {
                const bool cp = rng.coin(0.3);
                value_or_throw(st.write(cp ? ConsistencyPoint::YES : ConsistencyPoint::NO, [&](auto& snp) {
                    upsert_keys(rng, snp, head[1], 1500);
                }));
                if (cp) {
                    durable = head;
                }
            }
            const std::string when = "commit " + std::to_string(c);
            trace.expect(snapshot_differences(st.head(), head, when + ": the head").empty(),
                         snapshot_differences(st.head(), head, when + ": the head"));

            if (c % 20 == 7) {
                // A crash now: the copy opens at the last consistency point.
                remove_file(copy);
                std::filesystem::copy_file(path, copy);
                GrowthStore cs = GrowthStore::open(kind, copy);
                std::string err = cs.check();
                trace.expect(err.empty(), when + ", the crash copy: the store check: " + err);
                err = snapshot_differences(cs.head(), durable, when + ", the crash copy's head");
                trace.expect(err.empty(), err);
                cs.close();
                remove_file(copy);
            }
            if (c % 40 == 39) {
                std::string err = st.check();
                trace.expect(err.empty(), when + ": the store check: " + err);
                st.close();
                st = GrowthStore::open(kind, path);
                durable = head;
                err = snapshot_differences(st.head(), head, when + ", opened again: the head");
                trace.expect(err.empty(), err);
            }
        }

        std::string err = st.check();
        trace.expect(err.empty(), "at the end: the store check: " + err);
        st.close();

        const uint64_t size = std::filesystem::file_size(path);
        trace.expect(size >= 8 * start, "the store grew from " + std::to_string(start) + " to " +
                     std::to_string(size) + " bytes only");
        remove_file(path);
    });
}

}

TEST_CASE("model.store.growth.cow") {
    growth_test(GrowthKind::cow, 8401);
}

TEST_CASE("model.store.growth.cowlite") {
    growth_test(GrowthKind::cowlite, 8402);
}

TEST_CASE("model.store.growth.oltp") {
    growth_test(GrowthKind::oltp, 8403);
}

// One transaction appends far more than the file holds: the store grows
// many times inside it, and its counters run is replaced twice with no
// consistency point between, so the second replacement frees the first new
// run at once (G4). Then commits with consistency points, a crash copy, a
// check and a reopen.
TEST_CASE("model.store.growth.bulk") {
    for (GrowthKind kind: {GrowthKind::cowlite, GrowthKind::oltp, GrowthKind::cow})
    {
        INFO(kind_name(kind));
        const std::string path = growth_path(std::string("model.store.growth.bulk.") + kind_name(kind));
        const std::string copy = path + ".copy";
        remove_file(path);

        const int64_t entries = static_cast<int64_t>(scaled(8'000'000));
        GrowthStore st = GrowthStore::create(kind, path, SWMRParams(2));
        value_or_throw(st.write(ConsistencyPoint::YES, [&](auto& snp) {
            auto map = memoria::create(snp, MapT(), ctr_id(1));
            int64_t next = 0;
            map->append([&](auto& buf) {
                int64_t end = std::min(entries, next + 10000);
                for (int64_t k = next; k < end; k++) {
                    buf.keys().append(k * 2);
                    buf.values().append(k * 3);
                }
                next = end;
                return next == entries;
            });
        }));
        Content head;
        for (int64_t k = 0; k < entries; k++) {
            head[1][k * 2] = k * 3;
        }
        CHECK(std::filesystem::file_size(path) > uint64_t{100} << 20);

        Rng rng(5);
        for (int c = 0; c < 6; c++) {
            value_or_throw(st.write(ConsistencyPoint::YES, [&](auto& snp) {
                upsert_keys(rng, snp, head[1], 1000);
            }));
        }
        CHECK(st.check().empty());
        CHECK(snapshot_differences(st.head(), head, "the head").empty());

        remove_file(copy);
        std::filesystem::copy_file(path, copy);
        {
            GrowthStore cs = GrowthStore::open(kind, copy);
            CHECK(cs.check().empty());
            CHECK(snapshot_differences(cs.head(), head, "the crash copy").empty());
            cs.close();
        }
        remove_file(copy);

        st.close();
        st = GrowthStore::open(kind, path);
        CHECK(snapshot_differences(st.head(), head, "opened again").empty());
        CHECK(st.check().empty());
        st.close();
        remove_file(path);
    }
}

// Two bulk transactions with a consistency point between them (G4, format
// 10). The first grows the store and moves its counters run: the old run is
// retired until the consistency point after next. The second grows past the
// new run's capacity while the first retired run still waits, so it retires
// the current run into the second slot (format 9 had one slot: the second
// transaction failed with OUT_OF_SPACE at the first new run's capacity, as an
// msqld INSERT of 500,000 rows did at 132 MiB). Crash copies after each;
// the consistency points after free both runs, never earlier.
TEST_CASE("model.store.growth.retired_twice") {
    for (GrowthKind kind: {GrowthKind::cowlite, GrowthKind::oltp, GrowthKind::cow})
    {
        INFO(kind_name(kind));
        const std::string path = growth_path(std::string("model.store.growth.retired_twice.") + kind_name(kind));
        const std::string copy = path + ".copy";
        remove_file(path);

        // The retired runs as the head's header shows them (the SWMR kinds).
        auto retired = [&](GrowthStore& st) -> std::pair<uint64_t, uint64_t> {
            if (!st.swmr) return {0, 0};
            auto a = st.swmr->superblock_info(0);
            auto b = st.swmr->superblock_info(4096);
            if (!a || !b) return {~uint64_t{0}, ~uint64_t{0}};
            const auto& h = a->cp_sequence_id > b->cp_sequence_id ? *a : *b;
            return {h.retired_counters_blocks, h.retired_counters2_blocks};
        };

        const int64_t first = static_cast<int64_t>(scaled(3'000'000));
        const int64_t second = static_cast<int64_t>(scaled(5'000'000));
        GrowthStore st = GrowthStore::create(kind, path, SWMRParams(2));
        Content head;
        auto append = [&](ConsistencyPoint cp, int64_t from, int64_t to, bool create) {
            value_or_throw(st.write(cp, [&](auto& snp) {
                auto map = create ? memoria::create(snp, MapT(), ctr_id(1)) : memoria::find<MapT>(snp, ctr_id(1));
                int64_t next = from;
                map->append([&](auto& buf) {
                    int64_t end = std::min(to, next + 10000);
                    for (int64_t k = next; k < end; k++) {
                        buf.keys().append(k * 2);
                        buf.values().append(k * 3);
                    }
                    next = end;
                    return next == to;
                });
            }));
            for (int64_t k = from; k < to; k++) head[1][k * 2] = k * 3;
        };
        auto crash_copy = [&](const Content& durable, const std::string& when) {
            remove_file(copy);
            std::filesystem::copy_file(path, copy);
            GrowthStore cs = GrowthStore::open(kind, copy);
            CHECK(cs.check().empty());
            CHECK(snapshot_differences(cs.head(), durable, when).empty());
            cs.close();
            remove_file(copy);
        };

        append(ConsistencyPoint::YES, 0, first, true);
        const Content after_first = head;
        const uint64_t size1 = std::filesystem::file_size(path);
        crash_copy(after_first, "the crash copy after the first");

        // Past the first new run's capacity: refused at format 9.
        append(ConsistencyPoint::NO, first, first + second, false);
        CHECK(std::filesystem::file_size(path) > size1 + (uint64_t{64} << 20));
        CHECK(st.check().empty());
        crash_copy(after_first, "the crash copy after the second (no consistency point)");
        CHECK(snapshot_differences(st.head(), head, "the head").empty());

        // Consistency points free the retired runs, each at its own.
        Rng rng(9);
        for (int c = 0; c < 3; c++) {
            value_or_throw(st.write(ConsistencyPoint::YES, [&](auto& snp) {
                upsert_keys(rng, snp, head[1], 100);
            }));
            CHECK(st.check().empty());
        }
        CHECK(retired(st) == std::pair<uint64_t, uint64_t>{0, 0});
        crash_copy(head, "the crash copy at the end");

        st.close();
        st = GrowthStore::open(kind, path);
        CHECK(snapshot_differences(st.head(), head, "opened again").empty());
        CHECK(st.check().empty());
        st.close();
        remove_file(path);
    }
}

// A store with a bound grows up to it and no further: a writer then fails
// with OUT_OF_SPACE, its rollback leaves the store as it was, and the store
// opens again with its content.
TEST_CASE("model.store.growth.bound") {
    for (GrowthKind kind: {GrowthKind::cowlite, GrowthKind::oltp})
    {
        const std::string path = growth_path(std::string("model.store.growth.bound.") + kind_name(kind));
        remove_file(path);
        const uint64_t bound_mb = 24;

        GrowthStore st = GrowthStore::create(kind, path, SWMRParams(2).max_file_size(bound_mb));
        Content head;
        value_or_throw(st.write(ConsistencyPoint::YES, [&](auto& snp) {
            memoria::create(snp, MapT(), ctr_id(1));
            head[1] = {};
        }));

        Rng rng(77);
        bool out_of_space = false;
        for (int c = 0; c < 2000 && !out_of_space; c++)
        {
            Entries next = head[1];
            // A failed mutation throws out of write(), a failed commit is its
            // error; either way the transaction is rolled back.
            try {
                auto r = st.write(ConsistencyPoint::YES, [&](auto& snp) {
                    upsert_keys(rng, snp, next, 2000);
                });
                if (r) {
                    head[1] = std::move(next);
                }
                else {
                    CHECK(error_code(r.error()) == ErrorCode::OUT_OF_SPACE);
                    out_of_space = true;
                }
            }
            catch (const ErrorException& ex) {
                CHECK(error_code(ex.error()) == ErrorCode::OUT_OF_SPACE);
                out_of_space = true;
            }
        }
        CHECK(out_of_space);
        CHECK(std::filesystem::file_size(path) <= bound_mb << 20);
        CHECK(std::filesystem::file_size(path) > uint64_t{16} << 20);

        INFO(kind_name(kind));
        CHECK(st.check().empty());
        CHECK(snapshot_differences(st.head(), head, "after the rollback").empty());
        st.close();

        st = GrowthStore::open(kind, path, SWMRParams().max_file_size(bound_mb));
        CHECK(snapshot_differences(st.head(), head, "opened again").empty());
        CHECK(st.check().empty());
        st.close();
        remove_file(path);
    }
}

}
