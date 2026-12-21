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

// IOSSRLEBuffer, the structure stream of a batch input, against its model: the
// symbols it was given, one by one. Laws: size() is the number of symbols;
// symbol(i) is the i-th; rank_to(i) counts each symbol in [0, i); the runs of
// symbol_runs(start, size), written out, are the symbols [start, start + size);
// the runs as merged hold the symbols appended, in order.

#include <memoria/core/datatypes/buffer/ssrle_buffer.hpp>

#include <catch2/catch_test_macros.hpp>

#include <random>
#include <vector>

using namespace memoria;

namespace {

template <size_t AlphabetSize>
using RunOf = SSRLERun<BitsPerSymbolConstexpr(AlphabetSize)>;

template <size_t AlphabetSize>
std::vector<size_t> written_out(Span<const RunOf<AlphabetSize>> runs)
{
    std::vector<size_t> out;
    for (const auto& run: runs) {
        for (uint64_t r = 0; r < run.run_length(); r++) {
            for (uint64_t c = 0; c < run.pattern_length(); c++) {
                out.push_back(run.pattern_symbol(c));
            }
        }
    }
    return out;
}

template <size_t AlphabetSize>
void check_against_model(const IOSSRLEBuffer<AlphabetSize>& buf, const std::vector<size_t>& model, std::mt19937_64& rng)
{
    REQUIRE(buf.size() == model.size());
    REQUIRE(buf.check());
    REQUIRE(written_out<AlphabetSize>(buf.runs()) == model);

    std::vector<uint64_t> ranks(AlphabetSize);
    std::vector<uint64_t> expected(AlphabetSize);
    for (size_t i = 0; i <= model.size(); i++) {
        buf.rank_to(i, Span<uint64_t>(ranks.data(), ranks.size()));
        REQUIRE(ranks == expected);
        if (i < model.size()) {
            REQUIRE(buf.symbol(i) == model[i]);
            expected[model[i]]++;
        }
    }

    std::uniform_int_distribution<size_t> pos(0, model.size());
    for (int t = 0; t < 200; t++) {
        size_t a = pos(rng);
        size_t b = pos(rng);
        if (a > b) std::swap(a, b);
        auto runs = buf.symbol_runs(a, b - a);
        std::vector<size_t> part(model.begin() + a, model.begin() + b);
        REQUIRE(written_out<AlphabetSize>(Span<const RunOf<AlphabetSize>>(runs.data(), runs.size())) == part);
    }
}

// Runs as a producer appends them: a symbol and a length, short ones mostly
// (a multimap's keys and values: 0 1, 0 1 1, ...), long ones sometimes.
template <size_t AlphabetSize>
void random_appends(uint64_t seed, size_t appends, size_t max_length)
{
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<size_t> symbol(0, AlphabetSize - 1);
    std::uniform_int_distribution<size_t> length(1, max_length);

    IOSSRLEBuffer<AlphabetSize> buf;
    std::vector<size_t> model;
    for (size_t c = 0; c < appends; c++) {
        const size_t s = symbol(rng);
        const size_t n = c % 7 == 0 ? length(rng) : 1;
        buf.append_run(s, n);
        model.insert(model.end(), n, s);
    }
    check_against_model(buf, model, rng);

    // Cleared, it is empty and takes runs again.
    buf.clear();
    REQUIRE(buf.size() == 0);
    REQUIRE(buf.runs().empty());
    buf.append_run(AlphabetSize - 1, 3);
    REQUIRE(buf.size() == 3);
    REQUIRE(buf.symbol(2) == AlphabetSize - 1);
}

}

TEST_CASE("IOSSRLEBuffer: an empty buffer")
{
    IOSSRLEBuffer<2> buf;
    std::vector<uint64_t> ranks(2, 7);
    REQUIRE(buf.size() == 0);
    REQUIRE(buf.check());
    buf.rank_to(0, Span<uint64_t>(ranks.data(), ranks.size()));
    REQUIRE(ranks == std::vector<uint64_t>{0, 0});
    REQUIRE(buf.symbol_runs(0, 0).empty());
}

TEST_CASE("IOSSRLEBuffer: alternating symbols merge into few runs")
{
    // A multimap of one value per key: 0 1 0 1 ... The runs merge as a
    // leaf's compaction merges them: far fewer runs than appends (2000
    // appends, 36 runs: literals of about 55 symbols).
    IOSSRLEBuffer<2> buf;
    std::vector<size_t> model;
    for (int c = 0; c < 1000; c++) {
        buf.append_run(0, 1);
        buf.append_run(1, 1);
        model.push_back(0);
        model.push_back(1);
    }
    std::mt19937_64 rng(1);
    check_against_model(buf, model, rng);
    REQUIRE(buf.runs().size() <= 40);
}

TEST_CASE("IOSSRLEBuffer: random runs against the model")
{
    for (uint64_t seed = 1; seed <= 8; seed++) {
        random_appends<2>(seed, 2000, 300);
        random_appends<3>(seed, 2000, 50);
        random_appends<4>(seed, 1000, 1000);
    }
}

TEST_CASE("IOSSRLEBuffer: runs appended as spans")
{
    using RunT = RunOf<2>;
    IOSSRLEBuffer<2> buf;
    std::vector<RunT> runs{RunT::make_run({0, 1}, 3), RunT::make_run({1}, 5), RunT{}, RunT::make_run({0}, 2)};
    buf.append(Span<const RunT>(runs.data(), runs.size()));
    std::vector<size_t> model{0, 1, 0, 1, 0, 1, 1, 1, 1, 1, 1, 0, 0};
    std::mt19937_64 rng(2);
    check_against_model(buf, model, rng);
}
