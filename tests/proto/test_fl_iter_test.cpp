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

// The places of the prototype the other groups did not reach (by gcov):
// iterators at the end of a leaf that is not the last one (an operation
// moves them to the next leaf), prefixes carried while invalid, the leaf
// scan's skips from the end of a leaf and from an iterator without
// prefixes, an empty undo, inserts that split a full leaf at the start of
// the structure stream's run the insertion point is in.

#include "test_fl_support.hpp"

using namespace memoria;
using namespace memoria::proto;
using namespace memoria::proto::test;

namespace {

// An iterator at the end of leaf `l` (not at the start of the next one).
ChunkPtr at_leaf_end(Fl& f, size_t l)
{
    auto starts = f.leaf_starts();
    auto ii = f.seek(starts[l + 1] - 1);
    REQUIRE(ii->path().leaf()->id() == f.seek(starts[l])->path().leaf()->id());
    auto end = f.ctr().make_block_iterator_state(std::type_identity<Chunk>{});
    end->prepare_ride(*ii);
    end->iter_set_leaf_prefix(ii->iter_leaf_prefix());
    end->finish_ride(static_cast<size_t>(ii->leaf_size()), static_cast<size_t>(ii->leaf_size()), false);
    REQUIRE(end->is_after_end());
    REQUIRE(static_cast<size_t>(end->entry_offset()) == starts[l + 1]);
    return end;
}

}

// ---------------------------------------------------------------------------
// Iterators at the end of a leaf

TEST_CASE("iter: removal up to an iterator at the end of a leaf that has a next one", "[proto][iter][remove]")
{
    // ctr_remove_entries(): the stop at the end of its leaf goes to the
    // start of the next one.
    Fl f;
    f.grow(3);
    const size_t from = f.leaf_starts()[3] + 4;
    auto to = at_leaf_end(f, 5);
    const size_t to_pos = f.leaf_starts()[6];
    size_t end_pos = 0;
    f.ctr().ctr_mutate([&]() -> Expected<void> {
        LOGOS_TRY(auto ii, f.ctr().ctr_seek_ss(from));
        LOGOS_TRY(auto jj, f.ctr().ctr_remove_range(std::move(ii), std::move(to)));
        end_pos = static_cast<size_t>(jj->iter_global_position(3));
        return {};
    });
    f.model_erase(from, to_pos);
    CHECK(end_pos == from);
    f.verify();
}

TEST_CASE("iter: removal from an iterator at the end of a leaf", "[proto][iter][remove]")
{
    Fl f;
    f.grow(3);
    auto from = at_leaf_end(f, 2);
    const size_t from_pos = f.leaf_starts()[3];
    const size_t to_pos = from_pos + 100;
    f.ctr().ctr_mutate([&]() -> Expected<void> {
        LOGOS_TRY(auto jj, f.ctr().ctr_seek_ss(to_pos));
        LOGOS_TRY(auto r, f.ctr().ctr_remove_range(std::move(from), std::move(jj)));
        (void)r;
        return {};
    });
    f.model_erase(from_pos, to_pos);
    f.verify();
}

TEST_CASE("iter: an insert at an iterator at the end of a leaf", "[proto][iter][insert]")
{
    Fl f;
    f.grow(3);
    auto at = at_leaf_end(f, 4);
    const size_t pos = f.leaf_starts()[5];
    Model elems = make_elems(300, "kns");
    f.assign_keys(pos, elems);
    size_t calls = 0, done = 0, end_pos = 0;
    f.ctr().ctr_mutate([&]() -> Expected<void> {
        LOGOS_TRY(auto ii, f.ctr().ctr_insert_batch(std::move(at), Fl::producer(elems, BatchPlan{}, calls, done)));
        end_pos = static_cast<size_t>(ii->iter_global_position(3));
        return {};
    });
    f.model().insert(f.model().begin() + static_cast<ptrdiff_t>(pos), elems.begin(), elems.end());
    CHECK(end_pos == pos + 300);
    f.verify();
}

TEST_CASE("iter: a skip forward from the end of a leaf", "[proto][iter][rides]")
{
    Fl f;
    f.grow(3);
    auto at = at_leaf_end(f, 3);
    const size_t pos = f.leaf_starts()[4];
    // Nothing: the chunk's offset is past the end of its leaf
    // (ctr_ride_fw_from()).
    auto jj = value_or_throw(f.ctr().ctr_skip_fw<3>(at.get(), 5));
    CHECK(!jj);
    // Backward: the first step is to the leaf's last element.
    auto kk = value_or_throw(f.ctr().ctr_skip_bw<3>(at.get(), 1));
    REQUIRE(kk);
    CHECK(static_cast<size_t>(kk->entry_offset()) == pos - 1);
    auto same = value_or_throw(f.ctr().ctr_skip_bw<3>(at.get(), 0));
    REQUIRE(same);
    CHECK(static_cast<size_t>(same->entry_offset()) == pos);
    auto far = value_or_throw(f.ctr().ctr_skip_bw<3>(at.get(), 500));
    REQUIRE(far);
    CHECK(static_cast<size_t>(far->entry_offset()) == pos - 500);
}

// ---------------------------------------------------------------------------
// Prefixes carried while invalid

TEST_CASE("iter: next_leaf and prev_leaf from an iterator without prefixes", "[proto][iter]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    auto ii = f.seek(starts[4] + 2);
    ii->iter_invalidate_prefix();
    auto next = value_or_throw(f.ctr().ctr_next_leaf(ii.get()));
    REQUIRE(next);
    CHECK(!next->iter_prefix_valid());
    CHECK(static_cast<size_t>(next->chunk_offset()) == starts[5]);

    auto jj = f.seek(starts[4] + 2);
    jj->iter_invalidate_prefix();
    auto prev = value_or_throw(f.ctr().ctr_prev_leaf(jj.get()));
    REQUIRE(prev);
    CHECK(!prev->iter_prefix_valid());
    CHECK(static_cast<size_t>(prev->chunk_offset()) == starts[3]);
}

TEST_CASE("iter: positions in every stream after moves between leaves", "[proto][iter]")
{
    Fl f;
    f.grow(3, "knnsss");
    auto starts = f.leaf_starts();
    auto ii = f.seek(0);
    for (size_t l = 0; ii; l++) {
        f.check_positions(*ii, starts[l]);
        ii = value_or_throw(f.ctr().ctr_next_leaf(ii.get()));
    }
}

// ---------------------------------------------------------------------------
// The leaf scan

TEST_CASE("scan: from an iterator without prefixes", "[proto][scan]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    auto ii = f.seek(starts[2]);
    ii->iter_invalidate_prefix();
    std::vector<size_t> seen;
    value_or_throw(f.ctr().ctr_scan_leaves<3>(ii.get(), [&](Chunk& st) {
        seen.push_back(static_cast<size_t>(st.entry_offset()));
        return seen.size() < 4 ? bt::LeafScanStep::go_on() : bt::LeafScanStep::stop();
    }));
    REQUIRE(seen.size() == 4);
    for (size_t c = 0; c < 4; c++) {
        CHECK(seen[c] == starts[2 + c]);
    }
}

TEST_CASE("scan: from before the start does nothing", "[proto][scan]")
{
    Fl f;
    f.grow(2);
    auto ii = f.seek(3);
    auto jj = value_or_throw(f.ctr().ctr_skip_bw<3>(ii.get(), 10));
    REQUIRE(jj->is_before_start());
    size_t calls = 0;
    bool stopped = value_or_throw(f.ctr().ctr_scan_leaves<3>(jj.get(), [&](Chunk&) {
        calls++;
        return bt::LeafScanStep::go_on();
    }));
    CHECK(!stopped);
    CHECK(calls == 0);
}

TEST_CASE("scan: skips from the end of a leaf: to the next leaf, and on from it", "[proto][scan]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    auto at = at_leaf_end(f, 2);
    std::vector<size_t> targets{starts[3], starts[3] + 5};
    std::vector<size_t> seen;
    size_t t = 0;
    // From the end of leaf 2 a skip to the next leaf's start, then (at the
    // end of the scan's leaf again) a skip past it.
    value_or_throw(f.ctr().ctr_scan_leaves<3>(at.get(), [&](Chunk& st) {
        seen.push_back(static_cast<size_t>(st.entry_offset()));
        if (t < targets.size()) {
            return bt::LeafScanStep::skip_to(targets[t++]);
        }
        return bt::LeafScanStep::stop();
    }));
    REQUIRE(seen.size() == 3);
    CHECK(seen[0] == starts[3]);
    CHECK(seen[1] == starts[3]);
    CHECK(seen[2] == starts[3] + 5);

    seen.clear();
    auto at2 = at_leaf_end(f, 2);
    value_or_throw(f.ctr().ctr_scan_leaves<3>(at2.get(), [&](Chunk& st) {
        seen.push_back(static_cast<size_t>(st.entry_offset()));
        return seen.size() == 1 ? bt::LeafScanStep::skip_to(starts[6] + 7) : bt::LeafScanStep::stop();
    }));
    REQUIRE(seen.size() == 2);
    CHECK(seen[1] == starts[6] + 7);
}

TEST_CASE("scan: a skip from the end of the last leaf ends the scan", "[proto][scan]")
{
    Fl f;
    f.grow(2);
    auto ii = f.seek(f.size());
    size_t calls = 0;
    bool stopped = value_or_throw(f.ctr().ctr_scan_leaves<3>(ii.get(), [&](Chunk&) {
        calls++;
        return bt::LeafScanStep::skip_to(f.size());
    }));
    CHECK(!stopped);
    CHECK(calls == 1);
}

TEST_CASE("scan: a skip past the end from inside a leaf ends the scan", "[proto][scan]")
{
    Fl f;
    f.grow(3);
    auto ii = f.seek(10);
    size_t calls = 0;
    bool stopped = value_or_throw(f.ctr().ctr_scan_leaves<3>(ii.get(), [&](Chunk&) {
        calls++;
        return bt::LeafScanStep::skip_to(f.size() + 100);
    }));
    CHECK(!stopped);
    CHECK(calls == 1);
}

TEST_CASE("scan: the function changes nothing it is not given: the tree checks clean", "[proto][scan]")
{
    Fl f;
    f.grow(3, "knnsss");
    size_t elements = 0;
    auto ii = f.seek(0);
    value_or_throw(f.ctr().ctr_scan_leaves<3>(ii.get(), [&](Chunk& st) {
        elements += st.leaf_elements().size();
        return bt::LeafScanStep::go_on();
    }));
    CHECK(elements == f.size());
    f.verify();
}

// ---------------------------------------------------------------------------
// The batch undo and the insert's split points

TEST_CASE("undo: removing nothing by positions", "[proto][remove]")
{
    Fl f;
    f.grow(2);
    f.remove(100, 100);
    f.verify();
}

TEST_CASE("insert: into a full leaf of two long runs, inside the second", "[proto][insert][runs]")
{
    // ctr_leaf_split_point(): the start of the run of the insertion point,
    // before it: the insertion goes on in the right part.
    std::string pattern = std::string(60, 'k') + std::string(60, 'n');
    Fl f;
    f.append(make_elems(3000, pattern));
    auto starts = f.leaf_starts();
    for (size_t l = 2; l < 8; l++) {
        auto cur = f.leaf_starts();
        const size_t at = cur[l] + (cur[l + 1] - cur[l]) * 3 / 4;
        INFO("leaf " << l);
        REQUIRE(f.insert(at, make_elems(30, f.model()[at].stream == K ? "k" : "n")) == at + 30);
    }
    f.verify();
}

TEST_CASE("insert: into a full leaf that is one run of one symbol", "[proto][insert][runs]")
{
    // The run is the whole leaf: the split is at the insertion point.
    Fl f;
    f.append(make_elems(5000, "n"));
    auto starts = f.leaf_starts();
    for (size_t l = 2; l < 6; l++) {
        auto cur = f.leaf_starts();
        const size_t at = cur[l] + (cur[l + 1] - cur[l]) / 2;
        REQUIRE(f.insert(at, make_elems(60, "n", 1000)) == at + 60);
    }
    f.verify();
}

TEST_CASE("insert: into a full leaf of one pattern's run, at every offset", "[proto][insert][runs]")
{
    for (size_t off = 0; off < 40; off += 3) {
        Fl f;
        f.append(make_elems(3000, "kns"));
        auto starts = f.leaf_starts();
        const size_t at = std::min(starts[3] + off, starts[4]);
        INFO("offset " << off);
        REQUIRE(f.insert(at, make_elems(50, "ssk")) == at + 50);
        f.verify();
    }
}
