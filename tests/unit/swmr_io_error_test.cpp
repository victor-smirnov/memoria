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

// A device that fails one operation (a write or a barrier) with an I/O error
// and goes on: not a crash. The commit that meets it fails; after a rollback
// the store goes on in the same process, its next commits work, it checks
// clean, and a reopen has what the last good commit made. Every write and
// barrier of a commit is the failing one in turn; with a small cache
// (MEMORIA_SWMR_CACHE_BOUND) the mutations' write-backs too.

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <map>
#include <string>

using namespace memoria;
using namespace memoria::store;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Entries = std::map<int64_t, int64_t>;

CtrID map_id() {
    UID256 id(0x0fb5000000000001ull, 0x0fb5000000000001ull, 0x0fb5000000000001ull, 0x0fb5000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

// The test's device, lent: fails operation `fail_at` (writes and barriers
// counted from 1) once.
class FlakyDevice final: public BlockDevice {
public:
    FlakyDevice(BlockDevice& device, uint64_t* ops, uint64_t* fail_at): device_(device), ops_(ops), fail_at_(fail_at) {}

    size_t alignment() const noexcept override { return device_.alignment(); }
    uint64_t size() const noexcept override { return device_.size(); }
    uint64_t max_size() const noexcept override { return device_.max_size(); }
    DeviceLimits limits() const noexcept override { return device_.limits(); }
    std::string describe() const override { return "flaky:" + device_.describe(); }

    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override {
        if (reads_fail_ && *reads_fail_ && ++*reads_ == *reads_fail_) {
            return make_error(ErrorCode::IO, "flaky device: read {} fails", *reads_);
        }
        return device_.read(pos, out);
    }
    void fail_reads(uint64_t* reads, uint64_t* fail_at) {
        reads_ = reads;
        reads_fail_ = fail_at;
    }
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override {
        if (lands_) {
            // The bytes reach the medium, and the device reports a failure
            // (a timeout, a lost completion).
            LOGOS_TRY_VOID(device_.write(pos, in));
            return step();
        }
        LOGOS_TRY_VOID(step());
        return device_.write(pos, in);
    }
    void set_lands(bool lands) { lands_ = lands; }
    Expected<void> barrier() override {
        if (barrier_fails_) {
            barrier_fails_ = false;
            return make_error(ErrorCode::IO, "flaky device: a barrier fails");
        }
        LOGOS_TRY_VOID(step());
        return device_.barrier();
    }
    void fail_next_barrier() { barrier_fails_ = true; }
    Expected<void> grow(uint64_t new_size) override {
        if (grow_fails_) {
            return make_error(ErrorCode::IO, "flaky device: grow to {} fails", new_size);
        }
        return device_.grow(new_size);
    }
    void set_grow_fails(bool fails) { grow_fails_ = fails; }
    Expected<void> discard(uint64_t pos, uint64_t length) override { return device_.discard(pos, length); }

private:
    Expected<void> step() {
        if (++*ops_ == *fail_at_) {
            return make_error(ErrorCode::IO, "flaky device: operation {} fails", *ops_);
        }
        return {};
    }

    BlockDevice& device_;
    uint64_t* ops_;
    uint64_t* fail_at_;
    uint64_t* reads_{};
    bool lands_{false};
    bool grow_fails_{false};
    bool barrier_fails_{false};
    uint64_t* reads_fail_{};
};

// Whether the store refuses writers (refuse_writers(): E59, HS8).
bool writers_refused(const SharedPtr<ISWMRStore<CoreApiProfile>>& st)
{
    auto r = st->write([](auto& ctx) { ctx.abort(make_error(ErrorCode::CONFLICT, "a probe")); });
    return !r && to_string(r.error()).find("takes no writers") != std::string::npos;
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

template <typename Snp>
void change(Snp& snp, int c, Entries& model)
{
    auto map = find<MapT>(snp, map_id());
    for (int64_t k = 0; k < 400; k++) {
        int64_t key = (k * 7919 + c * 104729) % 20000;
        map->upsert_key(key, key + c);
        model[key] = key + c;
    }
}

}

TEST_CASE("an I/O error in a commit fails it; the store goes on after a rollback", "[store][swmr]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    for (ConsistencyPoint cp: {ConsistencyPoint::YES, ConsistencyPoint::NO})
    {
        INFO("kind " << static_cast<int>(kind) << ", cp " << static_cast<int>(cp));

        // How many operations the commit makes.
        uint64_t total = 0;
        for (uint64_t fail_at = 1;; fail_at++)
        {
            INFO("fail at " << fail_at);
            AlignedBuffer region(64ull << 20);
            RamDevice ram(region.span(), 4ull << 20);
            uint64_t ops = 0, fail = 0;
            auto st = create_device_swmr_store(std::make_unique<FlakyDevice>(ram, &ops, &fail), kind);

            Entries model, durable;
            {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    create(snp, MapT(), map_id());
                }));
            }
            for (int c = 0; c < 3; c++) {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(c == 1 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                    change(snp, c, model);
                }));
                if (c == 1) {
                    durable = model;
                }
            }

            // The commit under test, with operation `fail_at` failing.
            const uint64_t start = ops;
            fail = start + fail_at;

            bool failed = false;
            {
                // With a small cache the error may come in a mutation (an
                // eviction's write-back) as well as in the commit.
                // (begin() too: its reads evict).
                Entries scratch = model;
                // A failed mutation throws out of write(), a failed commit
                // is its error; write() rolls back either way.
                try {
                    auto r = st->write([&](auto& snp) {
                        snp.set_consistency_point(cp);
                        change(snp, 10, scratch);
                    });
                    if (r) {
                        model = std::move(scratch);
                    }
                    else {
                        INFO(to_string(r.error()));
                        failed = true;
                    }
                }
                catch (const std::exception& ex) {
                    INFO(ex.what());
                    failed = true;
                }
            }
            fail = 0;

            if (!failed) {
                total = ops - start;
                REQUIRE(fail_at > total);
            }

            // A failed barrier (E59): no writers until a reopen, which
            // starts from the last durable consistency point.
            if (failed && writers_refused(st)) {
                REQUIRE(read(st->open()) == model);
                st->close();
                st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
                model = durable;
            }

            // The store goes on.
            REQUIRE(read(st->open()) == model);
            for (int c = 20; c < 23; c++) {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(c == 21 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                    change(snp, c, model);
                }));
            }
            REQUIRE(read(st->open()) == model);
            const std::string errors = check(st);
            INFO(errors);
            REQUIRE(errors.empty());
            st->close();

            auto st2 = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
            CHECK(read(st2->open()) == model);
            CHECK(check(st2).empty());
            st2->close();

            if (!failed) {
                break;
            }
        }
        // A commit without a consistency point may stay in the cache.
        if (cp == ConsistencyPoint::YES) {
            CHECK(total > 0);
        }
    }
}

// A read that fails in a snapshot (the cache is small, so mutations read):
// the snapshot fails, a rollback keeps the store, and the store goes on.
TEST_CASE("an I/O error in a read fails the snapshot; the store goes on after a rollback", "[store][swmr]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    for (bool trim: {false, true})
    {
        // With trim passes at every consistency point: their reads of the
        // allocation map come after the commit has attached the snapshot.
        INFO("kind " << static_cast<int>(kind) << ", trim " << trim);
        uint64_t total = 0;
        for (uint64_t fail_at = 1;; fail_at += 1)
        {
            INFO("fail at " << fail_at);
            AlignedBuffer region(64ull << 20);
            RamDevice ram(region.span(), 4ull << 20);
            uint64_t ops = 0, fail = 0, reads = 0, read_fail = 0;
            auto device = std::make_unique<FlakyDevice>(ram, &ops, &fail);
            device->fail_reads(&reads, &read_fail);
            // A small cache (read when the store is made): mutations read.
            ::setenv("MEMORIA_SWMR_CACHE_BOUND", "65536", 1);
            auto st = create_device_swmr_store(std::move(device), kind);
            ::unsetenv("MEMORIA_SWMR_CACHE_BOUND");
            if (trim) {
                st->set_trim(SWMRTrimPolicy{.mode = SWMRTrimMode::ON, .min_run = 4096, .after = 0});
            }

            Entries model;
            {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    create(snp, MapT(), map_id());
                }));
            }
            for (int c = 0; c < 3; c++) {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    change(snp, c, model);
                }));
            }

            const uint64_t start = reads;
            read_fail = start + fail_at;
            bool failed = false;
            {
                Entries scratch = model;
                // A failed mutation throws out of write(), a failed commit
                // is its error; write() rolls back either way.
                try {
                    auto r = st->write([&](auto& snp) {
                        snp.set_consistency_point(ConsistencyPoint::YES);
                        change(snp, 10, scratch);
                    });
                    if (r) {
                        model = std::move(scratch);
                    }
                    else {
                        INFO(to_string(r.error()));
                        failed = true;
                    }
                }
                catch (const std::exception& ex) {
                    INFO(ex.what());
                    failed = true;
                }
            }
            read_fail = 0;
            if (!failed) {
                total = reads - start;
            }

            REQUIRE(read(st->open()) == model);
            for (int c = 20; c < 22; c++) {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    change(snp, c, model);
                }));
            }
            REQUIRE(read(st->open()) == model);
            const std::string errors = check(st);
            INFO(errors);
            REQUIRE(errors.empty());
            st->close();

            auto st2 = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
            CHECK(read(st2->open()) == model);
            CHECK(check(st2).empty());
            st2->close();

            if (!failed) {
                break;
            }
        }
        CHECK(total > 0);
    }
}

// A write that reaches the medium and is reported failed, at every operation
// of a consistency point's commit: the commit fails, a rollback keeps the
// store, which commits on without consistency points (a small cache: their
// blocks reach the device); the image as it is then (a crash) opens to the
// last consistency point before the failed one, and checks clean.
TEST_CASE("a write that lands and fails: a crash after the rollback opens the last good consistency point", "[store][swmr]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        for (uint64_t fail_at = 1;; fail_at++)
        {
            INFO("fail at " << fail_at);
            AlignedBuffer region(64ull << 20);
            RamDevice ram(region.span(), 4ull << 20);
            uint64_t ops = 0, fail = 0;
            auto device = std::make_unique<FlakyDevice>(ram, &ops, &fail);
            device->set_lands(true);
            ::setenv("MEMORIA_SWMR_CACHE_BOUND", "65536", 1);
            auto st = create_device_swmr_store(std::move(device), kind);
            ::unsetenv("MEMORIA_SWMR_CACHE_BOUND");

            Entries model;
            {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    create(snp, MapT(), map_id());
                }));
            }
            for (int c = 0; c < 2; c++) {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    change(snp, c, model);
                }));
            }
            const Entries durable = model;

            const uint64_t start = ops;
            fail = start + fail_at;
            bool failed = false;
            {
                Entries scratch = model;
                // A failed mutation throws out of write(), a failed commit
                // is its error; write() rolls back either way.
                try {
                    auto r = st->write([&](auto& snp) {
                        snp.set_consistency_point(ConsistencyPoint::YES);
                        change(snp, 10, scratch);
                    });
                    if (r) {
                        model = std::move(scratch);
                    }
                    else {
                        INFO(to_string(r.error()));
                        failed = true;
                    }
                }
                catch (const std::exception& ex) {
                    INFO(ex.what());
                    failed = true;
                }
            }
            fail = 0;
            if (!failed) {
                break;
            }
            // A failed barrier (E59): no writers; this case is the other
            // test's.
            if (writers_refused(st)) {
                st->close();
                continue;
            }

            // Commits on, without consistency points: blocks reused.
            for (int c = 30; c < 36; c++) {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::NO);
                    change(snp, c, model);
                }));
            }
            REQUIRE(read(st->open()) == model);

            std::vector<uint8_t> image(region.span().begin(), region.span().end());
            st.reset();
            AlignedBuffer crashed(64ull << 20);
            std::copy(image.begin(), image.end(), crashed.span().begin());
            try {
                auto st2 = open_device_swmr_store(std::make_unique<RamDevice>(crashed.span()), kind);
                const auto got = read(st2->open());
                CHECK(got == durable);
                const std::string errors = check(st2);
                INFO(errors);
                CHECK(errors.empty());
                st2->close();
            }
            catch (const std::exception& ex) {
                FAIL_CHECK("the crashed image: " << ex.what());
            }
        }
    }
}

// The rollback's own write fails too (the header of a consistency point that
// may be on disk can't be invalidated): the store takes no writers until it
// is opened again, says so, and readers go on; a reopen works.
TEST_CASE("a header that can't be invalidated: no writers until a reopen", "[store][swmr]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        RamDevice ram(region.span(), 4ull << 20);
        uint64_t ops = 0, fail = 0;
        auto device = std::make_unique<FlakyDevice>(ram, &ops, &fail);
        auto* flaky = device.get();
        auto st = create_device_swmr_store(std::move(device), kind);
        Entries model;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                create(snp, MapT(), map_id());
                change(snp, 0, model);
            }));
        }
        const Entries durable = model;

        // Writes land and are reported failed: the commit's, and then the
        // rollback's.
        flaky->set_lands(true);
        bool refused = false;
        {
            // The rollback's own failure: the internal writer handle
            // (write() does not report it over the commit's error;
            // docs/write-transactions.md).
            auto snp = ::memoria::store::internal::begin(*st);
            Entries scratch = model;
            change(snp, 1, scratch);
            fail = ops + 1;     // the commit's first write fails
            try {
                ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
            }
            catch (const std::exception&) {
                fail = ops + 1;   // the rollback's invalidation write fails too
                try {
                    ::memoria::store::internal::rollback(snp);
                }
                catch (const std::exception&) {
                    refused = true;
                }
            }
        }
        fail = 0;
        if (refused) {
            try {
                (void)(st->write([&](auto& w) {
                    FAIL("a writer began after the failed invalidation");
                    w.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                }));
            }
            catch (const std::exception& ex) {
                CHECK(std::string(ex.what()).find("takes no writers") != std::string::npos);
            }
            CHECK(read(st->open()) == durable);
            // No discards either: the blocks of the consistency point that
            // may be the last one on disk are free in memory only.
            uint64_t discarded = 0;
            std::string trim_what;
            try {
                discarded = st->trim(0);
            }
            catch (const std::exception& ex) {
                trim_what = ex.what();
            }
            CHECK(discarded == 0);
            CHECK(trim_what.find("takes no writers") != std::string::npos);
            // close() releases the store without a consistency point: it
            // reopens as after a crash.
            try {
                st->close();
            }
            catch (const std::exception& ex) {
                FAIL_CHECK("close(): " << ex.what());
            }
        }
        st.reset();
        auto st2 = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        auto got = read(st2->open());
        // The rolled-back consistency point may be the one on disk.
        CHECK((got == durable || refused));
        CHECK(check(st2).empty());
        st2->close();
        CHECK(refused);
    }
}

// close() makes the store clean (its counters stored): a crash that tears
// that write leaves the last consistency point's commits durable, as any
// torn header write does (the other slot holds an older one).
TEST_CASE("a torn write of close()'s header keeps the last consistency point", "[store][swmr]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        auto st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), 4ull << 20), kind);
        Entries model;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                create(snp, MapT(), map_id());
            }));
        }
        for (int c = 0; c < 3; c++) {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                change(snp, c, model);
            }));
        }
        const std::vector<uint8_t> before(region.span().begin(), region.span().end());
        st->close();
        st.reset();
        const std::vector<uint8_t> after(region.span().begin(), region.span().end());

        for (uint64_t slot = 0; slot < 2; slot++)
        {
            const uint64_t at = slot * 4096;
            if (std::memcmp(before.data() + at, after.data() + at, 4096) == 0) {
                continue;
            }
            INFO("close() rewrote slot " << slot);
            for (uint64_t cut: {512ull, 2048ull, 3584ull})
            {
                INFO("torn at " << cut);
                AlignedBuffer crashed(64ull << 20);
                std::copy(after.begin(), after.end(), crashed.span().begin());
                std::memcpy(crashed.span().data() + at + cut, before.data() + at + cut, 4096 - cut);
                try {
                    auto st2 = open_device_swmr_store(std::make_unique<RamDevice>(crashed.span()), kind);
                    CHECK(read(st2->open()) == model);
                    st2->close();
                }
                catch (const std::exception& ex) {
                    FAIL_CHECK(ex.what());
                }
            }
        }
    }
}

// A growth the device fails (EIO, not a full device): the snapshot fails
// with the device's error (it said OUT_OF_SPACE), and the store goes on.
TEST_CASE("a growth the device fails is reported as its error", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        RamDevice ram(region.span(), 4ull << 20);
        uint64_t ops = 0, fail = 0;
        auto device = std::make_unique<FlakyDevice>(ram, &ops, &fail);
        auto* flaky = device.get();
        auto st = create_device_swmr_store(std::move(device), kind);
        Entries model;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                create(snp, MapT(), map_id());
            }));
        }
        flaky->set_grow_fails(true);
        uint64_t code = 0;
        for (int c = 0; c < 200 && !code; c++) {
            Entries scratch = model;
            try {
                auto r = st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    change(snp, 100 + c, scratch);
                    auto map = find<MapT>(snp, map_id());
                    for (int64_t k = 0; k < 5000; k++) {
                        map->upsert_key(c * 10000 + k, k);
                        scratch[c * 10000 + k] = k;
                    }
                });
                if (r) {
                    model = std::move(scratch);
                }
                else {
                    code = static_cast<uint64_t>(error_code(r.error()));
                }
            }
            catch (const ErrorException& ex) {
                code = static_cast<uint64_t>(error_code(ex.error()));
                INFO(ex.what());
            }
        }
        CHECK(code == static_cast<uint64_t>(ErrorCode::IO));
        flaky->set_grow_fails(false);
        CHECK(read(st->open()) == model);
        st->close();
    }
}

// E59 (fsyncgate): a failed barrier may have lost the writes before it, and a
// later barrier succeeds over the loss: no writers until a reopen (a later
// consistency point's header reached blocks the failed barrier lost).
TEST_CASE("a failed barrier: no writers until a reopen", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        AlignedBuffer region(64ull << 20);
        RamDevice ram(region.span(), 4ull << 20);
        uint64_t ops = 0, fail = 0;
        auto device = std::make_unique<FlakyDevice>(ram, &ops, &fail);
        auto* flaky = device.get();
        auto st = create_device_swmr_store(std::move(device), kind);
        Entries model;
        {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                create(snp, MapT(), map_id());
                change(snp, 0, model);
            }));
        }
        const Entries durable = model;
        {
            Entries scratch = model;
            auto r = st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                change(snp, 1, scratch);
                flaky->fail_next_barrier();
            });
            CHECK_FALSE(r.has_value());
        }
        // A writer can't begin: write()'s error.
        std::string what;
        auto refused = st->write([&](auto& w) {
            w.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
        });
        if (!refused) {
            what = to_string(refused.error());
        }
        INFO(what);
        CHECK(what.find("a barrier failed") != std::string::npos);
        CHECK(read(st->open()) == durable);
        try { st->close(); } catch (const std::exception& ex) { FAIL_CHECK("close(): " << ex.what()); }
        st.reset();
        auto st2 = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        CHECK(read(st2->open()) == durable);
        CHECK(check(st2).empty());
        st2->close();
    }
}
