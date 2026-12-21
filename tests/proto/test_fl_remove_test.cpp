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

// The range removal of the prototype on TestFL, a test per path of
// bt_c_remove_batch.hpp: ctr_remove_entries() picks one of four by where the
// range starts and ends (from the start, to the end, both, neither);
// ctr_remove_nodes() removes in one leaf or across leaves, then
// ctr_remove_branch_nodes() climbs while the ends are in different nodes and
// merges on the way back; ctr_remove_leaf_range() splits a leaf at runs'
// boundaries when the removal needs room; ctr_remove_redundant_root()
// shrinks the tree. The entry points: ctr_remove_range() (iterators),
// ctr_remove() and ctr_remove_from() / ctr_remove_up_to() (by the
// container's entry positions, here the structure stream's), and
// ctr_remove_ss_positions() (the batch undo).

#include "test_fl_support.hpp"

using namespace memoria;
using namespace memoria::proto;
using namespace memoria::proto::test;

// ---------------------------------------------------------------------------
// In one leaf

TEST_CASE("remove: nothing", "[proto][remove]")
{
    Fl f;
    f.append(make_elems(30));
    REQUIRE(f.remove_range(10, 10) == 10);
    f.verify();
}

TEST_CASE("remove: one element from the middle of the only leaf", "[proto][remove]")
{
    Fl f;
    f.append(make_elems(30));
    REQUIRE(f.remove_range(10, 11) == 10);
    f.verify();
}

TEST_CASE("remove: the first and the last element of the only leaf", "[proto][remove]")
{
    Fl f;
    f.append(make_elems(30));
    REQUIRE(f.remove_range(0, 1) == 0);
    REQUIRE(f.remove_range(28, 29) == 28);
    f.verify();
}

TEST_CASE("remove: everything from the only leaf", "[proto][remove]")
{
    Fl f;
    f.append(make_elems(30));
    REQUIRE(f.remove_range(0, 30) == 0);
    f.verify();
    CHECK(f.size() == 0);
    // An empty container takes inserts again.
    REQUIRE(f.insert(0, make_elems(10)) == 10);
    f.verify();
}

TEST_CASE("remove: a whole run of one stream", "[proto][remove]")
{
    Fl f;
    f.append(make_elems(60, "kkkkkkkkkknnnnnnnnnnssssssssss"));
    REQUIRE(f.remove_range(10, 20) == 10);
    f.verify();
}

TEST_CASE("remove: inside a run of one stream", "[proto][remove]")
{
    Fl f;
    f.append(make_elems(60, "kkkkkkkkkknnnnnnnnnnssssssssss"));
    REQUIRE(f.remove_range(12, 17) == 12);
    f.verify();
}

TEST_CASE("remove: across runs, joining two runs of one stream", "[proto][remove]")
{
    // k..k n..n s..s k..k: removing the n and s runs leaves two k runs next
    // to each other.
    Fl f;
    f.append(make_elems(60, "kkkkkkkkkknnnnnnnnnnssssssssss"));
    REQUIRE(f.remove_range(10, 30) == 10);
    f.verify();
}

TEST_CASE("remove: from the middle of a leaf of a big tree", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    const size_t l = starts.size() / 2;
    REQUIRE(f.remove_range(starts[l] + 2, starts[l] + 5) == starts[l] + 2);
    f.verify();
}

TEST_CASE("remove: a whole leaf in the middle of a tree", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    const size_t l = starts.size() / 2;
    REQUIRE(f.remove_range(starts[l], starts[l + 1]) == starts[l]);
    f.verify();
}

// ---------------------------------------------------------------------------
// Across leaves

TEST_CASE("remove: the end of one leaf and the start of the next: they merge", "[proto][remove]")
{
    Fl f;
    f.grow(2, "kns", 3000);
    auto starts = f.leaf_starts();
    const size_t from = starts[1] - 10;
    const size_t to = starts[1] + (starts[2] - starts[1]) * 3 / 4;
    REQUIRE(f.remove_range(from, to) == from);
    f.verify();
}

TEST_CASE("remove: the end of one leaf and the start of the next: too full to merge", "[proto][remove]")
{
    Fl f;
    f.grow(2, "kns", 3000);
    auto starts = f.leaf_starts();
    REQUIRE(f.remove_range(starts[1] - 1, starts[1] + 1) == starts[1] - 1);
    f.verify();
}

TEST_CASE("remove: across three leaves of one parent", "[proto][remove]")
{
    Fl f;
    f.grow(2, "kns", 3000);
    auto starts = f.leaf_starts();
    REQUIRE(starts.size() > 5);
    REQUIRE(f.remove_range(starts[1] + 3, starts[3] + 3) == starts[1] + 3);
    f.verify();
}

TEST_CASE("remove: across parents: branch nodes removed and merged", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    const size_t n = f.size();
    REQUIRE(f.remove_range(n / 4 + 1, n * 3 / 4 + 1) == n / 4 + 1);
    f.verify();
}

TEST_CASE("remove: across the whole middle of a tree of four levels", "[proto][remove]")
{
    Fl f(512);
    f.grow(4);
    const size_t n = f.size();
    REQUIRE(f.remove_range(7, n - 7) == 7);
    f.verify();
}

TEST_CASE("remove: from leaf boundary to leaf boundary", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    const size_t a = starts[starts.size() / 4];
    const size_t b = starts[starts.size() / 2];
    REQUIRE(f.remove_range(a, b) == a);
    f.verify();
}

// ---------------------------------------------------------------------------
// From the start, to the end, all

TEST_CASE("remove: a prefix inside the first leaf", "[proto][remove]")
{
    Fl f;
    f.grow(2, "kns", 2000);
    REQUIRE(f.remove_range(0, 5) == 0);
    f.verify();
}

TEST_CASE("remove: a prefix across leaves (ctr_remove_nodes_from_start)", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    REQUIRE(f.remove_range(0, starts[starts.size() / 2] + 3) == 0);
    f.verify();
}

TEST_CASE("remove: a prefix up to a leaf boundary", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    REQUIRE(f.remove_range(0, starts[3]) == 0);
    f.verify();
}

TEST_CASE("remove: a suffix inside the last leaf", "[proto][remove]")
{
    Fl f;
    f.grow(2, "kns", 2000);
    const size_t n = f.size();
    REQUIRE(f.remove_range(n - 3, n) == n - 3);
    f.verify();
}

TEST_CASE("remove: a suffix across leaves (ctr_remove_nodes_at_end)", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    const size_t from = starts[starts.size() / 3] + 2;
    REQUIRE(f.remove_range(from, f.size()) == from);
    f.verify();
}

TEST_CASE("remove: a suffix from a leaf boundary", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    const size_t from = starts[starts.size() / 3];
    REQUIRE(f.remove_range(from, f.size()) == from);
    f.verify();
}

TEST_CASE("remove: everything from a tree of three levels (ctr_remove_all_nodes)", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    REQUIRE(f.remove_range(0, f.size()) == 0);
    f.verify();
    CHECK(f.height() == 1);
    REQUIRE(f.insert(0, make_elems(3000)) == 3000);
    f.verify();
}

TEST_CASE("remove: all but the first and the last element: the root shrinks", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    REQUIRE(f.remove_range(1, f.size() - 1) == 1);
    f.verify();
    CHECK(f.height() == 1);
}

// ---------------------------------------------------------------------------
// The entry points by position

TEST_CASE("remove: ctr_remove(from, to)", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    const size_t n = f.size();
    f.remove_entries(n / 3, n / 2);
    f.verify();
    f.remove_entries(0, 10);
    f.remove_entries(f.size() - 10, f.size());
    f.verify();
}

TEST_CASE("remove: ctr_remove_from(pos)", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    f.remove_from(f.size() / 2 + 3);
    f.verify();
    f.remove_from(f.size() - 1);
    f.verify();
}

TEST_CASE("remove: ctr_remove_from(0) empties the container", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    f.remove_from(0);
    f.verify();
    CHECK(f.size() == 0);
}

TEST_CASE("remove: ctr_remove_up_to(pos)", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    f.remove_up_to(f.size() / 2 + 3);
    f.verify();
    f.remove_up_to(1);
    f.verify();
}

TEST_CASE("remove: ctr_remove_up_to(size) empties the container", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    f.remove_up_to(f.size());
    f.verify();
    CHECK(f.size() == 0);
}

TEST_CASE("remove: ctr_remove_ss_positions over any streams", "[proto][remove]")
{
    Fl f;
    f.grow(3, "kknsss");
    f.remove(100, 2000);
    f.remove(f.size() - 500, f.size() - 10);
    f.verify();
}

TEST_CASE("remove: ctr_remove(from, to) with from after to is an error, nothing removed", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    auto r = f.ctr().ctr_remove(200, 100);
    CHECK(!r);
    f.verify();
}

// ---------------------------------------------------------------------------
// Removals until empty, and inserts after

TEST_CASE("remove: one element at a time from the front until empty", "[proto][remove]")
{
    Fl f;
    f.grow(2, "kns", 1500);
    while (f.size()) {
        f.remove_range(0, std::min<size_t>(f.size(), 37));
    }
    f.verify();
    CHECK(f.height() == 1);
}

TEST_CASE("remove: chunks from the back until empty", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    while (f.size()) {
        const size_t n = f.size();
        f.remove_range(n - std::min<size_t>(n, 997), n);
    }
    f.verify();
}

TEST_CASE("remove: chunks from the middle, then inserts into the holes", "[proto][remove]")
{
    Fl f;
    f.grow(3);
    for (int r = 0; r < 20; r++) {
        const size_t n = f.size();
        const size_t at = (n * (r + 1)) / 23;
        f.remove_range(at, std::min(n, at + 311));
        f.insert(at, make_elems(97, "skn", 1u << 28 | r * 1000));
    }
    f.verify();
}

TEST_CASE("remove: from a committed snapshot's container: the old one is unchanged", "[proto][remove][cow]")
{
    Fl f;
    f.grow(3);
    const size_t old_size = f.size();
    auto old_snp = f.snapshot();
    f.commit_and_branch();

    f.remove_range(f.size() / 5, f.size() * 4 / 5);
    f.verify();

    auto old_ref = old_snp->find(f.ctr().name());
    auto* old_ctr = dynamic_cast<Ctr*>(old_ref.get());
    REQUIRE(old_ctr != nullptr);
    CHECK(static_cast<size_t>(value_or_throw(old_ctr->ctr_sizes())[3]) == old_size);
}

// ---------------------------------------------------------------------------
// Removals from a full leaf. A leaf of "kns" repeated is runs of that
// pattern; single empty strings after its first key fill it to the last
// byte (the number of them is measured: one more splits the leaf). Removing
// an element inside a pattern's run cuts the run in up to three: the
// structure stream grows. Here the element's own data, freed, pays for it
// (the SSRLE insert and remove rewrite only the runs from the place; before
// they re-encoded the whole stream, which could come out larger, and these
// removals split the leaf). A removal that needs room, and the leaf split at
// the runs it touches (ctr_remove_leaf_range()), is in a leaf of symbols only:
// model.sequence.pattern_removals.

namespace {

// The leaf-filling strings leaf `leaf` takes before it splits.
size_t leaf_fill_capacity(size_t leaf)
{
    Fl f;
    f.append(make_elems(4000, "kns"));
    auto st = f.leaf_starts();
    size_t n = 0;
    while (f.leaf_starts().size() == st.size()) {
        f.insert(st[leaf] + 1, make_elems(1, "s"));
        n++;
    }
    return n - 1;
}

// A container whose leaf `leaf` is full to the last byte.
void fill_leaf(Fl& f, size_t leaf, size_t cap)
{
    f.append(make_elems(4000, "kns"));
    auto st = f.leaf_starts();
    for (size_t i = 0; i < cap; i++) {
        f.insert(st[leaf] + 1, make_elems(1, "s"));
    }
    REQUIRE(f.leaf_starts().size() == st.size());
}

// The leaves filled: their free bytes before the fill differ.
constexpr size_t FilledLeaves[] = {1, 2, 3, 4, 5, 6};

}

TEST_CASE("remove: one element at each position of a leaf filled to the last byte", "[proto][remove][runs]")
{
    for (size_t leaf: FilledLeaves) {
        const size_t cap = leaf_fill_capacity(leaf);
        for (size_t off = 0;; off++) {
            Fl f;
            fill_leaf(f, leaf, cap);
            auto st = f.leaf_starts();
            const size_t a = st[leaf] + off;
            if (a >= st[leaf + 1]) {
                break;
            }
            INFO("leaf " << leaf << ", offset " << off);
            REQUIRE(f.remove_range(a, a + 1) == a);
            f.verify();
        }
    }
}

TEST_CASE("remove: two and five elements at each position of a leaf filled to the last byte", "[proto][remove][runs]")
{
    const size_t cap = leaf_fill_capacity(3);
    for (size_t w: {2ul, 5ul}) {
        for (size_t off = 0;; off += 2) {
            Fl f;
            fill_leaf(f, 3, cap);
            auto st = f.leaf_starts();
            const size_t a = st[3] + off;
            if (a + w > st[4]) {
                break;
            }
            INFO("offset " << off << ", width " << w);
            REQUIRE(f.remove_range(a, a + w) == a);
            f.verify();
        }
    }
}

TEST_CASE("remove: from a full leaf into the next one", "[proto][remove][runs]")
{
    const size_t cap = leaf_fill_capacity(3);
    for (size_t back: {1ul, 2ul, 14ul}) {
        Fl f;
        fill_leaf(f, 3, cap);
        auto st = f.leaf_starts();
        const size_t a = st[4] - back;
        REQUIRE(f.remove_range(a, st[4] + 4) == a);
        f.verify();
    }
}

TEST_CASE("remove: the end of a full leaf (ctr_remove_nodes_at_end)", "[proto][remove][runs]")
{
    const size_t cap = leaf_fill_capacity(3);
    Fl f;
    fill_leaf(f, 3, cap);
    auto st = f.leaf_starts();
    // Leaf 3 last: what follows goes first.
    f.remove_range(st[4], f.size());
    f.remove_range(st[4] - 13, st[4]);
    f.verify();
}
