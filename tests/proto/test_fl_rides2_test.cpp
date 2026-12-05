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

// Rides at their edges (rides/driver.hpp, rides/walk.hpp,
// rides/pkd_query.hpp): the rightmost guide, SUM guides backward and over
// zeros, symbol counts from the end of a leaf and from its start backward,
// descents that find nothing in a branch and clamp to its last child with
// the side accumulators taken back.

#include "test_fl_support.hpp"

#include <memoria/prototypes/bt/rides/standard.hpp>

using namespace memoria;
using namespace memoria::proto;
using namespace memoria::proto::test;
namespace rd = memoria::bt::rides;

namespace {

size_t count_of(const Model& m, uint8_t s) {
    return static_cast<size_t>(std::count_if(m.begin(), m.end(), [&](const Elem& e) { return e.stream == s; }));
}

uint64_t num_sum(const Model& m, size_t pos)
{
    uint64_t sum = 0;
    for (size_t c = 0; c < pos && c < m.size(); c++) {
        if (m[c].stream == N) {
            sum += m[c].num;
        }
    }
    return sum;
}

// The last position of the tree, with the sizes of every stream.
constexpr rd::Ride to_the_end = rd::ride({
    .name  = "to_the_end",
    .start = rd::from_root,
    .guide = rd::rightmost(),
    .also  = {rd::size(rd::stream(3)), rd::size(rd::stream(0)), rd::sum(rd::path(1, 1))},
});

constexpr rd::Ride to_the_start = rd::ride({
    .name  = "to_the_start",
    .start = rd::from_root,
    .guide = rd::leftmost(),
    .also  = {rd::size(rd::stream(3))},
});

// The numbers' SUM, forward and backward from a position.
constexpr rd::Ride sum_fw = rd::ride({
    .name  = "sum_fw",
    .start = rd::from_position(rd::forward),
    .guide = rd::ge(rd::sum(rd::path(1, 1))),
    .also  = {rd::size(rd::stream(1))},
});

constexpr rd::Ride sum_bw = rd::ride({
    .name  = "sum_bw",
    .start = rd::from_position(rd::backward),
    .guide = rd::ge(rd::sum(rd::path(1, 1))),
    .also  = {rd::size(rd::stream(1))},
});

constexpr rd::Ride sum_bw_gt = rd::ride({
    .name  = "sum_bw_gt",
    .start = rd::from_position(rd::backward),
    .guide = rd::gt(rd::sum(rd::path(1, 1))),
});

// A seek in the structure stream that counts the numbers' sum and keys.
constexpr rd::Ride seek_counting = rd::ride({
    .name  = "seek_counting",
    .start = rd::from_root,
    .guide = rd::gt(rd::size(rd::stream(3))),
    .also  = {rd::sum(rd::path(1, 1)), rd::count(rd::structure, rd::symbol(0))},
});

constexpr rd::Ride skip_counting = rd::ride({
    .name  = "skip_counting",
    .start = rd::from_position(rd::forward),
    .guide = rd::gt(rd::size(rd::stream(3))),
    .also  = {rd::sum(rd::path(1, 1)), rd::count(rd::structure, rd::symbol(0))},
});

constexpr rd::Ride skip_back_counting = rd::ride({
    .name  = "skip_back_counting",
    .start = rd::from_position(rd::backward),
    .guide = rd::gt(rd::size(rd::stream(3))),
    .also  = {rd::sum(rd::path(1, 1)), rd::count(rd::structure, rd::symbol(0))},
});

template <int Sym>
constexpr rd::Ride select_fw = rd::ride({
    .name  = "select_fw",
    .start = rd::from_position(rd::forward),
    .guide = rd::reaches(rd::count(rd::structure, rd::symbol(Sym))),
});

template <int Sym>
constexpr rd::Ride select_bw = rd::ride({
    .name  = "select_bw",
    .start = rd::from_position(rd::backward),
    .guide = rd::reaches(rd::count(rd::structure, rd::symbol(Sym))),
});

ChunkPtr at_leaf_end(Fl& f, size_t l)
{
    auto starts = f.leaf_starts();
    auto ii = f.seek(starts[l + 1] - 1);
    auto end = f.ctr().make_block_iterator_state(std::type_identity<Chunk>{});
    end->prepare_ride(*ii);
    end->iter_set_leaf_prefix(ii->iter_leaf_prefix());
    end->finish_ride(static_cast<size_t>(ii->leaf_size()), static_cast<size_t>(ii->leaf_size()), false);
    return end;
}

}

TEST_CASE("rides2: rightmost from the root: the end, with every stream's size", "[proto][rides]")
{
    Fl f;
    f.grow(3, "knnsss");
    rd::Result r;
    auto ii = value_or_throw(f.ctr().ctr_ride_root<to_the_end>(std::type_identity<Chunk>{}, uint64_t{0}, &r));
    CHECK(ii->is_after_end());
    CHECK(static_cast<size_t>(ii->entry_offset()) == f.size());
    CHECK(r.acc.also[0] == f.size());
    CHECK(r.acc.also[1] == count_of(f.model(), K));
    CHECK(r.acc.also[2] == num_sum(f.model(), f.size()));
}

TEST_CASE("rides2: leftmost from the root: the start", "[proto][rides]")
{
    Fl f;
    f.grow(3);
    rd::Result r;
    auto ii = value_or_throw(f.ctr().ctr_ride_root<to_the_start>(std::type_identity<Chunk>{}, uint64_t{0}, &r));
    CHECK(ii->entry_offset() == 0);
    CHECK(r.acc.also[0] == 0);
}

TEST_CASE("rides2: SUM forward from a position, target 0 over zeros", "[proto][rides]")
{
    // Numbers 0: GE 0 is the start itself.
    Fl f;
    Model zeros;
    for (size_t c = 0; c < 3000; c++) {
        zeros.push_back(num(0));
    }
    f.append(zeros);
    f.verify();
    for (size_t p: {size_t{5}, size_t{700}, size_t{2000}}) {
        auto ii = value_or_throw(f.ctr().ctr_seek_in<1>(p));
        auto jj = value_or_throw(f.ctr().ctr_ride_from<sum_fw>(ii.get(), static_cast<size_t>(ii->leaf_pos()), uint64_t{0}));
        CHECK(static_cast<size_t>(jj->entry_offset()) == p);
    }
}

TEST_CASE("rides2: SUM forward and backward from a position", "[proto][rides]")
{
    Fl f;
    f.grow(3, "n");
    const Model& m = f.model();
    // Numbers are their index (make_elems): the sum of [a, b) is known.
    for (size_t p: {size_t{10}, size_t{900}, size_t{2500}}) {
        auto ii = value_or_throw(f.ctr().ctr_seek_in<1>(p));
        // Forward: the number where the sum from p reaches the target.
        for (uint64_t t: {uint64_t{1}, uint64_t{50000}, uint64_t{1} << 40}) {
            rd::Result r;
            auto jj = value_or_throw(f.ctr().ctr_ride_from<sum_fw>(ii.get(), static_cast<size_t>(ii->leaf_pos()), t, &r));
            size_t k = p;
            uint64_t acc = 0;
            while (k < m.size() && acc + m[k].num < t) {
                acc += m[k].num;
                k++;
            }
            INFO("from " << p << " target " << t);
            CHECK(static_cast<size_t>(jj->entry_offset()) == k);
        }
        // Backward: from p down, the number where the sum reaches it.
        for (uint64_t t: {uint64_t{1}, uint64_t{20000}, uint64_t{1} << 40}) {
            rd::Result r;
            auto jj = value_or_throw(f.ctr().ctr_ride_from<sum_bw>(ii.get(), static_cast<size_t>(ii->leaf_pos()), t, &r));
            long k = static_cast<long>(p);
            uint64_t acc = 0;
            while (k >= 0 && acc + m[static_cast<size_t>(k)].num < t) {
                acc += m[static_cast<size_t>(k)].num;
                k--;
            }
            INFO("back from " << p << " target " << t);
            if (k < 0) {
                CHECK(jj->is_before_start());
            }
            else {
                CHECK(static_cast<size_t>(jj->entry_offset()) == static_cast<size_t>(k));
            }
            auto gg = value_or_throw(f.ctr().ctr_ride_from<sum_bw_gt>(ii.get(), static_cast<size_t>(ii->leaf_pos()), t));
            CHECK(gg);
        }
    }
}

TEST_CASE("rides2: past the end from the root and from positions, with side accumulators", "[proto][rides]")
{
    Fl f;
    f.grow(3, "kns");
    const Model& m = f.model();
    const size_t keys = count_of(m, K);
    rd::Result r;
    auto ii = value_or_throw(f.ctr().ctr_ride_root<seek_counting>(std::type_identity<Chunk>{}, uint64_t(f.size() * 2), &r));
    CHECK(static_cast<size_t>(ii->entry_offset()) == f.size());
    CHECK(r.acc.also[0] == num_sum(m, m.size()));
    CHECK(r.acc.also[1] == keys);

    auto starts = f.leaf_starts();
    for (size_t p: {size_t{0}, starts[3] + 1, f.size() - 2}) {
        auto jj = f.seek(p);
        rd::Result rr;
        auto kk = value_or_throw(f.ctr().ctr_ride_from<skip_counting>(jj.get(), static_cast<size_t>(jj->leaf_pos()), uint64_t(f.size() * 3), &rr));
        INFO("from " << p);
        CHECK(static_cast<size_t>(kk->entry_offset()) == f.size());
        CHECK(rr.acc.also[0] == num_sum(m, m.size()) - num_sum(m, p));
        rd::Result rb;
        auto bb = value_or_throw(f.ctr().ctr_ride_from<skip_back_counting>(jj.get(), static_cast<size_t>(jj->leaf_pos()), uint64_t(f.size() * 3), &rb));
        CHECK(bb->is_before_start());
    }
}

TEST_CASE("rides2: select from the end of a leaf, and backward from a leaf's start", "[proto][rides]")
{
    Fl f;
    f.grow(3, "knnsss");
    auto starts = f.leaf_starts();
    const Model& m = f.model();
    auto end = at_leaf_end(f, 3);
    // From the end of leaf 3: the first string at or after the next leaf's start.
    auto jj = value_or_throw(f.ctr().ctr_ride_from<select_fw<2>>(end.get(), static_cast<size_t>(end->leaf_pos()), uint64_t{0}));
    size_t want = starts[4];
    while (m[want].stream != S) {
        want++;
    }
    CHECK(static_cast<size_t>(jj->entry_offset()) == want);

    // Backward from the start of the container: not found.
    auto first = f.seek(0);
    auto bb = value_or_throw(f.ctr().ctr_ride_from<select_bw<2>>(first.get(), 0, uint64_t{0}));
    CHECK(bb->is_before_start());
    // Backward from a leaf's first element past every string: before the start.
    auto ls = f.seek(starts[5]);
    auto cc = value_or_throw(f.ctr().ctr_ride_from<select_bw<1>>(ls.get(), 0, uint64_t(f.size())));
    CHECK(cc->is_before_start());
}

TEST_CASE("rides2: a ride on an empty container", "[proto][rides]")
{
    Fl f;
    rd::Result r;
    auto ii = value_or_throw(f.ctr().ctr_ride_root<to_the_end>(std::type_identity<Chunk>{}, uint64_t{0}, &r));
    CHECK(ii->entry_offset() == 0);
    CHECK(r.acc.also[0] == 0);
    auto jj = value_or_throw(f.ctr().ctr_ride_root<seek_counting>(std::type_identity<Chunk>{}, uint64_t{5}, &r));
    CHECK(jj->entry_offset() == 0);
    auto kk = value_or_throw(f.ctr().ctr_seek_in<1>(3));
    CHECK(kk->entry_offset() == 0);
}

namespace {

template <int Sym>
constexpr rd::Ride select_nlt = rd::ride({
    .name  = "select_nlt",
    .start = rd::from_position(rd::forward),
    .guide = rd::reaches(rd::count(rd::structure, rd::symbols(SeqOpType::EQ_NLT, Sym))),
});

}

TEST_CASE("rides2: rides from a leaf's end and on an empty container: the queries' edges", "[proto][rides]")
{
    {
        // The end of a leaf: the searches in it start at its size.
        Fl f;
        f.grow(3, "knnsss");
        auto end = at_leaf_end(f, 2);
        auto a = value_or_throw(f.ctr().ctr_ride_from<sum_fw>(end.get(), static_cast<size_t>(end->leaf_pos()), uint64_t{1}));
        CHECK(a);
        auto b = value_or_throw(f.ctr().ctr_ride_from<select_fw<1>>(end.get(), static_cast<size_t>(end->leaf_pos()), uint64_t{0}));
        CHECK(b);
        // EQ_NLT: the first number, or a stop at a smaller symbol (a key).
        auto ii = f.seek(f.leaf_starts()[3] + 2);
        auto c = value_or_throw(f.ctr().ctr_ride_from<select_nlt<1>>(ii.get(), static_cast<size_t>(ii->leaf_pos()), uint64_t{0}));
        CHECK(c);
    }
    {
        Fl f;
        rd::Result r;
        auto a = value_or_throw(f.ctr().ctr_ride_root<rd::standard::find_ge>(std::type_identity<StreamChunk<0>>{}, uint64_t{5}, &r));
        CHECK(a->entry_offset() == 0);
        auto ii = f.seek(0);
        auto b = value_or_throw(f.ctr().ctr_ride_from<sum_bw>(ii.get(), 0, uint64_t{1}));
        CHECK(b);
        auto c = value_or_throw(f.ctr().ctr_ride_from<select_bw<1>>(ii.get(), 0, uint64_t{0}));
        CHECK(c);
    }
}
