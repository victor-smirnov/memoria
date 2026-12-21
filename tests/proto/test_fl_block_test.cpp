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

// The container as the store sees it (bt_c_block.hpp, bt_cr_walk.hpp,
// factory/assembly.hpp, the nodes' serialization): the block API
// (CtrBlock: the tree's nodes, their children, packed structures, data
// events, validation), statistics, the walk over the tree, the container
// type's operations the store calls (check, walk, for_each_ctr_node,
// clone_ctr, an instance for a read-only snapshot), drop and cleanup, and a
// store written to a stream and read back (each node serialized and
// deserialized).

#include "test_fl_support.hpp"

#include <memoria/profiles/common/block_operations.hpp>
#include <memoria/profiles/common/container_operations.hpp>

#include <filesystem>
#include <set>
#include <sstream>

using namespace memoria;
using namespace memoria::proto;
using namespace memoria::proto::test;

namespace {

using BlockPtr = decltype(std::declval<Fl&>().api().root_block());

// Every block of the tree by the block API, root first, depth first.
void collect(const BlockPtr& b, std::vector<BlockPtr>& out)
{
    out.push_back(b);
    for (auto& c: b->children()) {
        collect(c, out);
    }
}

struct CountingWalker: ContainerWalkerBase<CowProfile> {
    size_t ctrs{}, ctrs_ended{}, roots{}, roots_ended{}, root_leaves{}, branches{}, branches_ended{}, leaves{};
    void beginCtr(const char*, const CtrID&, const BlockID&) override { ctrs++; }
    void endCtr() override { ctrs_ended++; }
    void beginRoot(const BlockType*) override { roots++; }
    void endRoot() override { roots_ended++; }
    void ctr_begin_node(const BlockType*) override { branches++; }
    void ctr_end_node() override { branches_ended++; }
    void rootLeaf(const BlockType*) override { root_leaves++; }
    void leaf(const BlockType*) override { leaves++; }
};

}

// ---------------------------------------------------------------------------
// The block API

TEST_CASE("block: the tree by the block API: levels, children, next leaves", "[proto][block]")
{
    Fl f;
    f.grow(3);
    auto root = f.api().root_block();
    REQUIRE(root);
    CHECK(root->is_root());
    CHECK(!root->is_leaf());
    CHECK(root->level() == f.height() - 1);
    CHECK(root->size_bytes() > 0);
    CHECK(root->data() != nullptr);

    std::vector<BlockPtr> all;
    collect(root, all);
    size_t leaves = 0;
    for (auto& b: all) {
        if (b->is_leaf()) {
            leaves++;
            CHECK(b->level() == 0);
            CHECK(b->children_count() == 0);
        }
        else {
            CHECK(b->children_count() == b->children().size());
            size_t n = 0;
            b->for_each_child_id([&](size_t idx, AnyID id) {
                CHECK(idx == n++);
                CHECK(b->child_index(id) == Optional<size_t>{idx});
                CHECK(b->child(idx)->block_id() == id);
                CHECK(b->child(idx)->level() + 1 == b->level());
            });
            CHECK(n == b->children_count());
        }
        CHECK(b->block_uid() != AnyID{});
        CHECK(b->validate());
    }
    CHECK(leaves + 1 == f.leaf_starts().size());

    auto st = f.api().stats(true);
    CHECK(st.has_node_counts);
    CHECK(st.leaf_nodes == leaves);
    CHECK(st.leaf_nodes + st.branch_nodes == all.size());
    CHECK(st.height == f.height());
    CHECK(st.bytes > 0);
    CHECK(st.root_id == root->block_id());
    auto st0 = f.api().stats(false);
    CHECK(!st0.has_node_counts);
    CHECK(st0.height == f.height());
}

TEST_CASE("block: a missing child and a foreign ID", "[proto][block]")
{
    Fl f;
    f.grow(2);
    auto root = f.api().root_block();
    CHECK_THROWS(root->child(root->children_count()));
    CHECK(!root->child_index(AnyID{}));
    auto leaf = root->child(0);
    CHECK(!leaf->child_index(root->block_id()));
}

TEST_CASE("block: find_block by a block's ID", "[proto][block]")
{
    Fl f;
    f.grow(3);
    std::vector<BlockPtr> all;
    collect(f.api().root_block(), all);
    for (size_t c = 0; c < all.size(); c += 7) {
        auto b = f.api().find_block(all[c]->block_id());
        REQUIRE(b);
        CHECK(b->block_id() == all[c]->block_id());
        CHECK(b->level() == all[c]->level());
    }
}

TEST_CASE("block: packed structures of a branch and a leaf", "[proto][block]")
{
    Fl f;
    f.grow(3, "knnsss");
    auto root = f.api().root_block();
    auto ps = root->packed_structs();
    CHECK(!ps.empty());
    for (auto& p: ps) {
        CHECK(!p.type.empty());
        CHECK(p.validation.empty());
    }
    BlockPtr leaf = root;
    while (!leaf->is_leaf()) {
        leaf = leaf->child(0);
    }
    auto lps = leaf->packed_structs();
    CHECK(lps.size() >= 4);
    for (auto& p: lps) {
        CHECK(p.validation.empty());
    }
}

TEST_CASE("block: describe and data events of a root, a branch, a leaf", "[proto][block]")
{
    Fl f;
    f.grow(3, "kns");
    auto root = f.api().root_block();
    std::vector<BlockPtr> some{root, root->child(0)};
    BlockPtr leaf = root;
    while (!leaf->is_leaf()) {
        leaf = leaf->child(leaf->children_count() - 1);
    }
    some.push_back(leaf);
    for (auto& b: some) {
        std::stringstream text;
        b->describe(text);
        CHECK(text.str().size() > 100);
        std::stringstream events;
        TextBlockDumper dumper(events);
        b->generate_data_events(dumper);
        CHECK(events.str().size() > 100);
    }
    // A leaf next to another names it.
    auto first = root;
    while (!first->is_leaf()) {
        first = first->child(0);
    }
    (void)first->next_leaf_id();
}

TEST_CASE("block: a single-leaf tree", "[proto][block]")
{
    Fl f;
    f.append(make_elems(10));
    auto root = f.api().root_block();
    CHECK(root->is_root());
    CHECK(root->is_leaf());
    CHECK(root->children().empty());
    std::stringstream text;
    root->describe(text);
    CHECK(!text.str().empty());
    auto st = f.api().stats(true);
    CHECK(st.leaf_nodes == 1);
    CHECK(st.branch_nodes == 0);
}

TEST_CASE("block: the container's type", "[proto][block]")
{
    Fl f;
    auto& api = f.api();
    CHECK(api.is_castable_to(api.type_hash()));
    CHECK(!api.is_castable_to(api.type_hash() + 1));
    CHECK(!api.describe_type().is_empty());
    CHECK(!api.describe_datatype().is_empty());
    CHECK(api.api_type_info() != typeid(void));
    CHECK(api.shared_self().get() == &api);
    CHECK(api.name() == f.ctr().name());
}

// ---------------------------------------------------------------------------
// The walk

TEST_CASE("walk: every node once, roots and leaves told apart", "[proto][block]")
{
    Fl f;
    f.grow(3);
    CountingWalker w;
    value_or_throw(f.ctr().ctr_walk_tree(&w));
    auto st = f.api().stats(true);
    CHECK(w.ctrs == 1);
    CHECK(w.ctrs_ended == 1);
    CHECK(w.roots == 1);
    CHECK(w.roots_ended == 1);
    CHECK(w.root_leaves == 0);
    CHECK(w.branches + 1 == st.branch_nodes);
    CHECK(w.branches_ended == w.branches);
    CHECK(w.leaves == st.leaf_nodes);
}

TEST_CASE("walk: a single-leaf tree is a root leaf", "[proto][block]")
{
    Fl f;
    f.append(make_elems(10));
    CountingWalker w;
    value_or_throw(f.ctr().ctr_walk_tree(&w));
    CHECK(w.root_leaves == 1);
    CHECK(w.roots == 0);
    CHECK(w.leaves == 0);
}

// ---------------------------------------------------------------------------
// What the store calls

TEST_CASE("store: the snapshot's check runs the container's", "[proto][block]")
{
    Fl f;
    f.grow(3);
    size_t problems = 0;
    f.snapshot()->check([&](CheckSeverity, const U8String&) { problems++; });
    CHECK(problems == 0);
}

TEST_CASE("store: clone_ctr is not supported by the prototype's containers", "[proto][block]")
{
    Fl f;
    f.grow(2);
    CtrID id2(77, 78, 79, 80);
    id2.set_type(UID256::Type::TYPE1);
    CHECK_THROWS(f.snapshot()->clone_ctr(f.ctr().name(), id2));
    f.verify();
}

TEST_CASE("store: a committed snapshot opened anew gives a read-only instance", "[proto][block]")
{
    Fl f;
    f.grow(3);
    const Model m = f.model();
    auto snp_id = f.snapshot()->uuid();
    const CtrID name = f.ctr().name();
    f.commit_and_branch();

    auto ro = f.store()->find(snp_id);
    REQUIRE(ro);
    auto ref = ro->find(name);
    REQUIRE(ref);
    std::vector<BlockPtr> all;
    collect(ref->root_block(), all);
    CHECK(all.size() == f.api().stats(true).leaf_nodes + f.api().stats(true).branch_nodes);
    size_t problems = 0;
    ref->check([&](CheckSeverity, const U8String&) { problems++; });
    CHECK(problems == 0);
}

TEST_CASE("store: drop removes the container from the snapshot", "[proto][block]")
{
    Fl f;
    f.grow(3);
    const CtrID name = f.ctr().name();
    CHECK(f.snapshot()->drop_ctr(name));
    CHECK(!f.snapshot()->find(name));
}

TEST_CASE("store: cleanup leaves an empty tree", "[proto][block]")
{
    Fl f;
    f.grow(3);
    f.api().cleanup();
    f.model().clear();
    CHECK(f.height() == 1);
    f.verify();
    f.append(make_elems(2000));
    f.verify();
}

TEST_CASE("store: written and read back, the container is the same", "[proto][block]")
{
    // The memory store writes every block serialized (cow_serialize() of
    // the nodes) and reads it back (deserialize()).
    Fl f;
    f.grow(3, "knnsss");
    f.api().set_ctr_property("p", "v");
    const Model m = f.model();
    const CtrID name = f.ctr().name();
    auto snp_id = f.snapshot()->uuid();
    ::memoria::store::internal::commit(f.snapshot());

    auto path = std::filesystem::temp_directory_path() / fmt::format("memoria-proto-{}.mma", ::getpid());
    f.store()->store(U8String(path.string()));
    auto loaded = load_memory_store(U8String(path.string()));
    std::filesystem::remove(path);

    auto snp = loaded->find(snp_id);
    REQUIRE(snp);
    auto ref = snp->find(name);
    REQUIRE(ref);
    // A committed snapshot: a read-only instance.
    auto* c = dynamic_cast<TestFLRead<CowProfile>*>(ref.get());
    REQUIRE(c);
    CHECK(Fl::contents(*c) == m);
    CHECK(c->get_ctr_property("p").value() == "v");

    // A branch of the loaded store changes it.
    (void)(snp->write([&](auto& br) {
        auto ref2 = br.find(name);
        auto* c2 = dynamic_cast<Ctr*>(ref2.get());
        REQUIRE(c2);
        c2->ctr_mutate([&]() -> Expected<void> {
            return c2->ctr_remove_ss_positions(0, 100);
        });
        CHECK(Fl::contents(*c2).size() == m.size() - 100);
        br.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
