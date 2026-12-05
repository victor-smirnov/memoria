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

// Rides and iterators of the prototype on TestFL (bt_c_find.hpp,
// rides/driver.hpp, bt_iterator.hpp): rides from the root, from a position
// forward and backward, uptree; guides on the size of each stream, on the
// SUM column of the numbers, on the MAX column of the keys, on symbol counts
// of the structure stream; side accumulators of every stream; the not-found
// clamps at both ends; the iterator's positions in every stream and its
// prefixes; moves to the next and the previous leaf; the leaf scan.

#include "test_fl_support.hpp"

#include <memoria/prototypes/bt/rides/standard.hpp>

#include <numeric>

using namespace memoria;
using namespace memoria::proto;
using namespace memoria::proto::test;
namespace rd = memoria::bt::rides;

namespace {

using CtrSizeT = uint64_t;

// The structure position by the model of element `k` of stream `s`.
size_t ss_of(const Model& m, uint8_t s, size_t k)
{
    size_t seen = 0;
    for (size_t c = 0; c < m.size(); c++) {
        if (m[c].stream == s) {
            if (seen == k) {
                return c;
            }
            seen++;
        }
    }
    return m.size();
}

size_t count_of(const Model& m, uint8_t s) {
    return static_cast<size_t>(std::count_if(m.begin(), m.end(), [&](const Elem& e) { return e.stream == s; }));
}

// The sum of the numbers before structure position `pos`.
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

// A seek in the structure stream with the prefixes of every data stream and
// of the numbers' sum as side accumulators.
constexpr rd::Ride seek_ss_counting = rd::ride({
    .name  = "seek_ss_counting",
    .start = rd::from_root,
    .guide = rd::gt(rd::size(rd::stream(3))),
    .also  = {rd::size(rd::stream(0)), rd::size(rd::stream(1)), rd::size(rd::stream(2)), rd::sum(rd::path(1, 1))},
});

// The number at which the numbers' prefix sum reaches the target (SUM, GE).
constexpr rd::Ride find_num_sum = rd::ride({
    .name  = "find_num_sum",
    .start = rd::from_root,
    .guide = rd::ge(rd::sum(rd::path(1, 1))),
    .also  = {rd::size(rd::stream(1))},
});

// The first key not less than the target (MAX, GE), and greater (GT).
constexpr rd::Ride find_key_ge = rd::ride({
    .name  = "find_key_ge",
    .start = rd::from_root,
    .guide = rd::ge(rd::max(rd::path(0, 1))),
});

constexpr rd::Ride find_key_gt = rd::ride({
    .name  = "find_key_gt",
    .start = rd::from_root,
    .guide = rd::gt(rd::max(rd::path(0, 1))),
});

// Element number `target` of symbol class `s` in the structure stream,
// from the root.
template <int Sym>
constexpr rd::Ride select_ss = rd::ride({
    .name  = "select_ss",
    .start = rd::from_root,
    .guide = rd::reaches(rd::count(rd::structure, rd::symbol(Sym))),
});

// The same forward and backward from a position.
template <int Sym>
constexpr rd::Ride select_ss_fw = rd::ride({
    .name  = "select_ss_fw",
    .start = rd::from_position(rd::forward),
    .guide = rd::reaches(rd::count(rd::structure, rd::symbol(Sym))),
});

template <int Sym>
constexpr rd::Ride select_ss_bw = rd::ride({
    .name  = "select_ss_bw",
    .start = rd::from_position(rd::backward),
    .guide = rd::reaches(rd::count(rd::structure, rd::symbol(Sym))),
});

// The prefix at an iterator's path: every stream, the numbers' sum, and the
// keys among the structure symbols. With a leftmost guide the ride's stream
// (the one its start position is in) is its first side measure's: the
// structure stream's size goes first.
constexpr rd::Ride prefix_uptree = rd::ride({
    .name  = "prefix_uptree",
    .start = rd::uptree_prefix,
    .guide = rd::leftmost(),
    .also  = {rd::size(rd::stream(3)), rd::size(rd::stream(0)), rd::sum(rd::path(1, 1)), rd::count(rd::structure, rd::symbol(0))},
});

// A skip forward in the structure stream counting the strings on the way.
constexpr rd::Ride skip_ss_counting = rd::ride({
    .name  = "skip_ss_counting",
    .start = rd::from_position(rd::forward),
    .guide = rd::gt(rd::size(rd::stream(3))),
    .also  = {rd::size(rd::stream(2)), rd::sum(rd::path(1, 1))},
});

// Positions aimed at a tree's leaves: each leaf's first two and last two
// positions, the ends of the container.
std::vector<size_t> aimed(Fl& f)
{
    std::vector<size_t> out;
    auto starts = f.leaf_starts();
    for (size_t l = 0; l + 1 < starts.size(); l++) {
        for (size_t p: {starts[l], starts[l] + 1, starts[l + 1] - 2, starts[l + 1] - 1}) {
            if (p < f.size()) {
                out.push_back(p);
            }
        }
    }
    out.push_back(f.size());
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

}

// ---------------------------------------------------------------------------
// Seeks from the root

TEST_CASE("rides: a seek in the structure stream sets every stream's position", "[proto][rides]")
{
    Fl f;
    f.grow(3);
    for (size_t p: aimed(f)) {
        auto ii = f.seek(p);
        CHECK(static_cast<size_t>(ii->entry_offset()) == p);
        f.check_positions(*ii, p);
    }
}

TEST_CASE("rides: a seek at the end is after the end of the last leaf", "[proto][rides]")
{
    Fl f;
    f.grow(2);
    auto ii = f.seek(f.size());
    CHECK(ii->is_after_end());
    CHECK(static_cast<size_t>(ii->entry_offset()) == f.size());
    auto next = value_or_throw(f.ctr().ctr_next_leaf(ii.get()));
    CHECK(!next);
}

TEST_CASE("rides: a seek past the end is clamped to the end", "[proto][rides]")
{
    Fl f;
    f.grow(2);
    auto ii = f.seek(f.size() + 1000);
    CHECK(ii->is_after_end());
    CHECK(static_cast<size_t>(ii->entry_offset()) == f.size());
}

TEST_CASE("rides: a seek in an empty container", "[proto][rides]")
{
    Fl f;
    auto ii = f.seek(0);
    CHECK(ii->is_after_end());
    CHECK(ii->entry_offset() == 0);
}

TEST_CASE("rides: a seek in each data stream lands on the element's structure position", "[proto][rides]")
{
    Fl f;
    f.grow(3, "kknsss");
    const Model& m = f.model();
    for (size_t k: {size_t{0}, size_t{1}, count_of(m, K) / 2, count_of(m, K) - 1}) {
        auto ii = value_or_throw(f.ctr().ctr_seek_in<0>(k));
        CHECK(static_cast<size_t>(ii->entry_offset()) == k);
        CHECK(static_cast<size_t>(ii->iter_global_position(3)) == ss_of(m, K, k));
    }
    for (size_t k: {size_t{0}, count_of(m, N) / 3, count_of(m, N) - 1}) {
        auto ii = value_or_throw(f.ctr().ctr_seek_in<1>(k));
        CHECK(static_cast<size_t>(ii->iter_global_position(3)) == ss_of(m, N, k));
    }
    for (size_t k: {size_t{0}, count_of(m, S) / 3, count_of(m, S) - 1}) {
        auto ii = value_or_throw(f.ctr().ctr_seek_in<2>(k));
        CHECK(static_cast<size_t>(ii->iter_global_position(3)) == ss_of(m, S, k));
    }
}

TEST_CASE("rides: a seek in a data stream at each leaf's first and last element of it", "[proto][rides]")
{
    Fl f;
    f.grow(3, "kns");
    const Model& m = f.model();
    for (size_t p: aimed(f)) {
        if (p >= m.size()) {
            continue;
        }
        const uint8_t s = m[p].stream;
        const size_t k = f.model_positions(p)[s];
        size_t got = 0;
        if (s == K) got = static_cast<size_t>(value_or_throw(f.ctr().ctr_seek_in<0>(k))->iter_global_position(3));
        if (s == N) got = static_cast<size_t>(value_or_throw(f.ctr().ctr_seek_in<1>(k))->iter_global_position(3));
        if (s == S) got = static_cast<size_t>(value_or_throw(f.ctr().ctr_seek_in<2>(k))->iter_global_position(3));
        INFO("position " << p);
        CHECK(got == p);
    }
}

TEST_CASE("rides: a seek in a data stream past its end goes to the end of the container", "[proto][rides]")
{
    Fl f;
    f.grow(2, "kns");
    auto ii = value_or_throw(f.ctr().ctr_seek_in<1>(count_of(f.model(), N)));
    CHECK(static_cast<size_t>(ii->entry_offset()) == count_of(f.model(), N));
    CHECK(static_cast<size_t>(ii->iter_global_position(3)) == f.size());
}

TEST_CASE("rides: a seek in a stream the container has no element of", "[proto][rides]")
{
    Fl f;
    f.grow(2, "kn");
    auto ii = value_or_throw(f.ctr().ctr_seek_in<2>(0));
    CHECK(ii->entry_offset() == 0);
    CHECK(static_cast<size_t>(ii->iter_global_position(3)) == f.size());
}

// ---------------------------------------------------------------------------
// Side accumulators

TEST_CASE("rides: side accumulators of every stream and of the SUM column", "[proto][rides]")
{
    Fl f;
    f.grow(3, "knnss");
    for (size_t p: aimed(f)) {
        rd::Result r;
        auto ii = value_or_throw(f.ctr().ctr_ride_root<seek_ss_counting>(std::type_identity<Chunk>{}, uint64_t(p), &r));
        auto mp = f.model_positions(p);
        INFO("position " << p);
        // Before the leaf: the descent's accumulators; the leaf adds its part.
        CHECK(r.acc.also[0] == mp[0]);
        CHECK(r.acc.also[1] == mp[1]);
        CHECK(r.acc.also[2] == mp[2]);
        CHECK(r.acc.also[3] == num_sum(f.model(), p));
    }
}

TEST_CASE("rides: a ride's trace has one step per level", "[proto][rides][trace]")
{
    Fl f;
    f.grow(3);
    rd::Trace trace;
    auto r = value_or_throw(rd::run_at<seek_ss_counting>(f.ctr(), {}, 0, uint64_t(f.size() / 2), &trace));
    REQUIRE(trace.size() == f.height());
    for (size_t l = 0; l < trace.size(); l++) {
        INFO("step " << l);
        CHECK(trace[l].level == static_cast<int>(f.height() - 1 - l));
        CHECK(!trace[l].climbing);
    }
    CHECK(trace.back().level == 0);
    CHECK(r.result.found);
}

// ---------------------------------------------------------------------------
// Guides on columns

TEST_CASE("rides: a SUM guide on the numbers' column", "[proto][rides]")
{
    Fl f;
    f.grow(3, "kns");
    const Model& m = f.model();
    const uint64_t total = num_sum(m, m.size());
    for (uint64_t target: {uint64_t{0}, uint64_t{1}, total / 3, total / 2 + 7, total - 1, total}) {
        rd::Result r;
        auto ii = value_or_throw(f.ctr().ctr_ride_root<find_num_sum>(std::type_identity<StreamChunk<1>>{}, target, &r));
        // The number where the prefix sum including it reaches the target.
        size_t k = 0;
        uint64_t acc = 0;
        for (size_t c = 0; c < m.size(); c++) {
            if (m[c].stream == N) {
                if (acc + m[c].num >= target) {
                    break;
                }
                acc += m[c].num;
                k++;
            }
        }
        INFO("target " << target);
        CHECK(static_cast<size_t>(ii->entry_offset()) == k);
    }
}

TEST_CASE("rides: a SUM guide past the total clamps to the end", "[proto][rides]")
{
    Fl f;
    f.grow(2, "kns");
    const uint64_t total = num_sum(f.model(), f.size());
    rd::Result r;
    auto ii = value_or_throw(f.ctr().ctr_ride_root<find_num_sum>(std::type_identity<StreamChunk<1>>{}, total + 100, &r));
    CHECK(!r.found);
    CHECK(static_cast<size_t>(ii->entry_offset()) == count_of(f.model(), N));
}

TEST_CASE("rides: a MAX guide on sorted keys, GE and GT", "[proto][rides]")
{
    Fl f;
    // Keys 0, 3, 6, ... (every third element is a key, valued by its index).
    f.grow(3, "kns");
    const Model& m = f.model();
    const size_t keys = count_of(m, K);
    for (size_t k: {size_t{0}, size_t{1}, keys / 2, keys - 1}) {
        const uint64_t key = m[ss_of(m, K, k)].num;
        rd::Result r;
        auto ge = value_or_throw(f.ctr().ctr_ride_root<find_key_ge>(std::type_identity<StreamChunk<0>>{}, key, &r));
        CHECK(static_cast<size_t>(ge->entry_offset()) == k);
        CHECK(r.exact);
        auto gt = value_or_throw(f.ctr().ctr_ride_root<find_key_gt>(std::type_identity<StreamChunk<0>>{}, key));
        CHECK(static_cast<size_t>(gt->entry_offset()) == k + 1);
        // Between two keys: the next one, not exact.
        auto mid = value_or_throw(f.ctr().ctr_ride_root<find_key_ge>(std::type_identity<StreamChunk<0>>{}, key + 1, &r));
        CHECK(static_cast<size_t>(mid->entry_offset()) == k + 1);
        CHECK(!r.exact);
    }
}

TEST_CASE("rides: a MAX guide past the largest key is not found, at the end", "[proto][rides]")
{
    Fl f;
    f.grow(2, "kns");
    rd::Result r;
    auto ii = value_or_throw(f.ctr().ctr_ride_root<find_key_ge>(std::type_identity<StreamChunk<0>>{}, ~uint64_t{0}, &r));
    CHECK(!r.found);
    CHECK(static_cast<size_t>(ii->entry_offset()) == count_of(f.model(), K));
}

// ---------------------------------------------------------------------------
// Symbol counts of the structure stream

TEST_CASE("rides: select of each symbol of the structure stream from the root", "[proto][rides]")
{
    Fl f;
    f.grow(3, "knnsss");
    const Model& m = f.model();
    auto check = [&]<int Sym>(std::integral_constant<int, Sym>) {
        const size_t total = count_of(m, static_cast<uint8_t>(Sym));
        for (size_t k: {size_t{0}, size_t{1}, total / 2, total - 1}) {
            // reaches(count): symbol number k, from 0.
            auto ii = value_or_throw(f.ctr().ctr_ride_root<select_ss<Sym>>(std::type_identity<Chunk>{}, uint64_t(k)));
            INFO("symbol " << Sym << ", rank " << k);
            CHECK(static_cast<size_t>(ii->entry_offset()) == ss_of(m, static_cast<uint8_t>(Sym), k));
        }
    };
    check(std::integral_constant<int, 0>{});
    check(std::integral_constant<int, 1>{});
    check(std::integral_constant<int, 2>{});
}

TEST_CASE("rides: select forward from a position", "[proto][rides]")
{
    Fl f;
    f.grow(3, "knnsss");
    const Model& m = f.model();
    for (size_t p: aimed(f)) {
        if (p >= m.size()) {
            continue;
        }
        auto ii = f.seek(p);
        const size_t before = f.model_positions(p)[S];
        for (size_t k: {size_t{0}, size_t{1}, size_t{50}, size_t{700}}) {
            auto jj = value_or_throw(f.ctr().ctr_ride_from<select_ss_fw<2>>(ii.get(), static_cast<size_t>(ii->leaf_pos()), uint64_t(k)));
            const size_t want = ss_of(m, S, before + k);
            INFO("from " << p << ", rank " << k);
            CHECK(static_cast<size_t>(jj->entry_offset()) == want);
        }
    }
}

TEST_CASE("rides: select backward from a position", "[proto][rides]")
{
    Fl f;
    f.grow(3, "knnsss");
    const Model& m = f.model();
    for (size_t p: aimed(f)) {
        if (p >= m.size() || p == 0) {
            continue;
        }
        auto ii = f.seek(p);
        // Backward from p: the k-th key at or before p.
        const size_t upto = f.model_positions(p + 1)[K];
        for (size_t k: {size_t{0}, size_t{1}, size_t{40}}) {
            if (k >= upto) {
                continue;
            }
            auto jj = value_or_throw(f.ctr().ctr_ride_from<select_ss_bw<0>>(ii.get(), static_cast<size_t>(ii->leaf_pos()), uint64_t(k)));
            INFO("from " << p << ", rank " << k);
            CHECK(static_cast<size_t>(jj->entry_offset()) == ss_of(m, K, upto - 1 - k));
        }
    }
}

TEST_CASE("rides: the uptree prefix at every aimed position", "[proto][rides]")
{
    Fl f;
    f.grow(3, "knnsss");
    for (size_t p: aimed(f)) {
        auto ii = f.seek(p);
        auto r = value_or_throw(f.ctr().ctr_ride_uptree<prefix_uptree>(ii->path(), static_cast<size_t>(ii->leaf_pos())));
        auto mp = f.model_positions(p);
        INFO("position " << p);
        CHECK(r.acc.also[0] == p);
        CHECK(r.acc.also[1] == mp[0]);
        CHECK(r.acc.also[2] == num_sum(f.model(), p));
        CHECK(r.acc.also[3] == mp[0]);
    }
}

// ---------------------------------------------------------------------------
// Skips

TEST_CASE("rides: skips forward in the structure stream: in the leaf, to the next, far", "[proto][rides]")
{
    Fl f;
    f.grow(3);
    const size_t n = f.size();
    for (size_t p: aimed(f)) {
        if (p >= n) {
            continue;
        }
        auto ii = f.seek(p);
        for (size_t d: {size_t{0}, size_t{1}, size_t{2}, size_t{100}, size_t{3000}, n}) {
            auto jj = value_or_throw(f.ctr().ctr_skip_fw<3>(ii.get(), d));
            REQUIRE(jj);
            INFO("from " << p << " by " << d);
            CHECK(static_cast<size_t>(jj->entry_offset()) == std::min(n, p + d));
            f.check_positions(*jj, std::min(n, p + d));
        }
    }
}

TEST_CASE("rides: skips backward in the structure stream", "[proto][rides]")
{
    Fl f;
    f.grow(3);
    for (size_t p: aimed(f)) {
        auto ii = f.seek(p);
        for (size_t d: {size_t{0}, size_t{1}, size_t{2}, size_t{100}, size_t{3000}}) {
            auto jj = value_or_throw(f.ctr().ctr_skip_bw<3>(ii.get(), d));
            REQUIRE(jj);
            INFO("from " << p << " by " << d);
            if (d <= p) {
                CHECK(!jj->is_before_start());
                CHECK(static_cast<size_t>(jj->entry_offset()) == p - d);
            }
            else {
                CHECK(jj->is_before_start());
            }
        }
    }
}

TEST_CASE("rides: a skip backward from before the start gives nothing", "[proto][rides]")
{
    Fl f;
    f.grow(2);
    auto ii = f.seek(3);
    auto jj = value_or_throw(f.ctr().ctr_skip_bw<3>(ii.get(), 10));
    REQUIRE(jj);
    REQUIRE(jj->is_before_start());
    auto kk = value_or_throw(f.ctr().ctr_skip_bw<3>(jj.get(), 1));
    CHECK(!kk);
}

TEST_CASE("rides: a skip forward from after the end gives nothing", "[proto][rides]")
{
    Fl f;
    f.grow(2);
    auto ii = f.seek(f.size());
    auto jj = value_or_throw(f.ctr().ctr_skip_fw<3>(ii.get(), 1));
    CHECK(!jj);
}

TEST_CASE("rides: skips in a data stream move by its elements", "[proto][rides]")
{
    Fl f;
    f.grow(3, "kknsss");
    const Model& m = f.model();
    const size_t keys = count_of(m, K);
    for (size_t k: {size_t{0}, size_t{5}, keys / 2}) {
        auto ii = value_or_throw(f.ctr().ctr_seek_in<0>(k));
        for (size_t d: {size_t{1}, size_t{7}, size_t{400}}) {
            auto jj = value_or_throw(f.ctr().ctr_skip_fw<0>(ii.get(), d));
            REQUIRE(jj);
            INFO("key " << k << " by " << d);
            CHECK(static_cast<size_t>(jj->entry_offset()) == std::min(keys, k + d));
            if (k + d < keys) {
                CHECK(static_cast<size_t>(jj->iter_global_position(3)) == ss_of(m, K, k + d));
            }
        }
    }
}

TEST_CASE("rides: a skip from a position counts the strings and sums the numbers it passes", "[proto][rides]")
{
    Fl f;
    f.grow(3, "knnsss");
    const Model& m = f.model();
    for (size_t p: aimed(f)) {
        if (p >= m.size()) {
            continue;
        }
        auto ii = f.seek(p);
        for (size_t d: {size_t{1}, size_t{33}, size_t{2500}}) {
            const size_t to = std::min(m.size(), p + d);
            rd::Result r;
            auto jj = value_or_throw(f.ctr().ctr_ride_from<skip_ss_counting>(ii.get(), static_cast<size_t>(ii->leaf_pos()), uint64_t(d), &r));
            INFO("from " << p << " by " << d);
            CHECK(r.acc.also[0] == f.model_positions(to)[S] - f.model_positions(p)[S]);
            CHECK(r.acc.also[1] == num_sum(m, to) - num_sum(m, p));
        }
    }
}

// ---------------------------------------------------------------------------
// Leaves and prefixes

TEST_CASE("rides: next_leaf walks every leaf with the prefixes carried", "[proto][iter]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    auto ii = f.seek(0);
    size_t l = 0;
    while (ii) {
        INFO("leaf " << l);
        CHECK(static_cast<size_t>(ii->chunk_offset()) == starts[l]);
        CHECK(ii->iter_prefix_valid());
        ii->iter_check_prefix();
        ii = value_or_throw(f.ctr().ctr_next_leaf(ii.get()));
        l++;
    }
    CHECK(l + 1 == starts.size());
}

TEST_CASE("rides: prev_leaf walks back from the last leaf", "[proto][iter]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    auto ii = f.seek(f.size() - 1);
    size_t l = starts.size() - 2;
    while (ii) {
        INFO("leaf " << l);
        CHECK(static_cast<size_t>(ii->chunk_offset()) == starts[l]);
        ii->iter_check_prefix();
        ii = value_or_throw(f.ctr().ctr_prev_leaf(ii.get()));
        if (l == 0) {
            CHECK(!ii);
        }
        else {
            l--;
        }
    }
}

TEST_CASE("rides: an iterator's prefixes computed by an uptree ride when invalid", "[proto][iter]")
{
    Fl f;
    f.grow(3);
    auto ii = f.seek(f.size() / 2);
    auto prefix = ii->iter_leaf_prefix();
    ii->iter_invalidate_prefix();
    CHECK(!ii->iter_prefix_valid());
    auto again = ii->iter_leaf_prefix();
    CHECK(ii->iter_prefix_valid());
    for (size_t s = 0; s < 4; s++) {
        CHECK(again[s] == prefix[s]);
    }
}

TEST_CASE("rides: a ride from an iterator with invalid prefixes gives one with invalid prefixes", "[proto][iter]")
{
    Fl f;
    f.grow(3);
    const size_t d = f.size() / 2;
    auto ii = f.seek(100);
    ii->iter_invalidate_prefix();
    auto jj = value_or_throw(f.ctr().ctr_skip_fw<3>(ii.get(), d));
    REQUIRE(jj);
    CHECK(!jj->iter_prefix_valid());
    // The first read computes them.
    CHECK(static_cast<size_t>(jj->entry_offset()) == 100 + d);
    CHECK(jj->iter_prefix_valid());
    f.check_positions(*jj, 100 + d);
}

TEST_CASE("rides: the iterator an insert returns has the prefixes of an uptree ride", "[proto][iter]")
{
    Fl f;
    f.grow(3);
    const size_t at = f.size() / 3;
    size_t calls = 0, done = 0;
    Model elems = make_elems(4000, "kns", 1u << 26);
    f.ctr().ctr_mutate([&]() -> Expected<void> {
        LOGOS_TRY(auto ii, f.ctr().ctr_insert_ss(at, Fl::producer(elems, BatchPlan{}, calls, done)));
        auto stored = ii->iter_leaf_prefix();
        auto uptree = ii->iter_uptree_prefix();
        for (size_t s = 0; s < 4; s++) {
            CHECK(stored[s] == uptree[s]);
        }
        return {};
    });
}

// ---------------------------------------------------------------------------
// The leaf scan

TEST_CASE("scan: go_on visits every leaf once, at its start after the first", "[proto][scan]")
{
    Fl f;
    f.grow(3);
    auto starts = f.leaf_starts();
    auto ii = f.seek(5);
    std::vector<size_t> seen;
    bool stopped = value_or_throw(f.ctr().ctr_scan_leaves<3>(ii.get(), [&](Chunk& st) {
        seen.push_back(static_cast<size_t>(st.entry_offset()));
        return memoria::bt::LeafScanStep::go_on();
    }));
    CHECK(!stopped);
    REQUIRE(seen.size() == starts.size() - 1);
    CHECK(seen[0] == 5);
    for (size_t l = 1; l < seen.size(); l++) {
        CHECK(seen[l] == starts[l]);
    }
}

TEST_CASE("scan: stop ends the scan early", "[proto][scan]")
{
    Fl f;
    f.grow(3);
    size_t calls = 0;
    auto ii = f.seek(0);
    bool stopped = value_or_throw(f.ctr().ctr_scan_leaves<3>(ii.get(), [&](Chunk&) {
        return ++calls == 3 ? memoria::bt::LeafScanStep::stop() : memoria::bt::LeafScanStep::go_on();
    }));
    CHECK(stopped);
    CHECK(calls == 3);
}

TEST_CASE("scan: skip_to in the leaf, to a later leaf, and past the end", "[proto][scan]")
{
    Fl f;
    f.grow(3);
    const size_t n = f.size();
    auto starts = f.leaf_starts();
    std::vector<size_t> targets{3, 4, starts[1] + 2, starts[5] + 1, starts[5] + 1, n / 2, n - 1};
    std::vector<size_t> seen;
    size_t t = 0;
    auto ii = f.seek(0);
    bool stopped = value_or_throw(f.ctr().ctr_scan_leaves<3>(ii.get(), [&](Chunk& st) {
        seen.push_back(static_cast<size_t>(st.entry_offset()));
        if (t < targets.size()) {
            return memoria::bt::LeafScanStep::skip_to(targets[t++]);
        }
        return memoria::bt::LeafScanStep::skip_to(n + 10);
    }));
    CHECK(!stopped);
    REQUIRE(seen.size() == targets.size() + 1);
    CHECK(seen[0] == 0);
    for (size_t c = 0; c < targets.size(); c++) {
        INFO("skip " << c);
        CHECK(seen[c + 1] == targets[c]);
    }
}

TEST_CASE("scan: a skip back is an error", "[proto][scan]")
{
    Fl f;
    f.grow(2);
    auto ii = f.seek(100);
    auto r = f.ctr().ctr_scan_leaves<3>(ii.get(), [&](Chunk&) {
        return memoria::bt::LeafScanStep::skip_to(50);
    });
    CHECK(!r);
}

TEST_CASE("scan: from an iterator after the end of a leaf", "[proto][scan]")
{
    Fl f;
    f.grow(2);
    auto ii = f.seek(f.size());
    size_t calls = 0;
    value_or_throw(f.ctr().ctr_scan_leaves<3>(ii.get(), [&](Chunk& st) {
        calls++;
        CHECK(st.is_after_end());
        return memoria::bt::LeafScanStep::go_on();
    }));
    CHECK(calls == 1);
}

TEST_CASE("scan: in a data stream, skip_to by its positions", "[proto][scan]")
{
    Fl f;
    f.grow(3, "knnsss");
    const size_t nums = count_of(f.model(), N);
    auto ii = value_or_throw(f.ctr().ctr_seek_in<1>(0));
    std::vector<size_t> seen;
    value_or_throw(f.ctr().ctr_scan_leaves<1>(ii.get(), [&](StreamChunk<1>& st) {
        seen.push_back(static_cast<size_t>(st.entry_offset()));
        const size_t next = seen.back() + nums / 7;
        return next < nums ? memoria::bt::LeafScanStep::skip_to(next) : memoria::bt::LeafScanStep::stop();
    }));
    REQUIRE(seen.size() >= 7);
    for (size_t c = 0; c < seen.size(); c++) {
        CHECK(seen[c] == c * (nums / 7));
    }
}
