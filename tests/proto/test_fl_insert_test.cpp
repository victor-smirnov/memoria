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

// The batch insert of the prototype on TestFL, a test per path of
// bt_c_insert.hpp (ctr_insert_batch, ctr_insert_streaming),
// bt_c_insert_batch_common.hpp (ctr_insert_provided_data: the data fits the
// leaf; the leaf is full at the insertion point, which is its end; it is
// not, and the leaf is split before or after the point; the rest goes into a
// list of new leaves, ctr_insert_data_rest, then into the parent:
// ctr_insert_subtree_one_pass and its two strategies, moving up when a pass
// inserted a third or less, splitting the path otherwise) and
// bt_c_insert_batch_variable.hpp (ctr_insert_batch_to_node,
// ctr_insert_subtree: subtrees built of the leaves for the levels below).
// Every test checks the returned iterator's position, every leaf against
// the model, and the container's check().

#include "test_fl_support.hpp"

using namespace memoria;
using namespace memoria::proto;
using namespace memoria::proto::test;

// ---------------------------------------------------------------------------
// Into one leaf

TEST_CASE("insert: a few elements into an empty container", "[proto][insert]")
{
    Fl f;
    REQUIRE(f.insert(0, make_elems(10)) == 10);
    f.verify();
    CHECK(f.height() == 1);
}

TEST_CASE("insert: an empty batch into an empty container changes nothing", "[proto][insert]")
{
    Fl f;
    REQUIRE(f.insert(0, {}) == 0);
    f.verify();
    CHECK(f.size() == 0);
}

TEST_CASE("insert: an empty batch inside a leaf ends where it started", "[proto][insert]")
{
    Fl f;
    f.append(make_elems(30));
    REQUIRE(f.insert(12, {}) == 12);
    f.verify();
}

TEST_CASE("insert: appended to a leaf with room", "[proto][insert]")
{
    Fl f;
    f.append(make_elems(20));
    REQUIRE(f.insert(20, make_elems(5, "kns", 100)) == 25);
    f.verify();
    CHECK(f.leaves().size() == 1);
}

TEST_CASE("insert: prepended to a leaf with room", "[proto][insert]")
{
    Fl f;
    f.append(make_elems(20));
    REQUIRE(f.insert(0, make_elems(5, "kns", 100)) == 5);
    f.verify();
    CHECK(f.leaves().size() == 1);
}

TEST_CASE("insert: into the middle of a leaf with room", "[proto][insert]")
{
    Fl f;
    f.append(make_elems(20));
    REQUIRE(f.insert(7, make_elems(6, "snk", 100)) == 13);
    f.verify();
}

TEST_CASE("insert: one element of each stream alone", "[proto][insert]")
{
    for (std::string_view p: {"k", "n", "s"}) {
        Fl f;
        f.append(make_elems(9));
        REQUIRE(f.insert(4, make_elems(1, p, 50)) == 5);
        f.verify();
    }
}

TEST_CASE("insert: a run of one stream into a run of the same stream", "[proto][insert]")
{
    // The structure stream's run grows in place: no new run.
    Fl f;
    f.append(make_elems(40, "kkkkkkkkkknnnnnnnnnnssssssssss"));
    REQUIRE(f.insert(13, make_elems(4, "n", 200)) == 17);
    f.verify();
}

TEST_CASE("insert: a run of one stream inside a run of another splits it", "[proto][insert]")
{
    Fl f;
    f.append(make_elems(40, "kkkkkkkkkknnnnnnnnnnssssssssss"));
    REQUIRE(f.insert(15, make_elems(3, "s", 200)) == 18);
    f.verify();
}

// ---------------------------------------------------------------------------
// The leaf is full

TEST_CASE("insert: appends grow the tree to two levels", "[proto][insert]")
{
    Fl f;
    f.grow(2);
    f.verify();
    CHECK(f.height() == 2);
    CHECK(f.leaves().size() >= 2);
}

TEST_CASE("insert: at the end of a full leaf that is the last one: new leaves after it", "[proto][insert]")
{
    // ctr_is_at_the_end(): nothing follows the insertion point, the rest
    // goes into new leaves (ctr_insert_data_rest) without a split.
    Fl f;
    f.grow(2);
    auto before = f.leaves().size();
    const size_t n = f.size();
    REQUIRE(f.insert(n, make_elems(2000, "kns", n)) == n + 2000);
    f.verify();
    CHECK(f.leaves().size() > before);
}

TEST_CASE("insert: at the end of a full leaf that is not the last one", "[proto][insert]")
{
    Fl f;
    f.grow(2, "kns", 3000);
    auto starts = f.leaf_starts();
    REQUIRE(starts.size() >= 4);
    // The end of the first leaf: an iterator there is at the end of the
    // first leaf or at the start of the second; either way the elements go
    // between them.
    const size_t at = starts[1];
    REQUIRE(f.insert(at, make_elems(700, "nk", 9000)) == at + 700);
    f.verify();
}

TEST_CASE("insert: into the middle of a full leaf: split, the rest after the split point", "[proto][insert]")
{
    Fl f;
    f.grow(2, "kns", 3000);
    auto starts = f.leaf_starts();
    // Near the start of the second leaf: the split point (a run boundary
    // at or after the insertion point) leaves most of the leaf after it.
    const size_t at = starts[1] + 3;
    REQUIRE(f.insert(at, make_elems(300, "kns", 9000)) == at + 300);
    f.verify();
}

TEST_CASE("insert: near the end of a full leaf: split, the insertion goes on in the left half", "[proto][insert]")
{
    Fl f;
    f.grow(2, "kns", 3000);
    auto starts = f.leaf_starts();
    const size_t at = starts[2] - 2;
    REQUIRE(f.insert(at, make_elems(300, "kns", 9000)) == at + 300);
    f.verify();
}

TEST_CASE("insert: a full leaf split at every position of a leaf in turn", "[proto][insert]")
{
    Fl f;
    f.grow(2, "kns", 2000);
    auto starts = f.leaf_starts();
    const size_t first = starts[2];
    const size_t last = starts[3];
    for (size_t at = first; at <= last; at += 7) {
        INFO("at " << at);
        REQUIRE(f.insert(at, make_elems(40, "kns", 90000 + at)) == at + 40);
    }
    f.verify();
}

TEST_CASE("insert: at the first position of a non-first leaf", "[proto][insert]")
{
    Fl f;
    f.grow(2, "kns", 3000);
    auto starts = f.leaf_starts();
    for (size_t l = 1; l + 1 < starts.size() && l < 4; l++) {
        const size_t at = f.leaf_starts()[l];
        REQUIRE(f.insert(at, make_elems(5, "kns", 70000 + l * 10)) == at + 5);
    }
    f.verify();
}

TEST_CASE("insert: at position 0 of a tree of three levels", "[proto][insert]")
{
    Fl f;
    f.grow(3);
    REQUIRE(f.insert(0, make_elems(1000, "kns", 1u << 20)) == 1000);
    f.verify();
}

TEST_CASE("insert: at the end of a tree of three levels", "[proto][insert]")
{
    Fl f;
    f.grow(3);
    const size_t n = f.size();
    REQUIRE(f.insert(n, make_elems(5000, "kns", 1u << 20)) == n + 5000);
    f.verify();
}

// ---------------------------------------------------------------------------
// New leaves into the parent: ctr_insert_subtree_one_pass

TEST_CASE("insert: a few new leaves that the parent takes", "[proto][insert]")
{
    Fl f;
    f.grow(2, "kns", 1500);
    auto starts = f.leaf_starts();
    const size_t at = starts[1] + 1;
    REQUIRE(f.insert(at, make_elems(600, "kns", 50000)) == at + 600);
    f.verify();
}

TEST_CASE("insert: new leaves that overflow the parent in the middle: the path is split", "[proto][insert]")
{
    Fl f;
    f.grow(2, "kns", 1500);
    auto starts = f.leaf_starts();
    const size_t at = starts[1] + 1;
    REQUIRE(f.insert(at, make_elems(30000, "kns", 50000)) == at + 30000);
    f.verify();
    CHECK(f.height() >= 3);
}

TEST_CASE("insert: new leaves at the end of a full root: a new root", "[proto][insert]")
{
    Fl f;
    f.grow(2);
    const size_t n = f.size();
    REQUIRE(f.insert(n, make_elems(40000, "kns", 1u << 20)) == n + 40000);
    f.verify();
    CHECK(f.height() >= 3);
}

TEST_CASE("insert: a batch that grows the tree by two levels at once", "[proto][insert]")
{
    Fl f;
    f.append(make_elems(50));
    REQUIRE(f.height() == 1);
    REQUIRE(f.insert(25, make_elems(150000, "kns", 1000)) == 150025);
    f.verify();
    CHECK(f.height() >= 3);
}

TEST_CASE("insert: a big batch into the middle of a tree of three levels", "[proto][insert]")
{
    Fl f;
    f.grow(3);
    const size_t at = f.size() / 2 + 1;
    REQUIRE(f.insert(at, make_elems(60000, "kns", 1u << 22)) == at + 60000);
    f.verify();
}

TEST_CASE("insert: batches of every size from one leaf to many, at one point", "[proto][insert]")
{
    Fl f;
    f.grow(2, "kns", 2000);
    size_t at = f.size() / 3;
    size_t base = 1u << 24;
    // Each batch goes into the middle of the one before: its keys between
    // two of those (Fl gives the keys the room between their neighbours).
    for (size_t n: {50ul, 400ul, 3600ul, 10800ul}) {
        INFO("n " << n);
        REQUIRE(f.insert(at, make_elems(n, "kns", base)) == at + n);
        base += n;
        at += n / 2;
    }
    f.verify();
}

// ---------------------------------------------------------------------------
// The producer

TEST_CASE("insert: one element per producer call", "[proto][insert][producer]")
{
    Fl f;
    f.append(make_elems(100));
    REQUIRE(f.insert(50, make_elems(500, "kns", 1000), BatchPlan{.per_call = 1}) == 550);
    f.verify();
}

TEST_CASE("insert: a producer whose last call adds nothing, into a leaf", "[proto][insert][producer]")
{
    Fl f;
    f.append(make_elems(30));
    REQUIRE(f.insert(10, make_elems(5, "kns", 100), BatchPlan{.per_call = 5, .empty_last_call = true}) == 15);
    f.verify();
}

TEST_CASE("insert: a producer whose last call adds nothing, after the leaf filled", "[proto][insert][producer]")
{
    // ctr_insert_provided_data() at the end of a full leaf with no new
    // leaves to insert: the end is where the leaf's part ends.
    Fl f;
    f.grow(2, "kns", 1500);
    auto starts = f.leaf_starts();
    const size_t at = starts[1] + 2;
    for (size_t n: {10ul, 100ul, 300ul}) {
        INFO("n " << n);
        REQUIRE(f.insert(at, make_elems(n, "kns", 1000 * n), BatchPlan{.per_call = n, .empty_last_call = true}) == at + n);
    }
    f.verify();
}

TEST_CASE("insert: a producer whose last call adds nothing, after new leaves", "[proto][insert][producer]")
{
    Fl f;
    f.grow(2, "kns", 1500);
    const size_t at = f.leaf_starts()[1] + 2;
    REQUIRE(f.insert(at, make_elems(4000, "kns", 100000), BatchPlan{.per_call = 4000, .empty_last_call = true}) == at + 4000);
    f.verify();
}

TEST_CASE("insert: producer calls that each fill about a leaf", "[proto][insert][producer]")
{
    Fl f;
    f.grow(2, "kns", 1500);
    const size_t leaf = f.leaf_starts()[1];
    const size_t at = f.size() / 2;
    REQUIRE(f.insert(at, make_elems(leaf * 5, "kns", 100000), BatchPlan{.per_call = leaf}) == at + leaf * 5);
    f.verify();
}

// ---------------------------------------------------------------------------
// The content of the leaves

TEST_CASE("insert: strings only: leaves of variable-length data", "[proto][insert]")
{
    Fl f;
    f.append(make_elems(3000, "s", 0, 40));
    const size_t at = 1500;
    REQUIRE(f.insert(at, make_elems(2000, "s", 5000, 7)) == at + 2000);
    f.verify();
}

TEST_CASE("insert: long strings, a few to a leaf", "[proto][insert]")
{
    Fl f;
    f.append(make_elems(60, "s", 0, 300));
    REQUIRE(f.insert(31, make_elems(20, "s", 100, 250)) == 51);
    f.verify();
    CHECK(f.leaves().size() > 10);
}

TEST_CASE("insert: numbers only: the SUM column of the branches", "[proto][insert]")
{
    Fl f;
    f.append(make_elems(20000, "n"));
    REQUIRE(f.insert(7777, make_elems(5000, "n", 1u << 30)) == 12777);
    f.verify();
}

TEST_CASE("insert: keys only", "[proto][insert]")
{
    Fl f;
    f.append(make_elems(20000, "k"));
    REQUIRE(f.insert(10000, make_elems(5000, "k", 1u << 30)) == 15000);
    f.verify();
}

TEST_CASE("insert: alternating streams: one run per element", "[proto][insert]")
{
    // The structure stream's runs are as short as they get: its leaf part
    // holds fewest symbols.
    Fl f;
    f.append(make_elems(6000, "ns"));
    REQUIRE(f.insert(3001, make_elems(3000, "kn", 1u << 20)) == 6001);
    f.verify();
}

TEST_CASE("insert: long runs of one stream", "[proto][insert]")
{
    std::string pattern = std::string(200, 'k') + std::string(200, 'n') + std::string(200, 's');
    Fl f;
    f.append(make_elems(6000, pattern));
    // Into a run, at a run's start and at its end.
    REQUIRE(f.insert(3100, make_elems(500, "n", 1u << 20)) == 3600);
    REQUIRE(f.insert(1200, make_elems(300, "s", 1u << 21)) == 1500);
    REQUIRE(f.insert(399, make_elems(300, "k", 1u << 22)) == 699);
    f.verify();
}

TEST_CASE("insert: a string that does not fit an empty leaf is refused", "[proto][insert]")
{
    // ctr_create_leaf_data_list(): an entry that does not fit an empty leaf
    // is an error, not a loop of empty leaves. Not in the first leaf: that
    // one was the root, a block of the store's size; the leaves split off
    // later have the container's size, 1024 bytes.
    Fl f;
    f.grow(2);
    Model big{str(std::string(4000, 'x'))};
    CHECK_THROWS(f.insert(f.size() - 3, big));
    f.verify();
}

// ---------------------------------------------------------------------------
// Snapshots

TEST_CASE("insert: into a container of a committed snapshot: the old one is unchanged", "[proto][insert][cow]")
{
    Fl f;
    f.grow(3);
    Model before = f.model();
    auto old_snp = f.snapshot();
    f.commit_and_branch();

    const size_t at = f.size() / 2;
    REQUIRE(f.insert(at, make_elems(5000, "kns", 1u << 26)) == at + 5000);
    f.verify();

    auto old_ref = old_snp->find(f.ctr().name());
    auto* old_ctr = dynamic_cast<Ctr*>(old_ref.get());
    REQUIRE(old_ctr != nullptr);
    CHECK(static_cast<size_t>(value_or_throw(old_ctr->ctr_sizes())[3]) == before.size());
}
