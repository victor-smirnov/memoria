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

// The bugs the aimed model tests found, each as the short sequence of calls
// their reduction left (README.md, "Bugs found").

#include "tree_aim.hpp"

#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/api/map/map_api.hpp>

#include <catch2/catch_test_macros.hpp>

namespace memoria::tests::model {
namespace {

using MapT = Map<BigInt, BigInt>;

void append(CtrPtr<MapT>& ctr, int64_t& next, size_t n)
{
    size_t done = 0;
    ctr->append([&](auto& buf) {
        size_t batch = std::min<size_t>(n - done, 1000);
        for (size_t c = 0; c < batch; c++) {
            buf.keys().append(next);
            buf.values().append(next * 3);
            next += 2;
        }
        done += batch;
        return done >= n;
    });
}

// Keys `next`, `next` + 1000, ...: room between them for other keys.
void append_spaced(CtrPtr<MapT>& ctr, int64_t& next, size_t n)
{
    size_t done = 0;
    ctr->append([&](auto& buf) {
        size_t batch = std::min<size_t>(n - done, 1000);
        for (size_t c = 0; c < batch; c++) {
            buf.keys().append(next);
            buf.values().append(0);
            next += 1000;
        }
        done += batch;
        return done >= n;
    });
}

void expect_size_and_keys(const Trace& trace, CtrPtr<MapT>& ctr, const std::vector<int64_t>& keys)
{
    trace.expect_eq(static_cast<size_t>(ctr->size()), keys.size(), "size()");
    check_tree(trace, ctr);
    for (size_t c = 0; c < keys.size(); c += 97) {
        auto ii = ctr->find(keys[c]);
        trace.expect(ii->is_found(keys[c]), "key " + std::to_string(keys[c]) + " is not found");
    }
}

void expect_keys(const Trace& trace, CtrPtr<MapT>& ctr, int64_t first, size_t n)
{
    trace.expect_eq(static_cast<size_t>(ctr->size()), n, "size()");
    check_tree(trace, ctr);
    auto ii = ctr->first_entry();
    for (size_t c = 0; c < n; c++) {
        trace.expect(is_valid_chunk(ii), "entry " + std::to_string(c) + " is missing");
        trace.expect_eq(static_cast<int64_t>(ii->current_key()), first + static_cast<int64_t>(2 * c),
                        "key " + std::to_string(c));
        ii = ii->next(1);
    }
}

}

// A removal that empties the last leaf of a branch, whose next leaf is
// under another branch, left the leaf in the tree: the parents did not
// merge, and the previous leaf was not tried. The branch's entry for it
// had the maximum key 0, after larger ones.
TEST_CASE("model.regress.emptied_leaf") {
    run_seeds("model.regress.emptied_leaf", 1, [&](Trace& trace, Rng& rng) {
        Env env(StoreKind::memory, "model.regress.emptied_leaf");
        auto ctr = env.create<MapT>(ctr_id(21), 1024);

        // Keys 100 apart, then keys in the gaps: leaves split, and the
        // branches above them fill between half and full.
        std::vector<int64_t> keys;
        int64_t next = 1000;
        size_t done = 0;
        ctr->append([&](auto& buf) {
            size_t batch = std::min<size_t>(3000 - done, 1000);
            for (size_t c = 0; c < batch; c++) {
                buf.keys().append(next);
                buf.values().append(next);
                keys.push_back(next);
                next += 100;
            }
            done += batch;
            return done >= 3000;
        });
        for (size_t c = 0; c < 8000; c++) {
            int64_t k = 1000 + static_cast<int64_t>(rng(300000));
            if (!ctr->upsert_key(k, k)) {
                keys.insert(std::lower_bound(keys.begin(), keys.end(), k), k);
            }
        }
        trace.expect(ctr->tree_height() >= 3, "the tree has fewer than 3 levels");

        // Branches of level 1 next to each other that hold more children
        // together than any one does: they do not merge. The last leaf of
        // the first one is emptied key by key.
        size_t emptied = 0;
        for (size_t round = 0; round < 2; round++)
        {
            auto shape = shape_of(trace, StoreKind::memory, ctr);
            std::vector<const rd::ModelNode*> branches;
            size_t most = 0;
            for (auto& n: shape.nodes) {
                if (n.level == 1) {
                    branches.push_back(&n);
                    most = std::max(most, n.children.size());
                }
            }
            const rd::ModelNode* branch = nullptr;
            for (size_t c = round; c + 1 < branches.size(); c++) {
                if (branches[c]->children.size() + branches[c + 1]->children.size() > most) {
                    branch = branches[c];
                    break;
                }
            }
            if (!branch) {
                continue;
            }
            const auto& leaf = shape.nodes[static_cast<size_t>(branch->children.back())];
            std::vector<int64_t> victims(keys.begin() + static_cast<ptrdiff_t>(leaf.begin[0]),
                                         keys.begin() + static_cast<ptrdiff_t>(leaf.end[0]));
            for (auto ii = victims.rbegin(); ii != victims.rend(); ++ii) {
                trace.begin(++emptied, "remove_key(" + std::to_string(*ii) + ")");
                trace.expect(ctr->remove_key(*ii), "remove_key found the key");
                keys.erase(std::lower_bound(keys.begin(), keys.end(), *ii));
                check_tree(trace, ctr);
            }
        }
        trace.expect(emptied > 0, "no pair of branches that do not merge");
        expect_size_and_keys(trace, ctr, keys);
    });
}

// The same with the last leaf of the tree, when the root has just grown:
// its last child is a chain of single children down to one leaf, the other
// child is full. Emptied, the leaf has no next leaf, and the chain does not
// merge into the full branch. The leaf stayed, the root's entry for it with
// the maximum key 0. model.rides.map.memory found it at 5 levels
// (MEMORIA_MODEL_SEED=27795, MEMORIA_MODEL_SCALE=10).
TEST_CASE("model.regress.emptied_last_leaf") {
    run_seeds("model.regress.emptied_last_leaf", 1, [&](Trace& trace, Rng&) {
        Env env(StoreKind::memory, "model.regress.emptied_last_leaf");

        // Keys 1000 apart until the root grows over a branch of leaves; the
        // root then has the branch and a chain to one new leaf.
        int64_t next = 0;
        auto grow = [&](CtrPtr<MapT>& ctr) {
            next = 0;
            while (ctr->tree_height() < 2) append_spaced(ctr, next, 10);
            while (ctr->tree_height() < 3) append_spaced(ctr, next, 1);
        };
        // The root's children, and the leaf at the end of its last one.
        struct Edge { size_t root_children; uint64_t begin, end; };
        auto edge = [&](CtrPtr<MapT>& ctr) {
            auto shape = shape_of(trace, StoreKind::memory, ctr);
            const rd::ModelNode* node = &shape.nodes[static_cast<size_t>(shape.root)];
            Edge e{node->children.size(), 0, 0};
            while (node->level > 0) {
                node = &shape.nodes[static_cast<size_t>(node->children.back())];
            }
            e.begin = node->begin[0];
            e.end = node->end[0];
            return e;
        };

        // Appends leave room in the branch. Fill it: keys below its last
        // one go into its last leaf, which splits, until the branch splits
        // too. One key fewer leaves the branch full.
        auto probe = env.create<MapT>(ctr_id(22));
        grow(probe);
        const Edge grown = edge(probe);
        trace.expect_eq(grown.root_children, size_t{2}, "the grown root's children");
        const int64_t below = 1000 * static_cast<int64_t>(grown.begin) - 1000;
        size_t fill = 0;
        for (; fill < 100000 && edge(probe).root_children == 2; fill++) {
            probe->upsert_key(below - 1 - static_cast<int64_t>(fill), 0);
        }
        trace.expect(fill > 1 && fill < 100000, "the branch did not split");

        auto ctr = env.create<MapT>(ctr_id(23));
        grow(ctr);
        for (size_t c = 0; c + 1 < fill; c++) {
            ctr->upsert_key(below - 1 - static_cast<int64_t>(c), 0);
        }
        const Edge filled = edge(ctr);
        trace.expect_eq(filled.root_children, size_t{2}, "the filled root's children");

        // Empty the last leaf, from its last key.
        const size_t n = filled.end - filled.begin;
        const size_t size = static_cast<size_t>(ctr->size());
        int64_t key = next - 1000;
        for (size_t c = 0; c < n; c++, key -= 1000) {
            trace.begin(c + 1, "remove_key(" + std::to_string(key) + ")");
            trace.expect(ctr->remove_key(key), "remove_key found the key");
            check_tree(trace, ctr);
        }
        trace.expect_eq(static_cast<size_t>(ctr->size()), size - n, "size()");
        trace.expect(!ctr->find(next - 1000)->is_found(next - 1000), "a removed key is found");
        trace.expect(ctr->find(key)->is_found(key), "the key before the leaf is not found");
        append_spaced(ctr, next, 1);
        check_tree(trace, ctr);
        trace.expect(ctr->find(next - 1000)->is_found(next - 1000), "the appended key is not found");
    });
}

// The only child of the root took its place although it was a node of the
// size set for new nodes (1 KiB here): with the metadata in it there was no
// room for entries, and the next insert never ended (a stack overflow).
TEST_CASE("model.regress.small_root") {
    run_seeds("model.regress.small_root", 1, [&](Trace& trace, Rng&) {
        Env env(StoreKind::memory, "model.regress.small_root");
        auto ctr = env.create<MapT>(ctr_id(22), 1024);
        int64_t next = 1000;
        append(ctr, next, 574);
        ctr->remove(1, 458);
        ctr->remove(0, 116);
        // One key is left, the last one; the root shrank to its leaf.
        expect_keys(trace, ctr, 1000 + 2 * 573, 1);
        append(ctr, next, 909);
        expect_keys(trace, ctr, 1000 + 2 * 573, 910);
    });
}

// A container emptied by a removal got a new root of the size set for new
// nodes, which has no room for entries next to the metadata either.
TEST_CASE("model.regress.emptied_root") {
    run_seeds("model.regress.emptied_root", 1, [&](Trace& trace, Rng&) {
        Env env(StoreKind::memory, "model.regress.emptied_root");
        auto ctr = env.create<MapT>(ctr_id(23), 1024);
        int64_t next = 1000;
        append(ctr, next, 500);
        ctr->remove(0, 500);
        next = 1000;
        append(ctr, next, 900);
        expect_keys(trace, ctr, 1000, 900);
    });
}

// A node is at least as large as the container's smallest, from its schema
// (ctr_node_size_limits()): a smaller size set for new nodes gives nodes of
// the smallest size. A store returns a block of the size asked for or
// larger: an SWMR block is 4 KiB times a power of two. A size above the
// store's largest block is refused (ctr_check_node_sizes()); a container
// whose smallest nodes are larger is not created.
TEST_CASE("model.regress.node_size_limits") {
    run_seeds("model.regress.node_size_limits", 1, [&](Trace& trace, Rng&) {
        auto refused = [](auto&& fn) {
            try {
                fn();
            }
            catch (...) {
                return true;
            }
            return false;
        };

        Env env(StoreKind::memory, "model.regress.node_size_limits");
        auto ctr = env.create<MapT>(ctr_id(24), 64);
        int64_t next = 1000;
        append(ctr, next, 3000);
        expect_keys(trace, ctr, 1000, 3000);
        check_tree(trace, ctr);
        // The mutation fails the snapshot: the last thing done in it.
        trace.expect(refused([&]{ ctr->set_new_block_size((1 << 24) + 1); }),
                     "a node size above the memory store's largest block is set");

        Env swmr(StoreKind::swmr, "model.regress.node_size_limits.swmr");
        auto sctr = swmr.create<MapT>(ctr_id(25));
        sctr->set_new_block_size(1024);
        next = 1000;
        append(sctr, next, 3000);
        expect_keys(trace, sctr, 1000, 3000);
        check_tree(trace, sctr);
        trace.expect(refused([&]{ sctr->set_new_block_size(1 << 30); }),
                     "a node size above the SWMR store's largest block is set");
    });
}

// rank(level, size()) of an allocation map whose last leaf holds one block
// of 512 bits missed that block: the leaf's rank at its end read the
// block's zeroes from the index, which holds them for the blocks before
// the last one only.
TEST_CASE("model.regress.alcmap_rank_at_end") {
    run_seeds("model.regress.alcmap_rank_at_end", 1, [&](Trace& trace, Rng&) {
        Env env(StoreKind::memory, "model.regress.alcmap_rank_at_end");
        auto ctr = env.create<AllocationMap>(ctr_id(24), 1024);
        size_t size = 0;
        for (size_t n: {3072, 9216, 9728, 13824, 13824, 1536}) {
            ctr->expand(n);
            size += n;
        }
        for (size_t level = 0; level < 9; level++) {
            trace.expect_eq(static_cast<size_t>(ctr->rank(level, size)), size >> level,
                            "rank(" + std::to_string(level) + ", " + std::to_string(size) + ")");
        }
    });
}

}
