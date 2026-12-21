
// Copyright 2021 Victor Smirnov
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

#include <memoria/core/tools/bitmap_select.hpp>
#include <memoria/core/tools/static_array.hpp>
#include <memoria/core/tools/assert.hpp>

#include <memoria/core/tools/generic_error.hpp>

#include <memoria/core/memory/memory.hpp>

#include <memoria/core/datatypes/datatypes.hpp>

#include "ssrleseq_tools.hpp"

#include <vector>

namespace memoria {
namespace ssrleseq {

template <typename Seq>
class ReindexFn {
    using SizeIndexSO   = typename Seq::SizeIndexSO;
    using SumIndexSO    = typename Seq::SumIndexSO;
    using SymbolsRunT   = typename Seq::SymbolsRunT;
    using RunTraits     = typename Seq::RunTraits;
    using SeqSizeT      = typename Seq::SeqSizeT;
    using RunSizeT      = typename Seq::RunSizeT;
    using SymbolT       = typename Seq::SymbolT;

    using SizeDataType = typename SizeIndexSO::DataType;
    using SumDataType  = typename SumIndexSO::DataType;

    static const SymbolT AlphabetSize   = Seq::AlphabetSize;
    static const size_t  AtomsPerBlock  = Seq::AtomsPerBlock;

public:
    void reindex(Seq& seq, Optional<Span<SymbolsRunT>> runs, bool compactify) noexcept
    {
        Span<const SymbolsRunT> syms_span;
        std::vector<SymbolsRunT> syms;

        size_t symbols_block_size_atoms;
        if (runs) {
            symbols_block_size_atoms = RunTraits::compute_size(runs.value());
            syms_span = runs.value();
        }
        else {
            syms = seq.iterator().as_vector();
            if (compactify) {
                RunTraits::compactify_runs(syms);
            }
            symbols_block_size_atoms = RunTraits::compute_size(syms);
            syms_span = to_const_span(syms);
        }

        auto meta = seq.data()->metadata();

        if (meta->code_units() != symbols_block_size_atoms)
        {
            meta->set_code_units(symbols_block_size_atoms);

            seq.data()->resize_block(Seq::SYMBOLS, symbols_block_size_atoms * sizeof(typename Seq::CodeUnitT));
            RunTraits::write_segments_to(syms_span, seq.data()->symbols_block(), 0);
        }

        return rebuild_index(seq);
    }

    // The indexes from the code units, whose number in the metadata is right.
    // The code units before `from_unit` are as they were when the index was
    // built last: the rows of the blocks before the one holding `from_unit`
    // are kept, the blocks from it on are decoded. (Runs do not cross a
    // block's boundary: a block starts with a run.)
    void rebuild_index(Seq& seq, size_t from_unit = 0) noexcept
    {
        const size_t code_units = seq.data()->metadata()->code_units();

        if (code_units > AtomsPerBlock)
        {
            using SizeDTView = DTTViewType<SizeDataType>;
            using Sums = typename SumIndexSO::Values;

            const size_t blocks = div_up(code_units, AtomsPerBlock);

            std::vector<SizeDTView> sizes;
            std::vector<Sums> sums;
            sizes.reserve(blocks);
            sums.reserve(blocks);

            size_t kept = 0;
            if (from_unit >= AtomsPerBlock && seq.data()->has_index())
            {
                auto size_index = seq.size_index();
                auto sum_index  = seq.sum_index();

                kept = std::min(from_unit / AtomsPerBlock, size_index.size());
                for (size_t b = 0; b < kept; b++) {
                    sizes.push_back(size_index.access(0, b));
                    sums.push_back(sum_index.access(b));
                }
            }

            SeqSizeT block_size{};
            Sums block_sums(SeqSizeT{});
            size_t block_runs{};
            size_t next_block_start_idx = (kept + 1) * AtomsPerBlock;

            auto push_block = [&]() {
                sizes.push_back(block_size);
                sums.push_back(block_sums);

                block_size = SeqSizeT{};
                block_sums = Sums(SeqSizeT{});
                block_runs = 0;
                next_block_start_idx += AtomsPerBlock;
            };

            for (auto ii = seq.iterator(kept * AtomsPerBlock); !ii.is_eos();)
            {
                auto run = ii.get();

                if (run)
                {
                    block_size += run.full_run_length();

                    for (size_t s = 0; s < run.pattern_length(); s++) {
                        block_sums[run.symbol(s)] += run.run_length();
                    }

                    block_runs++;
                    ii.next();
                }
                else if (run.is_padding()) {
                    ii.next(run.run_length());
                }
                else {
                    push_block();
                    break;
                }

                if (ii.idx() == next_block_start_idx) {
                    push_block();
                }
            }

            if (block_runs) {
                push_block();
            }

            seq.data()->createIndex(sizes.size());

            seq.size_index().insert_from_fn(0, sizes.size(), [&](size_t, size_t row){
                return sizes[row];
            });
            seq.size_index().reindex();

            seq.sum_index().insert_from_fn(0, sums.size(), [&](size_t column, size_t row){
                return sums[row][column];
            });
            return seq.sum_index().reindex();
        }
        else {
            return seq.data()->removeIndex();
        }
    }

    Expected<void> check(const Seq& seq)
    {
        auto ii = seq.iterator();

        auto symbols_block_size = ii.span().size();

        if (symbols_block_size > AtomsPerBlock)
        {
            auto size_index = seq.size_index();
            LOGOS_TRY_VOID(size_index.check());

            auto sum_index  = seq.sum_index();
            LOGOS_TRY_VOID(sum_index.check());

            SeqSizeT symbols_total_{};
            typename SumIndexSO::Values sums(SeqSizeT{});

            size_t next_block_start_idx = AtomsPerBlock;

            size_t blk_idx{};
            size_t block_cnt{};
            auto check_indexes = [&]() -> Expected<void> {
                if (sum_index.access(blk_idx) != sums) {
                    return make_error(ErrorCode::CORRUPT_DATA,
                        "PkdSSRLESeq: the sum index of block {} is {}, the symbols give {}",
                        blk_idx, sum_index.access(blk_idx), sums
                    );
                }

                typename SizeIndexSO::Values sizes(symbols_total_);

                if (size_index.access(blk_idx) != sizes) {
                    return make_error(ErrorCode::CORRUPT_DATA,
                        "PkdSSRLESeq: the size index of block {} is {}, the symbols give {}",
                        blk_idx, size_index.access(blk_idx), sizes
                    );
                }

                symbols_total_ = SeqSizeT{};
                sums = typename SumIndexSO::Values(SeqSizeT{});
                next_block_start_idx += AtomsPerBlock;
                blk_idx++;
                block_cnt = 0;
                return Expected<void>{};
            };

            while (!ii.is_eos())
            {
                auto run = ii.get();
                if (run)
                {
                    symbols_total_ += run.full_run_length();

                    for (size_t s = 0; s < run.pattern_length(); s++)
                    {
                        auto sym = run.symbol(s);
                        sums[sym] += run.run_length();
                    }

                    block_cnt++;

                    ii.next();                    
                }
                else if (run.is_padding())
                {
                    ii.next(run.run_length());
                }
                else {
                    LOGOS_TRY_VOID(check_indexes());
                    break;
                }

                if (ii.idx() == next_block_start_idx) {
                    LOGOS_TRY_VOID(check_indexes());
                }
            }

            if (block_cnt) {
                LOGOS_TRY_VOID(check_indexes());
            }
        }

        return {};
    }
};


}}
