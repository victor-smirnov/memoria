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

// The crash gate (docs/swmr-aio-design.md A10, S4). A workload runs on a
// store over a CrashDevice once without a crash, which logs every device
// operation; then once per operation K, crashing there, in both modes (kill:
// the writes before K, K's write torn; lose: only the writes a completed
// barrier covers). What survives must open, as the last header slot write
// that survived whole says: its snapshot's content, block counters (an OLTP
// store: the eviction queue) that check() finds right, and a store that
// takes commits and closes again.

#include <memoria/store/swmr/device_swmr_store.hpp>
#include <memoria/store/internal/writer.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/memoria.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::store;

namespace {

using Profile      = CoreApiProfile;
using SetT         = Set<Varchar>;
using CtrID        = ApiProfileCtrID<Profile>;
using SWMRStorePtr = SharedPtr<ISWMRStore<Profile>>;
using Content      = std::set<std::string>;

constexpr uint64_t STORE_SIZE  = 16ull << 20;
constexpr uint64_t HEADER_END  = 2 * DEVICE_ALIGNMENT;      // the two header slots

void init_memoria()
{
    static bool done = [] {
        InitMemoriaExplicit();
        return true;
    }();
    (void)done;
}

// The test's device lent to a store, which owns the device it is given.
// Logs the operations a CrashDevice counts (writes, barriers, grows), and
// for each header slot write, the content it vouches for (`phase`).
class LentDevice final: public BlockDevice {
public:
    struct Op {
        char kind;            // 'w', 'b', 'g', 'd'
        uint64_t pos;
        int phase;            // for header writes: the content's index
    };

    LentDevice(BlockDevice& device, std::vector<Op>* log, const int* phase):
        device_(device), log_(log), phase_(phase)
    {}

    size_t alignment() const noexcept override { return device_.alignment(); }
    uint64_t size() const noexcept override { return device_.size(); }
    DeviceLimits limits() const noexcept override { return device_.limits(); }
    uint64_t max_size() const noexcept override { return device_.max_size(); }
    std::string describe() const override { return "lent:" + device_.describe(); }

    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override {
        return device_.read(pos, out);
    }

    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override {
        if (log_) {
            log_->push_back(Op{'w', pos, *phase_});
        }
        return device_.write(pos, in);
    }

    Expected<void> barrier() override {
        if (log_) {
            log_->push_back(Op{'b', 0, -1});
        }
        return device_.barrier();
    }

    Expected<void> grow(uint64_t new_size) override {
        if (log_) {
            log_->push_back(Op{'g', new_size, -1});
        }
        return device_.grow(new_size);
    }

    Expected<void> discard(uint64_t pos, uint64_t length) override {
        if (log_) {
            log_->push_back(Op{'d', pos, -1});
        }
        return device_.discard(pos, length);
    }

private:
    BlockDevice& device_;
    std::vector<Op>* log_;
    const int* phase_;
};

struct Kind {
    const char* name;
    SWMRProfileKind kind;
};

CtrID set_id() {
    static CtrID id = CtrID::make_random();
    return id;
}

// Snapshots of the workload are persistent where the store has them (an
// OLTP store has transient ones only).
SWMRProfileKind g_kind = SWMRProfileKind::COW;

// The sweeps' gate: transient snapshots, evicted, so that IDs die, and
// the image made with churn.
bool g_persistent = true;
int g_churn = 0;

template <typename SnpPtr>
void set_persistent(SnpPtr& snp) {
    if (g_kind != SWMRProfileKind::OLTP && g_persistent) {
        snp->set_transient(false);
    }
}

// The trim gate's policy (docs/raw-device-design.md, R4): a pass over every
// free run at every consistency point. Unset: the stores' default (a RAM or
// crash device: no discards).
std::optional<SWMRTrimPolicy> g_trim;

SWMRStorePtr with_trim(SWMRStorePtr store)
{
    if (g_trim) {
        store->set_trim(*g_trim);
    }
    return store;
}

// Appended to every entry: long entries make the growth gate's store grow.
std::string g_pad;

std::string entry(int c) {
    return "entry " + std::to_string(1000000 + c) + g_pad;
}

Content read_head(SWMRStorePtr& store)
{
    auto snp = store->open("main");
    Content content;
    auto ctr = find<SetT>(snp, set_id());
    REQUIRE(ctr);
    ctr->for_each([&](auto key) {
        content.insert(std::string(key));
    });
    return content;
}

CheckResultConsumerFn fail_on_error()
{
    return [](CheckSeverity severity, const U8String& msg) {
        INFO(msg);
        CHECK(severity != CheckSeverity::ERROR);
    };
}

// The workload: the content each phase vouches for, and the steps. A step
// sets the phase before it can write a header (a commit with a consistency
// point, close()).
struct Workload {
    Content base;                       // the image's
    std::vector<Content> phases;        // phase 0 is `base`

    void run(SWMRStorePtr& store, int& phase)
    {
        Content model = base;

        auto change = [&](auto& snp, int from, int to, int erase_from, int erase_to) {
            set_persistent(snp);
            auto ctr = find<SetT>(snp, set_id());
            REQUIRE(ctr);
            for (int c = from; c < to; c++) {
                ctr->upsert(entry(c));
                model.insert(entry(c));
            }
            for (int c = erase_from; c < erase_to; c++) {
                ctr->remove(entry(c));
                model.erase(entry(c));
            }
        };
        // A transaction that commits with `cp`, `phase` set before its commit.
        auto commit = [&](int from, int to, int erase_from, int erase_to, int at_phase, ConsistencyPoint cp) {
            value_or_throw(store->write([&](auto& snp) {
                change(snp, from, to, erase_from, erase_to);
                snp.set_consistency_point(cp);
                phase = at_phase;
            }));
        };

        commit(200, 400, 0, 0, 1, ConsistencyPoint::YES);
        commit(400, 700, 0, 60, 2, ConsistencyPoint::FULL);
        {
            // A consistency point prepared and rolled back: its header is
            // written, then made unusable by the rollback; the commits after
            // it reuse its blocks (docs/allocation-pool.md, "Commit,
            // rollback, crash"). A writer kept prepared: the internal
            // writer handle (docs/write-transactions.md).
            Content saved = model;
            auto snp = ::memoria::store::internal::begin(*store);
            change(snp, 1000, 1100, 100, 120);
            phase = 3;
            ::memoria::store::internal::prepare(snp, ConsistencyPoint::YES);
            phase = 2;
            ::memoria::store::internal::rollback(snp);
            model = saved;
        }
        commit(700, 720, 60, 80, 4, ConsistencyPoint::NO);
        commit(720, 900, 80, 100, 5, ConsistencyPoint::FULL);
        commit(900, 950, 0, 0, 6, ConsistencyPoint::NO);
        phase = 6;
        store->close();
    }

    // The contents, computed as run() changes them.
    void plan()
    {
        phases.clear();
        Content model = base;
        phases.push_back(model);
        auto apply = [&](int from, int to, int erase_from, int erase_to) {
            for (int c = from; c < to; c++) {
                model.insert(entry(c));
            }
            for (int c = erase_from; c < erase_to; c++) {
                model.erase(entry(c));
            }
            phases.push_back(model);
        };
        apply(200, 400, 0, 0);
        apply(400, 700, 0, 60);
        {
            Content saved = model;
            apply(1000, 1100, 100, 120);
            model = saved;
        }
        apply(700, 720, 60, 80);
        apply(720, 900, 80, 100);
        apply(900, 950, 0, 0);
    }
};

std::vector<uint8_t> make_image(const Kind& kind, Content& base, uint64_t store_size = STORE_SIZE)
{
    std::vector<uint8_t> zeros(store_size);
    CrashDevice device(zeros, 0);
    {
        auto store = with_trim(create_device_swmr_store(std::make_unique<LentDevice>(device, nullptr, nullptr), kind.kind));
        value_or_throw(store->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            set_persistent(snp);
            auto ctr = create(snp, SetT(), set_id());
            for (int c = 0; c < 200; c++) {
                ctr->upsert(entry(c));
                base.insert(entry(c));
            }
        }));

        // The sweeps' gate: half the entries removed and put back, again
        // and again, so that the BlockMap has dead IDs near a quarter.
        for (int r = 0; r < g_churn; r++) {
            for (int put = 0; put < 2; put++) {
                value_or_throw(store->write([&](auto& snp2) {
                    snp2.set_consistency_point(ConsistencyPoint::YES);
                    set_persistent(snp2);
                    auto ctr2 = find<SetT>(snp2, set_id());
                    for (int c = r % 2; c < 200; c += 2) {
                        if (put) {
                            ctr2->upsert(entry(c));
                        }
                        else {
                            ctr2->remove(entry(c));
                        }
                    }
                }));
            }
        }
        // Then half removed, below the trigger: the gated commits cross it.
        if (g_churn > 0) {
            value_or_throw(store->write([&](auto& snp2) {
                snp2.set_consistency_point(ConsistencyPoint::YES);
                set_persistent(snp2);
                auto ctr2 = find<SetT>(snp2, set_id());
                for (int c = 1; c < 200; c += 2) {
                    ctr2->remove(entry(c));
                    base.erase(entry(c));
                }
            }));
        }
        store->close();
    }
    return device.survivor(CrashDevice::Mode::kill);
}

// The phase a torn header write (kill at `k`) leaves when what it tore off
// is only bytes that the slot already had (its superblock is shorter than a
// half): the slot then reads as written whole. -1 when `k` is no header write.
int torn_header_phase(const std::vector<LentDevice::Op>& log, uint64_t k, CrashDevice::Mode mode)
{
    if (mode == CrashDevice::Mode::kill && k >= 1 && k <= log.size()) {
        const auto& op = log[k - 1];
        if (op.kind == 'w' && op.pos < HEADER_END) {
            return op.phase;
        }
    }
    return -1;
}

// What a crash at operation `k` (1-based) must leave: the phase of the last
// header slot write that survives whole, or 0.
int predict(const std::vector<LentDevice::Op>& log, uint64_t k, CrashDevice::Mode mode)
{
    int phase = 0;
    if (mode == CrashDevice::Mode::kill) {
        for (uint64_t c = 0; c + 1 < k && c < log.size(); c++) {
            if (log[c].kind == 'w' && log[c].pos < HEADER_END) {
                phase = log[c].phase;
            }
        }
    }
    else {
        int pending = -1;
        for (uint64_t c = 0; c + 1 < k && c < log.size(); c++) {
            if (log[c].kind == 'w' && log[c].pos < HEADER_END) {
                pending = log[c].phase;
            }
            else if (log[c].kind == 'b' && pending >= 0) {
                phase = pending;
                pending = -1;
            }
        }
    }
    return phase;
}

int phase_of(const std::vector<Content>& phases, const Content& content)
{
    for (size_t c = phases.size(); c-- > 0;) {
        if (phases[c] == content) {
            return static_cast<int>(c);
        }
    }
    return -1;
}

void recover_and_continue(const Kind& kind, std::vector<uint8_t>& image, const std::vector<Content>& phases,
                          int phase, int torn_phase)
{
    Content expected;
    {
        auto store = with_trim(open_device_swmr_store(std::make_unique<RamDevice>(std::span<uint8_t>(image)), kind.kind));
        const Content head = read_head(store);
        const int found = phase_of(phases, head);
        INFO("needs recovery: " << store->needs_recovery() << ", phase " << found
             << ", predicted " << phase << " (torn header: " << torn_phase << ")");
        CHECK((found == phase || (torn_phase >= 0 && found == torn_phase)));
        if (found < 0 || (found != phase && found != torn_phase)) {
            return;
        }
        expected = head;
        store->check(fail_on_error());

        value_or_throw(store->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::FULL);
            auto ctr = find<SetT>(snp, set_id());
            REQUIRE(ctr);
            ctr->upsert("after the crash");
        }));
        store->close();
    }
    {
        auto store = with_trim(open_device_swmr_store(std::make_unique<RamDevice>(std::span<uint8_t>(image)), kind.kind));
        CHECK_FALSE(store->needs_recovery());
        Content after = expected;
        after.insert("after the crash");
        CHECK(read_head(store) == after);
        store->check(fail_on_error());
        store->close();
    }
}

// `store_size`: the image's; a store smaller than the run's data grows in
// the run (docs/swmr-file-growth-design.md), and `grows` requires it.
void crash_gate(const Kind& kind, uint64_t store_size = STORE_SIZE, bool grows = false)
{
    init_memoria();
    g_kind = kind.kind;

    Workload work;
    const std::vector<uint8_t> image = make_image(kind, work.base, store_size);
    work.plan();

    // The reference run.
    std::vector<LentDevice::Op> log;
    uint64_t total;
    {
        int phase = 0;
        CrashDevice device(image, 0);
        auto store = with_trim(open_device_swmr_store(std::make_unique<LentDevice>(device, &log, &phase), kind.kind));
        work.run(store, phase);
        store.reset();
        total = device.operations();
        REQUIRE(total == log.size());

        auto after = device.survivor(CrashDevice::Mode::kill);
        auto reopened = with_trim(open_device_swmr_store(std::make_unique<RamDevice>(std::span<uint8_t>(after)), kind.kind));
        REQUIRE(read_head(reopened) == work.phases.back());
        CHECK_FALSE(reopened->needs_recovery());
    }

    uint64_t headers = 0;
    for (const auto& op: log) {
        headers += op.kind == 'w' && op.pos < HEADER_END;
    }
    std::string trace;
    for (size_t c = 0; c < log.size(); c++) {
        trace += std::to_string(c + 1) + ":" + log[c].kind;
        if (log[c].kind == 'w' && log[c].pos < HEADER_END) {
            trace += "H" + std::to_string(log[c].pos / DEVICE_ALIGNMENT) + "/" + std::to_string(log[c].phase);
        }
        trace += " ";
    }
    INFO(kind.name << ": " << total << " operations, " << headers << " header writes: " << trace);
    REQUIRE(headers >= 4);
    if (g_trim) {
        bool discarded = false;
        for (const auto& op: log) {
            discarded |= op.kind == 'd';
        }
        REQUIRE(discarded);
    }
    if (grows) {
        bool grew = false;
        for (const auto& op: log) {
            grew |= op.kind == 'g';
        }
        REQUIRE(grew);
    }

    for (uint64_t k = 1; k <= total + 1; k++)
    {
        for (auto mode: {CrashDevice::Mode::kill, CrashDevice::Mode::lose})
        {
            const char* mode_name = mode == CrashDevice::Mode::kill ? "kill" : "lose";
            INFO("crash at operation " << k << " of " << total << " (" << mode_name << ")");

            CrashDevice device(image, k);
            {
                int phase = 0;
                auto store = with_trim(open_device_swmr_store(std::make_unique<LentDevice>(device, nullptr, &phase), kind.kind));
                try {
                    work.run(store, phase);
                }
                catch (...) {
                }
            }
            REQUIRE(device.crashed() == (k <= total));

            auto survivor = device.survivor(mode);
            int phase = predict(log, k, mode);
            recover_and_continue(kind, survivor, work.phases, phase, torn_header_phase(log, k, mode));
        }
    }
}

}

TEST_CASE("SWMR crash gate: every operation of a run, kill and lose", "[swmr][crash]")
{
    for (const Kind& kind: {Kind{"Cow", SWMRProfileKind::COW}, Kind{"CowLite", SWMRProfileKind::COW_LITE},
                            Kind{"OLTP", SWMRProfileKind::OLTP}}) {
        DYNAMIC_SECTION(kind.name) {
            crash_gate(kind);
        }
    }
}

// The store grows in the middle of the run: a crash at every operation,
// the growth's and those after it included, keeps a store that opens at its
// last consistency point (docs/swmr-file-growth-design.md, F2). Cow joined
// when its block IDs came from a counter (docs/cow-block-ids.md, B5): its
// BlockMap is the same in every run, and so are the operations.
TEST_CASE("SWMR crash gate: a store that grows", "[swmr][crash]")
{
    g_pad = std::string(600, 'g');
    for (const Kind& kind: {Kind{"Cow", SWMRProfileKind::COW}, Kind{"CowLite", SWMRProfileKind::COW_LITE},
                            Kind{"OLTP", SWMRProfileKind::OLTP}}) {
        DYNAMIC_SECTION(kind.name) {
            crash_gate(kind, 2ull << 20, true);
        }
    }
    g_pad.clear();
}

// B8, B9 (docs/cow-block-ids.md): the gate's stores are too small for the
// BlockMap's sweeps (1,024 dead IDs, a quarter): with the trigger at 8 and
// a sixteenth, transient snapshots, a churned image and longer
// entries, the gated commits sweep in windows and append their new IDs in
// chunks, and a crash at every operation of them keeps a store that opens
// at its last consistency point and checks clean.
TEST_CASE("SWMR crash gate: Cow's BlockMap sweeps and batches", "[swmr][crash]")
{
    ::setenv("MEMORIA_COW_DEAD_IDS_MIN", "8", 1);
    ::setenv("MEMORIA_COW_DEAD_IDS_SHARE", "16", 1);
    g_pad = std::string(200, 's');
    g_persistent = false;
    g_churn = 6;
    crash_gate(Kind{"Cow", SWMRProfileKind::COW});
    g_churn = 0;
    g_persistent = true;
    g_pad.clear();
    ::unsetenv("MEMORIA_COW_DEAD_IDS_MIN");
    ::unsetenv("MEMORIA_COW_DEAD_IDS_SHARE");
}

// D1, D2 (docs/raw-device-design.md): a trim pass over every free run at
// every consistency point, and a crash at every operation, the discards'
// included: a recovery never reads a discarded block (the crash device reads
// one as DISCARDED_BYTE, which fails the block's checks), and the store
// continues and checks clean.
TEST_CASE("SWMR crash gate: trimming at every consistency point", "[swmr][crash][discard]")
{
    g_trim = SWMRTrimPolicy{.mode = SWMRTrimMode::ON, .min_run = 4096, .after = 0};
    for (const Kind& kind: {Kind{"Cow", SWMRProfileKind::COW}, Kind{"CowLite", SWMRProfileKind::COW_LITE},
                            Kind{"OLTP", SWMRProfileKind::OLTP}}) {
        DYNAMIC_SECTION(kind.name) {
            crash_gate(kind);
        }
    }
    g_trim.reset();
}

// HS6, E23: a store created over an old store's image, crashed at every
// operation of the create: once a slot of the new store was written, what
// survives never opens as the old store (its other slot outlived the
// create's first slot write). The slots are zeroed first.
TEST_CASE("SWMR crash gate: a create over an old store's image", "[swmr][crash]")
{
    init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        std::vector<uint8_t> zeros(STORE_SIZE);
        CrashDevice old_dev(zeros, 0);
        {
            auto store = create_device_swmr_store(std::make_unique<LentDevice>(old_dev, nullptr, nullptr), kind);
            for (int c = 0; c < 3; c++) {
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    auto ctr = c == 0 ? create(snp, SetT(), set_id()) : find<SetT>(snp, set_id());
                    ctr->upsert(entry(c));
                }));
            }
            store->close();
        }
        const auto image = old_dev.survivor(CrashDevice::Mode::kill);
        for (uint64_t k = 1; k < 400; k++)
        {
            CrashDevice device(image, k);
            try {
                auto store = create_device_swmr_store(std::make_unique<LentDevice>(device, nullptr, nullptr), kind);
                store->close();
            }
            catch (...) {}
            if (!device.crashed()) {
                break;
            }
            for (auto mode: {CrashDevice::Mode::kill, CrashDevice::Mode::lose})
            {
                INFO("crash at " << k << (mode == CrashDevice::Mode::kill ? " kill" : " lose"));
                auto survivor = device.survivor(mode);
                // The create wrote nothing of its own in the slots yet (each
                // byte the old one or zeroed: a zeroing write, maybe torn):
                // the old store may open, its blocks untouched.
                bool untouched = true;
                for (uint64_t i = 0; i < HEADER_END; i++) {
                    untouched = untouched && (survivor[i] == image[i] || survivor[i] == 0);
                }
                if (untouched) {
                    continue;
                }
                std::string res = "no store";
                try {
                    auto st = open_device_swmr_store(std::make_unique<RamDevice>(std::span<uint8_t>(survivor)), kind);
                    auto snp = st->open();
                    res = snp->find(set_id()) ? "the old store" : "a new store";
                    snp.reset();
                    st->close();
                }
                catch (const std::exception& ex) {
                    res = std::string("error: ") + ex.what();
                }
                INFO(res);
                CHECK(res != "the old store");
            }
        }
    }
}
