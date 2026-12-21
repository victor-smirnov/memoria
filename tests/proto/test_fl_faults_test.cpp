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

// TestFL on TestSnapshot (test_store.hpp), a store that fails when a test
// says so: reads of blocks that fail (the error contexts of the reads, the
// rides' errors, the check's), and a store that reserves space
// (ctr_reserve_for_update()) and runs out of it.

#include "test_fl_support.hpp"
#include "test_store.hpp"

using namespace memoria;
using namespace memoria::proto;
using namespace memoria::proto::test;

namespace {

// Fails the read number `n` (from 0) after it is armed, and every one after
// it when `sticky`, with `code`.
struct ReadFault {
    long n;
    ErrorCode code{ErrorCode::IO};
    bool sticky{false};
    long seen{0};
    bool fired{false};

    Expected<void> operator()(const TestSnapshot::BlockID&)
    {
        if (seen++ >= n && (sticky || !fired)) {
            fired = true;
            return make_error(code, "injected read failure");
        }
        return {};
    }
};

// A TestFL on a TestSnapshot with its model.
struct Ts {
    SnpSharedPtr<TestSnapshot> snp = make_test_snapshot();
    TestSnapshot::CtrPtr ref;
    Ctr* ctr{};
    Model model;

    explicit Ts(int32_t block_size = 1024)
    {
        init_test_fl();
        CtrID id(5, 6, 7, 8);
        id.set_type(UID256::Type::TYPE1);
        ref = snp->create(make_datatype_signature<TestFL>(), id);
        ctr = dynamic_cast<Ctr*>(ref.get());
        REQUIRE(ctr);
        ctr->set_new_block_size(block_size);
    }

    // Appends `elems` (keys: KeyStep apart after the last).
    void append(Model elems)
    {
        uint64_t last = 0;
        for (auto& e: model) {
            if (e.stream == K) last = e.num;
        }
        for (auto& e: elems) {
            if (e.stream == K) e.num = (last += Fl::KeyStep);
        }
        size_t calls = 0, done = 0;
        ctr->ctr_mutate([&]() -> Expected<void> {
            LOGOS_TRY(auto ii, ctr->ctr_insert_ss(static_cast<uint64_t>(model.size()), Fl::producer(elems, BatchPlan{}, calls, done)));
            (void)ii;
            return {};
        });
        model.insert(model.end(), elems.begin(), elems.end());
    }

    void grow(size_t levels)
    {
        while (ctr->tree_height() < levels) {
            append(make_elems(500, "kns", model.size()));
        }
    }

    void verify() {
        CHECK(Fl::contents(*ctr) == model);
    }
};

}

TEST_CASE("faults: TestFL on the test store, as on the memory store", "[proto][faults]")
{
    Ts t;
    t.grow(3);
    t.verify();
    CHECK(t.snp->reads > 0);
    t.ctr->ctr_mutate([&]() -> Expected<void> {
        return t.ctr->ctr_remove_ss_positions(100, 2000);
    });
    t.model.erase(t.model.begin() + 100, t.model.begin() + 2100);
    t.verify();
    const size_t blocks = t.snp->blocks();
    CHECK(blocks > 0);
    CHECK(t.snp->drop_ctr(t.ctr->name()));
    t.ref.reset();
    CHECK(t.snp->blocks() == 0);
}

// ---------------------------------------------------------------------------
// Space

TEST_CASE("faults: a store that reserves space: 3H + 2 blocks per stream and path", "[proto][faults]")
{
    Ts t;
    t.grow(3);
    t.snp->reserves_space_ = true;
    t.snp->reserved_blocks = 0;
    t.append(make_elems(10));
    const uint64_t h = t.ctr->tree_height();
    CHECK(t.snp->reserved_blocks == 4 * (3 * h + 2));
    t.verify();
}

TEST_CASE("faults: out of space before a mutation: nothing changes, the snapshot stays usable", "[proto][faults]")
{
    Ts t;
    t.grow(3);
    const Model before = t.model;
    const size_t blocks = t.snp->blocks();
    t.snp->reserves_space_ = true;
    t.snp->on_reserve = [](const auto&, uint64_t, int32_t) -> Expected<void> {
        return make_error(ErrorCode::OUT_OF_SPACE, "no room");
    };
    CHECK_THROWS(t.append(make_elems(100)));
    t.model = before;
    CHECK(!t.snp->is_failed());
    CHECK(t.snp->blocks() == blocks);
    t.verify();
    t.snp->on_reserve = nullptr;
    t.append(make_elems(100));
    t.verify();
}

TEST_CASE("faults: out of space for a new container", "[proto][faults]")
{
    init_test_fl();
    auto snp = make_test_snapshot();
    snp->on_reserve = [](const auto&, uint64_t, int32_t) -> Expected<void> {
        return make_error(ErrorCode::OUT_OF_SPACE, "no room");
    };
    CtrID id(9, 9, 9, 9);
    id.set_type(UID256::Type::TYPE1);
    CHECK_THROWS(snp->create(make_datatype_signature<TestFL>(), id));
    CHECK(snp->blocks() == 0);
}

// ---------------------------------------------------------------------------
// Reads that fail

TEST_CASE("faults: a failed read in a seek, a ride from a position, a leaf step", "[proto][faults]")
{
    // Each read of the operations fails in turn: an error (thrown at the
    // API, an Expected below it) names the block, and the container is as it was.
    Ts t;
    t.grow(3);
    const size_t pos = t.model.size() / 2;
    for (long n = 0; n < 6; n++) {
        INFO("read " << n);
        t.snp->on_read = ReadFault{n};
        auto r1 = t.ctr->ctr_seek_ss(pos);
        t.snp->on_read = nullptr;
        if (!r1) {
            CHECK(to_string(r1.error()).find("injected read failure") != std::string::npos);
        }

        auto ii = value_or_throw(t.ctr->ctr_seek_ss(pos));
        t.snp->on_read = ReadFault{n};
        auto r2 = t.ctr->ctr_ride_from<bt::rides::standard::skip_fw>(ii.get(), static_cast<size_t>(ii->leaf_pos()), uint64_t{2000});
        auto r3 = t.ctr->ctr_next_leaf(ii.get());
        t.snp->on_read = nullptr;
        (void)r2;
        (void)r3;
    }
    t.verify();
}

TEST_CASE("faults: a failed read in the check: an I/O error ends it, corrupt data is a finding", "[proto][faults]")
{
    Ts t;
    t.grow(3);
    for (long n = 0; n < 12; n += 3) {
        INFO("read " << n);
        t.snp->on_read = ReadFault{n, ErrorCode::IO};
        auto r = t.ctr->ctr_check_tree([](CheckSeverity, const U8String&) {});
        t.snp->on_read = nullptr;
        CHECK(!r);

        std::vector<std::string> found;
        t.snp->on_read = ReadFault{n, ErrorCode::CORRUPT_DATA};
        auto r2 = t.ctr->ctr_check_tree([&](CheckSeverity, const U8String& msg) { found.push_back(msg.to_std_string()); });
        t.snp->on_read = nullptr;
        CHECK(r2);
        CHECK(!found.empty());
    }
    t.verify();
}

TEST_CASE("faults: a failed read in a mutation fails it and the snapshot", "[proto][faults]")
{
    // After the failure the snapshot refuses updates (mark_failed()); reads
    // of it still work.
    for (long n = 0; n < 40; n += 4) {
        INFO("read " << n);
        Ts t;
        t.grow(3);
        t.snp->on_read = ReadFault{n};
        bool failed = false;
        try {
            if (n % 8) {
                t.append(make_elems(300));
            }
            else {
                t.ctr->ctr_mutate([&]() -> Expected<void> {
                    return t.ctr->ctr_remove_ss_positions(100, 1500);
                });
            }
        }
        catch (...) {
            failed = true;
        }
        t.snp->on_read = nullptr;
        if (failed) {
            CHECK(t.snp->is_failed());
            CHECK_THROWS(t.append(make_elems(5)));
        }
    }
}

// ---------------------------------------------------------------------------
// What the store says about blocks and names

TEST_CASE("faults: a name in use, nodes larger than the store's blocks", "[proto][faults]")
{
    Ts t;
    t.append(make_elems(10));
    try {
        t.snp->create(make_datatype_signature<TestFL>(), t.ctr->name());
        FAIL("created twice");
    }
    catch (const std::exception& ex) {
        CHECK(std::string(ex.what()).find("already exists") != std::string::npos);
    }

    auto snp = make_test_snapshot();
    snp->max_block_size_ = 256;
    CtrID id(3, 1, 4, 1);
    id.set_type(UID256::Type::TYPE1);
    try {
        snp->create(make_datatype_signature<TestFL>(), id);
        FAIL("created with nodes larger than the store's blocks");
    }
    catch (const std::exception& ex) {
        CHECK(std::string(ex.what()).find("the store's largest block is 256") != std::string::npos);
    }
}

TEST_CASE("faults: blocks the store does not count as allocated", "[proto][faults]")
{
    Ts t;
    t.grow(2);
    t.snp->allocated = [](const auto&) { return false; };
    std::vector<std::string> found;
    t.ctr->check([&](CheckSeverity, const U8String& msg) { found.push_back(msg.to_std_string()); });
    t.snp->allocated = nullptr;
    REQUIRE(!found.empty());
    CHECK(found[0].find("is not marked as allocated") != std::string::npos);
}

TEST_CASE("faults: a node resized by its block operations (a store that resizes blocks)", "[proto][faults]")
{
    Ts t;
    t.grow(3);
    auto path = value_or_throw(t.ctr->ctr_seek_ss(t.model.size() / 2))->path();
    for (size_t level: {size_t{0}, size_t{1}}) {
        auto node = path[level];
        const int32_t size = node->header().memory_block_size();
        auto& ops = ProfileMetadata<CowProfile>::local()->get_block_operations(node->header().ctr_type_hash(), node->header().block_type_hash());
        std::vector<uint8_t> buffer(static_cast<size_t>(size) * 2);
        std::memcpy(buffer.data(), node.block(), static_cast<size_t>(size));
        ops->resize(&node->header(), buffer.data(), static_cast<size_t>(size) * 2);
        auto* resized = reinterpret_cast<const ProfileBlockType<CowProfile>*>(buffer.data());
        CHECK(resized->memory_block_size() == size * 2);
    }
}

TEST_CASE("faults: an inactive snapshot: no new containers, no drops", "[proto][faults]")
{
    Ts t;
    t.append(make_elems(10));
    t.snp->active_ = false;
    CtrID id(2, 7, 1, 8);
    id.set_type(UID256::Type::TYPE1);
    CHECK_THROWS(t.snp->create(make_datatype_signature<TestFL>(), id));
    CHECK_THROWS(t.ctr->drop());
    t.snp->active_ = true;
    t.ctr->drop();
    t.ref.reset();
    CHECK(t.snp->blocks() == 0);
}

TEST_CASE("faults: a root of another container type", "[proto][faults]")
{
    // TestFL's instance on a TestFLV root.
    init_test_fl();
    auto snp = make_test_snapshot();
    CtrID id(8, 8, 8, 8);
    id.set_type(UID256::Type::TYPE1);
    auto ref = snp->create(make_datatype_signature<TestFLV>(), id);
    auto root = value_or_throw(snp->getBlock(value_or_throw(snp->getRootID(id))));
    auto fl = ProfileMetadata<CowProfile>::local()->get_container_operations(TypeHashV<TestFL>);
    CHECK_THROWS(fl->create_ctr_instance(snp->self_ptr(), root, false));
}

TEST_CASE("faults: a drop takes the referenced containers along; a dropped instance has no root", "[proto][faults]")
{
    Ts t;
    t.append(make_elems(10));
    CtrID other_id(4, 4, 4, 4);
    other_id.set_type(UID256::Type::TYPE1);
    auto other = t.snp->create(make_datatype_signature<TestFL>(), other_id);
    t.ctr->set_ctr_reference("other", other_id);
    t.ctr->dump_leafs(0);

    t.ctr->drop();
    CHECK(!value_or_throw(t.snp->hasRoot(other_id)));
    CHECK(!value_or_throw(t.snp->hasRoot(t.ctr->name())));

    // The instance is still held: its check finds no root, its mutations
    // reserve nothing for a tree that is not there.
    std::vector<std::string> found;
    value_or_throw(t.ctr->ctr_check_tree([&](CheckSeverity, const U8String& msg) { found.push_back(msg.to_std_string()); }));
    REQUIRE(found.size() == 1);
    CHECK(found[0].find("No root node") != std::string::npos);
    t.snp->reserves_space_ = true;
    value_or_throw(t.ctr->ctr_reserve_for_update());
}

TEST_CASE("faults: keys of a branch out of order: the keys' structure reports it", "[proto][faults]")
{
    // A branch's largest key of a child made smaller than the one before.
    Fl f;
    f.grow(3, "k");
    auto ii = f.seek(f.size() / 2);
    auto path = ii->path();
    value_or_throw(f.ctr().ctr_cow_clone_path(path, 0));
    const size_t idx = f.ctr().ctr_get_child_idx(path[1], path.leaf()->id());
    REQUIRE(idx > 0);
    const uint64_t key = ii->leaf_elements().back().num;
    auto* bytes = reinterpret_cast<uint8_t*>(path[1].as_mutable().block());
    const size_t size = static_cast<size_t>(path[1]->header().memory_block_size());
    size_t found = 0;
    for (size_t c = 0; c + sizeof(key) <= size; c++) {
        if (std::memcmp(bytes + c, &key, sizeof(key)) == 0) {
            const uint64_t smaller = 1;
            std::memcpy(bytes + c, &smaller, sizeof(smaller));
            found++;
        }
    }
    REQUIRE(found == 1);
    std::vector<std::string> msgs;
    f.ctr().check([&](CheckSeverity, const U8String& msg) { msgs.push_back(msg.to_std_string()); });
    bool out_of_order = false;
    for (auto& m: msgs) out_of_order = out_of_order || m.find("out of order") != std::string::npos;
    CHECK(out_of_order);
}
