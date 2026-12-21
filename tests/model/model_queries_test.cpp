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

// The reference queries of prototypes/bt/rides/model.hpp on small inputs
// with answers worked out by hand. The oracle has its own tests.

#include <memoria/prototypes/bt/rides/model.hpp>

#include <catch2/catch_test_macros.hpp>

namespace rm = memoria::bt::rides::model;
using memoria::SeqOpType;

TEST_CASE("model.queries.skip") {
    auto r = rm::skip_fw(10, 3, 4);
    CHECK((r.pos == 7 && !r.after_end && !r.before_start));
    r = rm::skip_fw(10, 3, 7);
    CHECK((r.pos == 10 && r.after_end));
    r = rm::skip_bw(10, 3, 3);
    CHECK((r.pos == 0 && !r.before_start));
    r = rm::skip_bw(10, 3, 4);
    CHECK(r.before_start);

    std::vector<int> keys{2, 4, 4, 8};
    CHECK((rm::find_ge(keys, 4).pos == 1 && rm::find_ge(keys, 4).found));
    CHECK((rm::find_ge(keys, 5).pos == 3 && !rm::find_ge(keys, 5).found));
    CHECK((rm::find_ge(keys, 9).pos == 4 && !rm::find_ge(keys, 9).found));
}

TEST_CASE("model.queries.rank_select") {
    //                         0  1  2  3  4  5  6  7
    std::vector<uint8_t> seq{1, 0, 2, 1, 3, 1, 0, 2};

    CHECK(rm::rank(seq, 8, 1, SeqOpType::EQ) == 3);
    CHECK(rm::rank(seq, 4, 1, SeqOpType::EQ) == 2);
    CHECK(rm::rank(seq, 8, 1, SeqOpType::NEQ) == 5);
    CHECK(rm::rank(seq, 8, 1, SeqOpType::LT) == 2);
    CHECK(rm::rank(seq, 8, 1, SeqOpType::LE) == 5);
    CHECK(rm::rank(seq, 8, 1, SeqOpType::GT) == 3);
    CHECK(rm::rank(seq, 8, 2, SeqOpType::GE) == 3);
    CHECK(rm::rank(seq, 2, 6, 0, SeqOpType::EQ) == 0);
    CHECK(rm::rank(seq, 2, 7, 0, SeqOpType::EQ) == 1);

    CHECK(rm::select_fw(seq, 0, 0, 1, SeqOpType::EQ) == 0u);
    CHECK(rm::select_fw(seq, 0, 2, 1, SeqOpType::EQ) == 5u);
    CHECK(rm::select_fw(seq, 1, 0, 1, SeqOpType::EQ) == 3u);
    CHECK(!rm::select_fw(seq, 0, 3, 1, SeqOpType::EQ));
    CHECK(rm::select_fw(seq, 0, 1, 2, SeqOpType::GE) == 4u);
    CHECK(rm::select_fw(seq, 3, 0, 1, SeqOpType::LT) == 6u);

    CHECK(rm::select_bw(seq, 7, 0, 1, SeqOpType::EQ) == 5u);
    CHECK(rm::select_bw(seq, 5, 0, 1, SeqOpType::EQ) == 5u);
    CHECK(rm::select_bw(seq, 5, 2, 1, SeqOpType::EQ) == 0u);
    CHECK(!rm::select_bw(seq, 5, 3, 1, SeqOpType::EQ));
    CHECK(rm::select_bw(seq, 7, 1, 0, SeqOpType::EQ) == 1u);

    // EQ_NLT: symbol 2 number 1, but stop at the first symbol below 2.
    CHECK(rm::select_fw(seq, 2, 0, 2, SeqOpType::EQ_NLT) == 2u);
    CHECK(rm::select_fw(seq, 2, 1, 2, SeqOpType::EQ_NLT) == 3u);
    CHECK(rm::select_fw(seq, 4, 0, 3, SeqOpType::EQ_NLT) == 4u);

    CHECK(rm::count_fw(std::vector<uint8_t>{0, 0, 1, 1, 1, 0}, 2, 1) == 3);
    CHECK(rm::count_fw(std::vector<uint8_t>{0, 0, 1, 1, 1, 0}, 0, 1) == 0);
}

TEST_CASE("model.queries.multimap") {
    rm::MultimapModel<int, int> m;
    m.upsert(5, {50, 51});
    m.upsert(1, {});
    m.upsert(3, {30});
    // keys 1 3 5; structure 0 | 0 1 | 0 1 1
    CHECK(m.keys == std::vector<int>{1, 3, 5});
    CHECK(m.values == std::vector<int>{30, 50, 51});
    CHECK(m.structure == std::vector<uint8_t>{0, 0, 1, 0, 1, 1});
    CHECK(m.check().empty());

    CHECK(m.key_structure_pos(2) == 3);
    CHECK(m.key_structure_pos(3) == 6);
    CHECK((m.values_window(0).offset == 0 && m.values_window(0).size == 0));
    CHECK((m.values_window(2).offset == 1 && m.values_window(2).size == 2));

    CHECK(m.upsert(3, {31, 32, 33}));
    CHECK(m.values == std::vector<int>{31, 32, 33, 50, 51});
    CHECK(m.remove(1));
    CHECK(!m.remove(2));
    CHECK(m.structure == std::vector<uint8_t>{0, 1, 1, 1, 0, 1, 1});
    CHECK(m.values_of(1) == std::vector<int>{50, 51});
    CHECK(m.check().empty());
}

TEST_CASE("model.queries.allocation_map") {
    rm::AllocationMapModel m;
    m.expand(1024);
    CHECK(m.units(0) == 1024);
    CHECK(m.units(8) == 4);
    CHECK(m.free_units(8) == 4);

    // Level-0 bits 0..2 and unit 1 of level 2 (bits 4..7).
    m.setup(0, 0, 3, true);
    m.setup(2, 1, 1, true);
    CHECK(m.allocated(1, 0));
    CHECK(m.allocated(1, 1));
    CHECK(!m.allocated(1, 4));
    CHECK(m.allocated(3, 0));
    CHECK(!m.allocated(3, 1));
    CHECK(m.rank(0, 8) == 1);
    CHECK(m.select0(0, 0, 0) == 3u);
    CHECK(m.select0(0, 0, 1) == 8u);
    CHECK(m.count_free(0, 8) == 1016);
    CHECK(m.select0(2, 0, 0) == 2u);

    // find_unallocated at level 0: the bit 3, then the run from 8.
    std::vector<rm::AllocationMapModel::Extent> ext;
    CHECK(m.find_unallocated(0, 10, 1000, ext) == 10);
    CHECK(ext == std::vector<rm::AllocationMapModel::Extent>{{3, 1, 0}, {8, 9, 0}});
    ext.clear();
    CHECK(m.find_unallocated(0, 2000, 500, ext) == 1017);
    CHECK(ext.size() == 4);

    // The free units scan reports: bit 3 at level 0, units 1 of level 3,
    // 1 of level 4, ...
    auto units = m.maximal_free_units();
    CHECK(units.front() == std::pair<size_t, size_t>{0, 3});
    CHECK(std::find(units.begin(), units.end(), std::pair<size_t, size_t>{3, 1}) != units.end());
    CHECK(std::find(units.begin(), units.end(), std::pair<size_t, size_t>{8, 1}) != units.end());
    CHECK(std::find(units.begin(), units.end(), std::pair<size_t, size_t>{8, 0}) == units.end());

    rm::AllocationMapModel other = m;
    other.setup(0, 3, 1, true);
    CHECK(m.mismatches(other) == std::vector<std::pair<size_t, size_t>>{{0, 3}});

    CHECK(m.count_leaves({{0, 3, 0}, {600, 1, 0}}, {512, 1024}) == 2);
    CHECK(m.count_leaves({{0, 3, 0}, {500, 20, 0}}, {512, 1024}) == 2);
    CHECK(m.count_leaves({{0, 3, 0}}, {512, 1024}) == 1);
}
