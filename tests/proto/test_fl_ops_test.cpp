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

// The container type's operations as a store calls them
// (factory/assembly.hpp: ContainerOperations, found by the type hash of a
// root block), and the checks of a tree whose nodes are corrupt
// (branch_node.hpp validate_header() and validate_allocator(), the branch
// node's children, bt_c_checks.hpp): each test spoils one field of one
// node of a fresh tree, expects the check to name it, restores the field
// and expects a clean check.

#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/lsan_interface.h>
#endif
#include "test_fl_support.hpp"

#include <memoria/profiles/common/container_operations.hpp>
#include <memoria/profiles/common/metadata.hpp>

#include <set>
#include <sstream>

#include <memoria/core/tools/assert.hpp>

using namespace memoria;
using namespace memoria::proto;
using namespace memoria::proto::test;

namespace {

auto& operations(Fl& f)
{
    auto root = value_or_throw(f.ctr().ctr_get_root_node());
    return ProfileMetadata<CowProfile>::local()->get_container_operations(root->header().ctr_type_hash());
}

std::vector<std::string> problems_of(Fl& f)
{
    std::vector<std::string> out;
    f.ctr().check([&](CheckSeverity, const U8String& msg) { out.push_back(msg.to_std_string()); });
    for (size_t c = 0; c < out.size() && c < 3; c++) {
        UNSCOPED_INFO(out[c].substr(0, 400));
    }
    return out;
}

bool mentions(const std::vector<std::string>& msgs, std::string_view text)
{
    for (auto& m: msgs) {
        if (m.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

struct NodesWalker: ContainerWalkerBase<CowProfile> {
    size_t nodes{};
    void beginRoot(const BlockType*) override { nodes++; }
    void ctr_begin_node(const BlockType*) override { nodes++; }
    void rootLeaf(const BlockType*) override { nodes++; }
    void leaf(const BlockType*) override { nodes++; }
};

}

// ---------------------------------------------------------------------------
// The container type's operations

TEST_CASE("ops: names and signatures of the container type", "[proto][ops]")
{
    Fl f;
    auto& ops = operations(f);
    REQUIRE(ops);
    CHECK(!ops->ctr_name().is_empty());
    CHECK(!ops->ctr_type_name().is_empty());
    CHECK(ops->data_type_decl_signature() == f.api().describe_datatype());
}

TEST_CASE("ops: check, walk and for_each_ctr_node by the container's name", "[proto][ops]")
{
    Fl f;
    f.grow(3);
    auto& ops = operations(f);
    auto alloc = f.ctr().store().self_ptr();
    size_t problems = 0;
    ops->check(f.ctr().name(), alloc, [&](CheckSeverity, const U8String&) { problems++; });
    CHECK(problems == 0);

    auto st = f.api().stats(true);
    NodesWalker w;
    ops->walk(f.ctr().name(), alloc, &w);
    CHECK(w.nodes == st.leaf_nodes + st.branch_nodes);

    size_t nodes = 0;
    std::set<std::string> ids;
    ops->for_each_ctr_node(f.ctr().name(), alloc, [&](const auto&, const auto& id, const auto* block) {
        nodes++;
        CHECK(block != nullptr);
        ids.insert(fmt::format("{}", id));
    });
    CHECK(nodes == st.leaf_nodes + st.branch_nodes);
    CHECK(ids.size() == nodes);
}

TEST_CASE("ops: a name the snapshot does not have", "[proto][ops]")
{
    Fl f;
    auto& ops = operations(f);
    CtrID other(901, 902, 903, 904);
    other.set_type(UID256::Type::TYPE1);
    CHECK_THROWS(ops->check(other, f.ctr().store().self_ptr(), [](CheckSeverity, const U8String&) {}));
}

TEST_CASE("ops: the root block's container ID, block descriptions, instances", "[proto][ops]")
{
    Fl f;
    f.grow(2);
    f.insert(1, make_elems(5));
    auto& ops = operations(f);
    auto alloc = f.ctr().store().self_ptr();
    auto root_id = f.ctr().root();
    auto root = value_or_throw(f.ctr().store().getBlock(root_id));
    CHECK(ops->get_ctr_id(root) == f.ctr().name());

    auto d = ops->describe_block1(root_id, alloc);
    (void)d;

    for (bool writable: {false, true}) {
        auto shared = ops->create_ctr_instance(root, &f.ctr().store(), writable);
        REQUIRE(shared);
        CHECK(shared->name() == f.ctr().name());
        CHECK(shared->tree_height() == f.height());
        auto unique = ops->create_ctr_instance(alloc, root, writable);
        REQUIRE(unique);
        CHECK(unique->name() == f.ctr().name());
    }
}

TEST_CASE("ops: a read-only instance refuses changes", "[proto][ops]")
{
    Fl f;
    f.grow(2);
    auto& ops = operations(f);
    auto root = value_or_throw(f.ctr().store().getBlock(f.ctr().root()));
    auto ro = ops->create_ctr_instance(root, &f.ctr().store(), false);
    auto* rc = dynamic_cast<TestFLRead<CowProfile>*>(ro.get());
    REQUIRE(rc);
    auto path = value_or_throw(rc->ctr_seek_ss(10))->path();
    CHECK(!rc->writable_update_path(path, 0));
    CHECK(!rc->writable_cow_clone_path(path, 0));
}

// ---------------------------------------------------------------------------
// Corrupt nodes

namespace {

// A leaf in the middle of a three-level tree, its path made mutable.
auto mutable_leaf_path(Fl& f)
{
    auto ii = f.seek(f.size() / 2);
    auto path = ii->path();
    value_or_throw(f.ctr().ctr_cow_clone_path(path, 0));
    return path;
}

}

TEST_CASE("corrupt: a leaf whose header says branch", "[proto][corrupt]")
{
    // The check reports the node and does not read it as a branch.
    Fl f;
    f.grow(3);
    auto path = mutable_leaf_path(f);
    const auto id = path.leaf()->id();
    path.leaf().as_mutable()->set_leaf(false);
    CHECK(mentions(problems_of(f), "is corrupt"));
    auto v = f.api().find_block(id.as_any_id())->validate();
    REQUIRE(!v);
    CHECK(to_string(v.error()).find("the header says branch") != std::string::npos);
    path.leaf().as_mutable()->set_leaf(true);
    CHECK(problems_of(f).empty());
}

TEST_CASE("corrupt: a leaf at level 2", "[proto][corrupt]")
{
    // Its parent's read of it finds the level wrong (ctr_get_node_child()).
    Fl f;
    f.grow(3);
    auto path = mutable_leaf_path(f);
    const auto id = path.leaf()->id();
    path.leaf().as_mutable()->level() = 2;
    CHECK(mentions(problems_of(f), "is corrupt"));
    auto v = f.api().find_block(id.as_any_id())->validate();
    REQUIRE(!v);
    CHECK(to_string(v.error()).find("a leaf at level 2") != std::string::npos);
    path.leaf().as_mutable()->level() = 0;
    CHECK(problems_of(f).empty());
}

TEST_CASE("corrupt: a branch at the wrong level", "[proto][corrupt]")
{
    Fl f(512);
    f.grow(4);
    auto path = mutable_leaf_path(f);
    const int32_t level = path[1]->level();
    path[1].as_mutable()->level() = level + 1;
    CHECK(mentions(problems_of(f), "is corrupt"));
    path[1].as_mutable()->level() = level;
    CHECK(problems_of(f).empty());
}

TEST_CASE("corrupt: a non-root node marked root", "[proto][corrupt]")
{
    Fl f;
    f.grow(3);
    auto path = mutable_leaf_path(f);
    const auto id = path.leaf()->id();
    path.leaf().as_mutable()->set_root(true);
    CHECK(mentions(problems_of(f), "is corrupt"));
    auto v = f.api().find_block(id.as_any_id())->validate();
    REQUIRE(!v);
    CHECK(to_string(v.error()).find("a root node without root metadata") != std::string::npos);
    path.leaf().as_mutable()->set_root(false);
    CHECK(problems_of(f).empty());
}

TEST_CASE("corrupt: a root not marked root", "[proto][corrupt]")
{
    // The container does not load its root (ctr_get_root_node()); the
    // check reports it.
    Fl f;
    f.grow(3);
    auto path = mutable_leaf_path(f);
    const auto id = path.root()->id();
    path.root().as_mutable()->set_root(false);
    CHECK_THROWS(f.api().root_block());
    CHECK(mentions(problems_of(f), "is corrupt"));
    auto v = f.api().find_block(id.as_any_id())->validate();
    REQUIRE(!v);
    CHECK(to_string(v.error()).find("root metadata") != std::string::npos);
    path.root().as_mutable()->set_root(true);
    CHECK(problems_of(f).empty());
}

TEST_CASE("corrupt: a block size too small for the node", "[proto][corrupt]")
{
    Fl f;
    f.grow(3);
    auto path = mutable_leaf_path(f);
    const auto id = path.leaf()->id();
    const auto size = path.leaf()->header().memory_block_size();
    path.leaf().as_mutable()->header().set_memory_block_size(16);
    auto v = f.api().find_block(id.as_any_id())->validate();
    REQUIRE(!v);
    CHECK(to_string(v.error()).find("cannot hold the node header") != std::string::npos);
    CHECK(f.api().find_block(id.as_any_id())->packed_structs().empty());
    CHECK(mentions(problems_of(f), "is corrupt"));
    path.leaf().as_mutable()->header().set_memory_block_size(size);
    CHECK(problems_of(f).empty());
}

TEST_CASE("corrupt: a branch child with a null ID", "[proto][corrupt]")
{
    Fl f;
    f.grow(3);
    auto path = mutable_leaf_path(f);
    auto parent = path[1];
    const auto pid = parent->id();
    auto old = value_or_throw(f.ctr().ctr_set_child_id(parent.as_mutable(), 0, decltype(pid){}));
    auto v = f.api().find_block(pid.as_any_id())->validate();
    REQUIRE(!v);
    CHECK(to_string(v.error()).find("null ID") != std::string::npos);
    CHECK(mentions(problems_of(f), "is corrupt"));
    value_or_throw(f.ctr().ctr_set_child_id(parent.as_mutable(), 0, old));
    CHECK(problems_of(f).empty());
}

TEST_CASE("corrupt: a branch with the same child twice", "[proto][corrupt]")
{
    Fl f;
    f.grow(3);
    auto path = mutable_leaf_path(f);
    auto parent = path[1];
    REQUIRE(f.ctr().ctr_get_node_size(parent, 0) >= 2);
    auto first = f.ctr().ctr_get_child_ids(parent)[0];
    auto old = value_or_throw(f.ctr().ctr_set_child_id(parent.as_mutable(), 1, first));
    CHECK(mentions(problems_of(f), "duplicate child id"));
    value_or_throw(f.ctr().ctr_set_child_id(parent.as_mutable(), 1, old));
    CHECK(problems_of(f).empty());
}

TEST_CASE("corrupt: a leaf's content changed without its parents", "[proto][corrupt]")
{
    // Sums and counts of the branches no longer match the leaf.
    Fl f;
    f.grow(3);
    auto path = mutable_leaf_path(f);
    auto start = value_or_throw(f.ctr().ctr_seek_ss(f.size() / 2))->iter_leaf_positions();
    auto end = start;
    end[3] += 3;
    // The positions of 3 elements of "kns" from the structure stream on.
    auto e = f.seek(f.size() / 2 + 3)->iter_leaf_positions();
    f.ctr().leaf_dispatcher().dispatch(path.leaf().as_mutable(), typename bt::LeafWCommonPart<TestFLCtx<CowProfile>>::RemoveSpaceFn(), start, e);
    auto msgs = problems_of(f);
    CHECK(!msgs.empty());
}

// ---------------------------------------------------------------------------
// Direct calls

TEST_CASE("ops: a leaf and a branch below the root upsized and downsized", "[proto][ops]")
{
    // The copy replaces the node in its parent (ctr_resize_block()).
    Fl f;
    f.grow(3);
    for (size_t level: {size_t{0}, size_t{1}}) {
        INFO("level " << level);
        auto path = f.seek(f.size() / 3)->path();
        const auto size = path[level]->header().memory_block_size();
        f.ctr().ctr_mutate([&]() -> Expected<void> {
            return f.ctr().ctr_upsize_node_2x(path, level);
        });
        auto path2 = f.seek(f.size() / 3)->path();
        CHECK(path2[level]->header().memory_block_size() == size * 2);
        f.verify();
        f.ctr().ctr_mutate([&]() -> Expected<void> {
            for (int c = 0; c < 4; c++) {
                LOGOS_TRY_VOID(f.ctr().ctr_upsize_node_2x(path2, level));
            }
            return f.ctr().ctr_downsize_node(path2, level);
        });
        CHECK(f.seek(f.size() / 3)->path()[level]->header().memory_block_size() == 8192);
        f.verify();
        f.insert(f.size() / 3, make_elems(500));
        f.verify();
    }
}

TEST_CASE("ops: a writable instance updates and clones paths", "[proto][ops]")
{
    Fl f;
    f.grow(3);
    f.commit_and_branch();
    auto path = f.seek(10)->path();
    f.ctr().ctr_mutate([&]() -> Expected<void> {
        LOGOS_TRY_VOID(f.ctr().writable_cow_clone_path(path, 0));
        return f.ctr().writable_update_path(path, 0);
    });
    f.verify();
}

TEST_CASE("ops: node descriptions and sizes", "[proto][ops]")
{
    Fl f;
    f.grow(3);
    auto path = f.seek(f.size() / 2)->path();
    CHECK(!f.ctr().ctr_describe_node(path.leaf()).is_empty());
    CHECK(!f.ctr().ctr_describe_node(path.root()).is_empty());
    std::stringstream out;
    std::remove_cvref_t<decltype(path.leaf())> none;
    f.ctr().ctr_dump_node(none, out);
    CHECK(out.str().find("NULL") != std::string::npos);
    auto sizes = f.ctr().ctr_get_leaf_sizes(path.leaf());
    for (size_t s = 0; s < 4; s++) {
        CHECK(f.ctr().ctr_get_node_size(path.leaf(), s) == static_cast<size_t>(sizes[s]));
    }
    CHECK(f.ctr().ctr_get_parent_idx(path, path.size() - 1) == 0);
}

TEST_CASE("ops: containers that cannot be created", "[proto][ops]")
{
    Fl f;
    f.append(make_elems(10));
    // The same name twice.
    CHECK_THROWS(f.snapshot()->create(make_datatype_signature<TestFL>(), f.ctr().name()));
    // In a committed snapshot.
    auto committed = f.snapshot();
    f.commit_and_branch();
    CtrID other(501, 502, 503, 504);
    other.set_type(UID256::Type::TYPE1);
    CHECK_THROWS(committed->create(make_datatype_signature<TestFL>(), other));
}

TEST_CASE("ops: for_each_ctr_node of a single-leaf tree", "[proto][ops]")
{
    Fl f;
    f.append(make_elems(10));
    size_t nodes = 0;
    operations(f)->for_each_ctr_node(f.ctr().name(), f.ctr().store().self_ptr(), [&](const auto&, const auto&, const auto*) {
        nodes++;
    });
    CHECK(nodes == 1);
}

namespace {

constexpr bt::rides::Ride seek_counting = bt::rides::ride({
    .name  = "seek_counting",
    .start = bt::rides::from_root,
    .guide = bt::rides::gt(bt::rides::size(bt::rides::stream(3))),
    .also  = {bt::rides::sum(bt::rides::path(1, 1)), bt::rides::count(bt::rides::structure, bt::rides::symbol(0))},
});

}

TEST_CASE("corrupt: a branch with fewer elements than its parent says: the descent clamps", "[proto][corrupt]")
{
    // Three elements leave a leaf, its parent is updated, the root is not.
    // A seek into the root's count of the parent finds nothing in the
    // parent: it goes to the parent's last child and takes that child's
    // measures back (rides/walk.hpp descend()).
    Fl f;
    f.grow(3);
    REQUIRE(f.height() == 3);
    auto path = mutable_leaf_path(f);
    const auto pid = path[1]->id();
    auto starts = f.leaf_starts();
    size_t end = 0;
    for (size_t l = 0; l + 1 < starts.size(); l++) {
        if (f.seek(starts[l])->path()[1]->id() == pid) {
            end = starts[l + 1];
        }
    }
    REQUIRE(end > 0);

    auto ii = f.seek(f.size() / 2);
    REQUIRE(ii->path().leaf()->id() == path.leaf()->id());
    auto from = ii->iter_leaf_positions();
    auto to = f.seek(f.size() / 2 + 3)->iter_leaf_positions();
    REQUIRE(to[3] == from[3] + 3);
    f.ctr().leaf_dispatcher().dispatch(path.leaf().as_mutable(), typename bt::LeafWCommonPart<TestFLCtx<CowProfile>>::RemoveSpaceFn(), from, to);
    const size_t idx = f.ctr().ctr_get_child_idx(path[1], path.leaf()->id());
    auto entry = f.ctr().ctr_get_node_max_keys(path.leaf());
    REQUIRE(value_or_throw(f.ctr().ctr_update_branch_node(path[1], idx, entry)) == PkdUpdateStatus::SUCCESS);

    bt::rides::Result r;
    auto jj = value_or_throw(f.ctr().ctr_ride_root<seek_counting>(std::type_identity<Chunk>{}, uint64_t(end - 2), &r));
    REQUIRE(jj);
    CHECK(!problems_of(f).empty());
}

TEST_CASE("corrupt: a leaf whose data streams and structure stream disagree", "[proto][corrupt]")
{
    // A key leaves stream 0, its symbol stays in the structure stream.
    Fl f;
    f.grow(3);
    auto path = mutable_leaf_path(f);
    auto from = f.seek(f.size() / 2)->iter_leaf_positions();
    auto to = from;
    REQUIRE(f.ctr().ctr_get_leaf_sizes(path.leaf())[0] > from[0]);
    to[0] += 1;
    f.ctr().leaf_dispatcher().dispatch(path.leaf().as_mutable(), typename bt::LeafWCommonPart<TestFLCtx<CowProfile>>::RemoveSpaceFn(), from, to);
    CHECK(mentions(problems_of(f), "Leaf streams sizes check failed"));
}

namespace {

struct RemoveAllEntries {
    template <typename NodeSO>
    PkdUpdateStatus treeNode(NodeSO&& node, size_t n) const {
        return node.try_remove_entries(0, n);
    }
};

}

namespace {
// Allocations of this thread while it lives are not leaks to LeakSanitizer.
struct LsanDisabled {
#if defined(__SANITIZE_ADDRESS__)
    LsanDisabled() { __lsan_disable(); }
    ~LsanDisabled() { __lsan_enable(); }
#else
    LsanDisabled() {}
    ~LsanDisabled() {}
#endif
};
}

TEST_CASE("corrupt: a branch with no children", "[proto][corrupt]")
{
    // The branch's children can't be released: they are unreachable from it.
    // The leak is the damage's (X-R10), LeakSanitizer is told.
    LsanDisabled quiet;
    Fl f;
    f.grow(3);
    auto path = mutable_leaf_path(f);
    const auto pid = path[1]->id();
    const size_t n = f.ctr().ctr_get_node_size(path[1], 0);
    REQUIRE(f.ctr().branch_dispatcher().dispatch(path[1].as_mutable(), RemoveAllEntries(), n) == PkdUpdateStatus::SUCCESS);
    auto v = f.api().find_block(pid.as_any_id())->validate();
    REQUIRE(!v);
    CHECK(to_string(v.error()).find("no children") != std::string::npos);
    CHECK(mentions(problems_of(f), "is corrupt"));
}

// CORRUPT_DATA (ER3): a code bug, or branch sums damaged on the device.
TEST_CASE("ops: an iterator whose prefixes are not its path's: an error names the operation", "[proto][ops]")
{
    Fl f;
    f.grow(3);
    auto ii = f.seek(f.size() / 2);
    ii->iter_check_prefix();
    auto prefix = ii->iter_leaf_prefix();
    prefix[1] += 1;
    ii->iter_set_leaf_prefix(prefix);
    ii->iter_prefix_source("a test");
#ifndef NDEBUG
    try {
        ii->iter_check_prefix();
        FAIL("no error");
    }
    catch (const std::exception& ex) {
        CHECK(std::string(ex.what()).find("set by a test") != std::string::npos);
    }
#endif
}

TEST_CASE("ops: paths shortened, a root node made at the root's size, a child that is not there", "[proto][ops]")
{
    Fl f;
    f.grow(3);
    auto path = f.seek(10)->path();
    auto copy = path;
    copy.resize(1);
    CHECK(copy.size() == 1);
    CHECK(copy.leaf()->id() == path.leaf()->id());

    f.ctr().ctr_mutate([&]() -> Expected<void> {
        LOGOS_TRY(auto node, f.ctr().ctr_create_root_node(0, true));
        CHECK(node->is_root());
        CHECK(node->header().memory_block_size() > 0);
        return {};
    });
    f.verify();

    CHECK(f.ctr().ctr_find_child_idx(path[1], path.root()->id()) == std::numeric_limits<size_t>::max());
}

TEST_CASE("corrupt: a corrupt branch has no structures to describe", "[proto][corrupt]")
{
    Fl f;
    f.grow(3);
    auto path = mutable_leaf_path(f);

    const auto pid = path[1]->id();
    const auto size = path[1]->header().memory_block_size();
    path[1].as_mutable()->header().set_memory_block_size(16);
    CHECK(f.api().find_block(pid.as_any_id())->packed_structs().empty());
    path[1].as_mutable()->header().set_memory_block_size(size);
    CHECK(problems_of(f).empty());
}

TEST_CASE("corrupt: a node's allocator that says it has a parent", "[proto][corrupt]")
{
    Fl f;
    f.grow(3);
    auto path = mutable_leaf_path(f);
    const auto id = path.leaf()->id();
    // PackedAllocatable's only field, the offset (protected).
    auto* offset = reinterpret_cast<psize_t*>(&path.leaf().as_mutable()->allocator()->allocatable());
    REQUIRE(*offset == 0);
    *offset = 8;
    auto v = f.api().find_block(id.as_any_id())->validate();
    REQUIRE(!v);
    CHECK(to_string(v.error()).find("has a parent 8 bytes back") != std::string::npos);
    *offset = 0;
    CHECK(problems_of(f).empty());
}

TEST_CASE("corrupt: keys of a leaf out of order: the keys' structure reports it", "[proto][corrupt]")
{
    // The node is valid (its structures fit it); the keys' check() is not.
    Fl f;
    f.grow(3, "k");
    auto path = mutable_leaf_path(f);
    auto elems = f.seek(f.size() / 2)->leaf_elements();
    REQUIRE(elems.size() > 3);
    const uint64_t key = elems[2].num;
    auto* bytes = reinterpret_cast<uint8_t*>(path.leaf().as_mutable().block());
    const size_t size = static_cast<size_t>(path.leaf()->header().memory_block_size());
    size_t found = 0;
    for (size_t c = 0; c + sizeof(key) <= size; c++) {
        if (std::memcmp(bytes + c, &key, sizeof(key)) == 0) {
            const uint64_t smaller = 1;
            std::memcpy(bytes + c, &smaller, sizeof(smaller));
            found++;
        }
    }
    REQUIRE(found == 1);
    CHECK(mentions(problems_of(f), "out of order"));
}

TEST_CASE("ops: the next leaf of an iterator without prefixes; a path assigned to a shorter one", "[proto][ops]")
{
    Fl f;
    f.grow(3);
    auto ii = f.seek(10);
    ii->iter_invalidate_prefix();
    CHECK(value_or_throw(f.ctr().ctr_scan_next_leaf(*ii)));
    CHECK(!ii->iter_prefix_valid());

    auto path = f.seek(f.size() / 2)->path();
    auto shorter = path;
    shorter.resize(1);
    f.ctr().ctr_assign_path_nodes(path, shorter);
    CHECK(shorter.size() == path.size());
    CHECK(shorter.root()->id() == path.root()->id());
}
