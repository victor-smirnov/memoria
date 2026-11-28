
// Copyright 2022 Victor Smirnov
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


#pragma once

#include <memory>

#include "ssrleseq_test_base.hpp"

namespace memoria {
namespace tests {

template <size_t AlphabetSize, bool Use64BitSize = false>
class PackedSSRLESearchableSequenceRLETest: public PackedSSRLESequenceTestBase<AlphabetSize, Use64BitSize> {

    using MyType = PackedSSRLESearchableSequenceRLETest<AlphabetSize, Use64BitSize>;
    using Base = PackedSSRLESequenceTestBase<AlphabetSize, Use64BitSize>;

    using typename Base::SymbolsRunT;
    using typename Base::RunTraits;

    using typename Base::Seq;    
    using typename Base::SeqPtr;

    using Base::getRandom;
    using Base::getRandom1;
    using Base::make_empty_sequence;
    using Base::make_random_sequence;
    using Base::make_sequence;
    using Base::assert_spans_equal;
    using Base::push_back;
    using Base::split_runs;
    using Base::make_span;
    using Base::out;
    using Base::size_;

    using Base::Bps;

public:

    PackedSSRLESearchableSequenceRLETest(){}

    static void init_suite(TestSuite& suite) {
        MMA_CLASS_TESTS(suite, testCreate, testRank, testSelect, testSplitAtEdges, testCompactify);
    }


    void testSplitAtEdges()
    {
        // Splitting at an edge of a run must not produce empty runs.
        SymbolsRunT run = SymbolsRunT::make_run({1}, 10);

        auto at_start = run.split(0);
        assert_equals(0, at_start.left.span().size());
        assert_equals(1, at_start.right.span().size());
        assert_equals(run, at_start.right.span()[0]);

        auto at_end = run.split(run.full_run_length());
        assert_equals(1, at_end.left.span().size());
        assert_equals(0, at_end.right.span().size());
        assert_equals(run, at_end.left.span()[0]);
    }

    void testCompactify()
    {
        std::initializer_list<size_t> pattern = {1,0,1,1,0};

        // {1,0,1} and {1,0} together complete the pattern of the runs around them.
        std::vector<SymbolsRunT> runs = {
            SymbolsRunT::make_run(pattern, 5),
            SymbolsRunT::make_run({1,0,1}, 1),
            SymbolsRunT{},
            SymbolsRunT::make_run({1,0}, 1),
            SymbolsRunT{},
            SymbolsRunT::make_run(pattern, 3)
        };

        RunTraits::compactify_runs(runs);

        std::vector<SymbolsRunT> non_empty;
        for (const SymbolsRunT& run: runs) {
            if (run) {
                non_empty.push_back(run);
            }
        }

        assert_equals(1, non_empty.size());
        assert_equals(SymbolsRunT::make_run(pattern, 9), non_empty[0]);
    }


    void testSelect()
    {
        std::initializer_list<size_t> syms = {1,0,1,1,0,1,0};

        size_t ranks[2]{0, 0};
        for (size_t sym: syms) {
            ranks[sym]++;
        }

        size_t run_length = 10;
        SymbolsRunT run = SymbolsRunT::make_run(syms, run_length);

        size_t pattern_length = run.pattern_length();

        size_t pos1 = run.select_fw_eq(0, 0);
        assert_equals(1, pos1);

        size_t patterns = 5;
        size_t pos2 = run.select_fw_eq(ranks[0] * patterns + 1, 0);
        assert_equals(pattern_length * patterns + 4, pos2);

        size_t pos3 = run.select_fw_lt(16, 1);
        assert_equals(39, pos3);

        size_t pos4 = run.select_fw_le(21, 1);
        assert_equals(21, pos4);
    }

    void testRank()
    {
        std::initializer_list<size_t> syms = {1,0,1,1,0,1,0};

        size_t ranks[2]{0, 0};
        for (size_t sym: syms) {
            ranks[sym]++;
        }

        size_t run_length = 10;
        SymbolsRunT run = SymbolsRunT::make_run(syms, run_length);
        size_t pattern_length = run.pattern_length();

        std::vector<size_t> ranks1(AlphabetSize);
        run.full_ranks(make_span(ranks1));

        assert_equals(ranks[0] * run_length, ranks1[0]);
        assert_equals(ranks[1] * run_length, ranks1[1]);

        size_t sym0_full_rank = run.full_rank_eq(0);
        assert_equals(ranks[0] * run_length, sym0_full_rank);

        std::vector<size_t> ranks2(AlphabetSize);

        size_t patterns = 2;
        run.ranks(pattern_length * patterns + 4, make_span(ranks2));

        assert_equals(ranks[0] * patterns + 1, ranks2[0]);
        assert_equals(ranks[1] * patterns + 3, ranks2[1]);

        size_t sym0_rank = run.rank_eq(pattern_length * patterns + 4, 0);
        assert_equals(ranks[0] * patterns + 1, sym0_rank);
    }

    void testCreate()
    {
        size_t pattern_length = 3;
        size_t run_length = 1;

        SymbolsRunT run1(pattern_length, 0xFFFFFFFFFFFFFFFF, run_length);

        size_t pattern = (size_t(1) << (Bps * pattern_length)) - 1;
        assert_equals(pattern, run1.pattern());
        assert_equals(pattern_length, run1.pattern_length());
        assert_equals(run_length, run1.run_length());

        std::initializer_list<size_t> syms = {1,0,1,1,0,1,0};

        SymbolsRunT run2 = SymbolsRunT::make_run(syms, run_length);

        size_t cnt{};
        for (size_t sym: syms) {
            assert_equals(sym, run2.symbol(cnt));
            cnt++;
        }

        assert_equals(cnt, run2.pattern_length());
        assert_equals(run_length, run2.run_length());

        SymbolsRunT run3;

        assert_equals(0, run3.pattern());
        assert_equals(0, run3.pattern_length());
        assert_equals(0, run3.run_length());
    }
};


}}
