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

// Inserts of slices of a batch's structure stream (IOSSRLEBuffer) into a
// leaf's SSRLE sequence, as the batch fill makes them, against a model: at the
// start, in the middle and at the end, slices cut inside runs. The laws: after
// insert(at, slice), symbol i is the model's symbol i; sums() is the count of
// each symbol, and is rank(size(), s) for every s.

#include <memoria/core/packed/tools/packed_struct_ptrs.hpp>
#include <memoria/core/packed/sseq/packed_ssrle_seq.hpp>
#include <memoria/core/datatypes/buffer/ssrle_buffer.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <random>
#include <vector>

using namespace memoria;

namespace {

template <size_t AlphabetSize>
void inserts_against_model(uint64_t seed, size_t steps)
{
    using Seq = PkdSSRLESeqT<AlphabetSize, 256, true>;
    std::mt19937_64 rng(seed);

    // The source: short runs mostly (a multimap's keys and values), long
    // ones sometimes.
    IOSSRLEBuffer<AlphabetSize> buffer;
    std::vector<size_t> source;
    for (size_t c = 0; c < 4000; c++) {
        const size_t s = rng() % AlphabetSize;
        const size_t n = c % 9 == 0 ? 1 + rng() % 40 : 1;
        buffer.append_run(s, n);
        source.insert(source.end(), n, s);
    }

    auto holder = PkdStructHolder<Seq>::make_empty_unique(Seq::compute_block_size(256 * 1024));
    auto so = holder->get_so();
    std::vector<size_t> model;

    for (size_t step = 0; step < steps; step++)
    {
        const size_t n = 1 + rng() % 150;
        const size_t start = rng() % (source.size() - n);
        const int where = static_cast<int>(rng() % 3);
        const size_t at = where == 0 ? 0 : where == 1 ? model.size() : rng() % (model.size() + 1);

        auto state = so.make_update_state();
        REQUIRE(is_success(so.prepare_insert_io_substream(at, buffer, start, n, state.first)));
        so.commit_insert_io_substream(at, buffer, start, n, state.first);
        model.insert(model.begin() + static_cast<ptrdiff_t>(at), source.begin() + static_cast<ptrdiff_t>(start), source.begin() + static_cast<ptrdiff_t>(start + n));

        INFO("seed " << seed << ", step " << step << ", at " << at << ", slice [" << start << ", " << start + n << ")");
        REQUIRE(so.check());
        REQUIRE(so.size() == model.size());

        std::vector<uint64_t> counts(AlphabetSize);
        for (size_t i = 0; i < model.size(); i++) {
            REQUIRE(so.access(i) == model[i]);
            counts[model[i]]++;
        }

        std::vector<uint64_t> sums(AlphabetSize, 7);
        so.sums(Span<uint64_t>(sums.data(), sums.size()));
        REQUIRE(sums == counts);
        for (size_t s = 0; s < AlphabetSize; s++) {
            REQUIRE(so.rank_eq(so.size(), s) == counts[s]);
        }
    }
}

}

TEST_CASE("SSRLE sequence: inserts of buffer slices against the model", "[packed][ssrle]")
{
    // Grows past the size of one index block: sums() with an index too.
    inserts_against_model<2>(31, 120);
    inserts_against_model<4>(32, 120);
}
