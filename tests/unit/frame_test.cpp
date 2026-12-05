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

// Frames (docs/ctr-api-design.md, section 11), step F1: the schema's eDSL,
// SymbolSpan, the column encodings, typed frames; their laws on frames built
// by hand in the leaves' own encodings (Arrow-like offsets and data, SSRLE
// runs), against a model.

#include <memoria/api/common/frame.hpp>
#include <memoria/core/datatypes/datatypes.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <map>
#include <random>
#include <ranges>
#include <string>
#include <vector>

using namespace memoria;
namespace rng = std::ranges;

namespace memoria {

// A multimap's frames: keys, and values in runs of keys.
struct FrameTestMMap {};
template <>
constexpr FrameSpec frame_spec<FrameTestMMap> = FrameSpecBuilder()
    .stream("keys").substream("key", ^^Varchar)
    .stream("values").runs_of("keys").substream("value", ^^UBigInt)
    .build();

// What the applied API has no case of yet: a substream of two columns, and
// symbol substreams (flags).
struct FrameTestDocs {};
template <>
constexpr FrameSpec frame_spec<FrameTestDocs> = FrameSpecBuilder()
    .stream("docs")
        .substream("id", ^^UBigInt)
        .substream("point", ^^Double).columns({"x", "y"})
        .symbols("deleted", 2)
        .symbols("lang", 16)
    .build();

}

namespace {

// ---------------------------------------------------------------------------
// The schema.

using MMFrame = Frame<FrameTestMMap>;
using DocsFrame = Frame<FrameTestDocs>;

constexpr const FrameSpec& docs = frame_spec<FrameTestDocs>;
static_assert(docs.streams.size() == 1 && docs.substreams.size() == 4 && docs.columns.size() == 5);
static_assert(column_index(docs, "y") == 2 && docs.columns[2].substream == 1 && docs.columns[2].index == 1);
static_assert(docs.substreams[3].kind == SubstreamKind::symbols && docs.substreams[3].alphabet == 16);
static_assert(frame_spec<FrameTestMMap>.streams[1].parent == 0);
static_assert(!HasFrameSpec<int> && HasFrameSpec<FrameTestMMap>);

// The columns' types, by the schema.
static_assert(std::same_as<decltype(std::declval<const MMFrame&>().column<"key">()), DTColumn<Varchar>>);
static_assert(std::same_as<decltype(std::declval<const MMFrame&>().column<"value">()), DTSpan<UBigInt>>);
static_assert(std::same_as<decltype(std::declval<const DocsFrame&>().column<"x">()), DTSpan<Double>>);
static_assert(std::same_as<decltype(std::declval<const DocsFrame&>().column<"lang">()), SymbolSpan<16>>);

static_assert(MMFrame::request<"value">() == FrameRequest{0b10, 0, false});
static_assert(DocsFrame::request<"id", "y">() == FrameRequest{0b101, 0, false});
static_assert((MMFrame::request<"key">() | MMFrame::request_tails<"values">()) == FrameRequest{0b1, 0b10, true});
static_assert(MMFrame::request_all() == FrameRequest{0b11, 0, true});

// A schema's errors.
static_assert(FrameSpecBuilder().stream("a").substream("k", ^^UBigInt)
                  .stream("b").substream("v", ^^UBigInt).build().error.contains("runs_of"));
static_assert(FrameSpecBuilder().stream("a").substream("k", ^^UBigInt).substream("k", ^^UBigInt)
                  .build().error.contains("repeated"));
static_assert(FrameSpecBuilder().stream("a").substream("k", ^^UBigInt)
                  .stream("b").runs_of("c").substream("v", ^^UBigInt).build().error.contains("not before"));
static_assert(FrameSpecBuilder().stream("a").symbols("f", 300).build().error.contains("alphabet"));
static_assert(FrameSpecBuilder().stream("a").build().error.contains("no substreams"));

// The spans' concepts.
static_assert(rng::forward_range<SymbolSpan<2>> && rng::sized_range<SymbolSpan<2>> && rng::view<SymbolSpan<2>>);
static_assert(std::same_as<rng::range_value_t<SymbolSpan<16>>, uint8_t>);
static_assert(rng::random_access_range<VarColumn<Varchar>> && rng::view<VarColumn<Varchar>>);
static_assert(rng::random_access_range<DTColumn<Varchar>> && rng::sized_range<DTColumn<Varchar>>);
static_assert(std::same_as<rng::range_reference_t<DTColumn<Varchar>>, DTRef<Varchar>>);
static_assert(std::same_as<rng::range_value_t<DTColumn<Varchar>>, std::string>);

// ---------------------------------------------------------------------------
// Encodings, as the leaves have them.

// SSRLE units of symbols: runs of one symbol, and, where symbols alternate
// as `a b a b ...`, runs of the pattern `a b`. `merged`: the runs merged as
// a sequence merges them (short ones into literals: a pattern, once).
template <size_t Alphabet>
std::vector<uint16_t> encode_symbols(const std::vector<uint8_t>& symbols, bool merged = false)
{
    using SpanT = SymbolSpan<Alphabet>;
    using RunT = typename SpanT::RunT;
    using RunTraits = typename SpanT::RunTraits;

    std::vector<RunT> runs;
    size_t c = 0;
    while (c < symbols.size()) {
        size_t n = 1;
        while (c + n < symbols.size() && symbols[c + n] == symbols[c]) {
            ++n;
        }
        if (n == 1 && c + 3 < symbols.size() && symbols[c + 1] != symbols[c] &&
            symbols[c + 2] == symbols[c] && symbols[c + 3] == symbols[c + 1])
        {
            size_t pairs = 1;
            while (c + 2 * pairs + 1 < symbols.size() && symbols[c + 2 * pairs] == symbols[c] &&
                   symbols[c + 2 * pairs + 1] == symbols[c + 1]) {
                ++pairs;
            }
            runs.push_back(RunT::make_run({symbols[c], symbols[c + 1]}, pairs));
            c += 2 * pairs;
            continue;
        }
        runs.push_back(RunT::make_run({symbols[c]}, n));
        c += n;
    }
    if (merged) {
        RunTraits::compactify_runs(runs);
        while (!runs.empty() && !runs.back()) {
            runs.pop_back();
        }
    }

    std::vector<uint16_t> units(RunTraits::compute_size(Span<const RunT>(runs.data(), runs.size()), 0) + 1);
    RunTraits::write_segments_to(Span<const RunT>(runs.data(), runs.size()),
                                 Span<uint16_t>(units.data(), units.size()), 0);
    return units;
}

// A column of strings as a packed buffer has it: size + 1 byte offsets, then
// the bytes; and as views, made when they are exported (into the bytes,
// which move with the column).
struct VarData {
    std::vector<uint32_t> offsets{0};
    std::string bytes;
    mutable std::vector<U8StringView> views_;

    explicit VarData(const std::vector<std::string>& values) {
        for (const auto& v: values) {
            bytes += v;
            offsets.push_back(static_cast<uint32_t>(bytes.size()));
        }
    }

    const U8StringView* views() const {
        views_.clear();
        for (size_t c = 0; c + 1 < offsets.size(); c++) {
            views_.emplace_back(bytes.data() + offsets[c], offsets[c + 1] - offsets[c]);
        }
        return views_.data();
    }
};

// ---------------------------------------------------------------------------
// A multimap cut into frames at any symbols of its structure.

using Model = std::vector<std::pair<std::string, std::vector<uint64_t>>>;

struct LeafData {
    std::vector<std::string> keys;
    std::vector<uint64_t> values;
    std::vector<uint8_t> symbols;
    uint64_t key_prefix{}, value_prefix{}, tail{};

    VarData var{{}};
    std::vector<uint16_t> units;

    void seal(bool merged) {
        var = VarData(keys);
        units = encode_symbols<2>(symbols, merged);
    }

    MMFrame frame(FrameRequest request, bool views) const
    {
        return MMFrame::make(request, [&](FrameRequest req, FrameABI& abi) {
            abi.streams[0] = StreamABI{static_cast<uint32_t>(keys.size()), key_prefix, 0};
            abi.streams[1] = StreamABI{static_cast<uint32_t>(values.size()), value_prefix,
                                       req.tail(1) ? tail : 0};
            if (req.column(0)) {
                abi.columns[0] = views
                    ? ColumnABI{ColumnKind::views, static_cast<uint32_t>(keys.size()), var.views(), nullptr, 0}
                    : ColumnABI{ColumnKind::var, static_cast<uint32_t>(keys.size()), var.bytes.data(),
                                var.offsets.data(), 0};
            }
            if (req.column(1)) {
                abi.columns[1] = ColumnABI{ColumnKind::fixed, static_cast<uint32_t>(values.size()),
                                           values.data(), nullptr, 0};
            }
            if (req.structure) {
                abi.structure = ColumnABI{ColumnKind::symbols, static_cast<uint32_t>(symbols.size()),
                                          units.data(), nullptr, static_cast<uint32_t>(units.size())};
            }
        });
    }
};

Model make_model(std::mt19937_64& rnd, size_t keys)
{
    Model m;
    for (size_t c = 0; c < keys; c++) {
        std::vector<uint64_t> run;
        const size_t n = c % 17 == 5 ? 300 : rnd() % 4;
        for (size_t v = 0; v < n; v++) {
            run.push_back(c * 1000 + v);
        }
        m.emplace_back(fmt::format("key{:04}-{}", c, std::string(rnd() % 20, 'x')), std::move(run));
    }
    return m;
}

// The leaves: cuts at random symbols of the structure.
std::vector<LeafData> cut(const Model& m, std::mt19937_64& rnd, bool merged = false)
{
    std::vector<uint8_t> all;
    for (const auto& [k, run]: m) {
        all.push_back(0);
        all.insert(all.end(), run.size(), 1);
    }

    std::vector<LeafData> leaves(1);
    size_t keys = 0, values = 0, in_run = 0, left = 1 + rnd() % 64;
    for (uint8_t sym: all) {
        if (left-- == 0) {
            leaves.emplace_back();
            leaves.back().key_prefix = keys;
            leaves.back().value_prefix = values;
            left = rnd() % 64;
        }
        auto& leaf = leaves.back();
        leaf.symbols.push_back(sym);
        if (sym == 0) {
            leaf.keys.push_back(m[keys++].first);
            in_run = 0;
        }
        else {
            leaf.values.push_back(m[keys - 1].second[in_run++]);
            ++values;
        }
    }

    // Tails: values of the last key of a leaf in the leaves after it.
    for (size_t l = 0; l < leaves.size(); l++) {
        uint64_t tail = 0;
        for (size_t n = l + 1; n < leaves.size(); n++) {
            auto it = rng::find(leaves[n].symbols, uint8_t{0});
            tail += static_cast<uint64_t>(it - leaves[n].symbols.begin());
            if (it != leaves[n].symbols.end()) {
                break;
            }
        }
        leaves[l].tail = leaves[l].keys.empty() ? 0 : tail;
        leaves[l].seal(merged);
    }
    return leaves;
}

}

TEST_CASE("frames: SymbolSpan is its symbols", "[frame]")
{
    std::mt19937_64 rnd(17);
    for (int round = 0; round < 50; round++) {
        INFO("round " << round);
        std::vector<uint8_t> symbols;
        const size_t size = 1 + rnd() % 2000;
        while (symbols.size() < size) {
            const uint8_t s = static_cast<uint8_t>(rnd() % 4);
            const size_t n = rnd() % 3 == 0 ? 1 + rnd() % 300 : 1;
            symbols.insert(symbols.end(), n, s);
            if (rnd() % 4 == 0) {
                for (size_t c = 0, p = 2 + rnd() % 30; c < p; c++) {
                    symbols.push_back(1);
                    symbols.push_back(3);
                }
            }
        }
        const auto units = encode_symbols<4>(symbols, round % 2);
        SymbolSpan<4> span(nullptr, Span<const uint16_t>(units.data(), units.size()), symbols.size());

        REQUIRE(span.size() == symbols.size());
        CHECK(rng::equal(span, symbols));
        uint64_t in_runs = 0;
        for (const auto& r: span.runs()) {
            in_runs += r.length;
        }
        CHECK(in_runs == symbols.size());

        std::vector<uint8_t> decoded(symbols.size());
        span.decode(decoded);
        CHECK(decoded == symbols);

        for (int q = 0; q < 20; q++) {
            const uint64_t pos = rnd() % (symbols.size() + 1);
            const uint8_t s = static_cast<uint8_t>(rnd() % 4);
            const auto expected = static_cast<uint64_t>(rng::count(symbols.begin(), symbols.begin() + pos, s));
            CHECK(span.rank(pos, s) == expected);
            if (pos < symbols.size()) {
                CHECK(span[pos] == symbols[pos]);
            }

            // select is rank's inverse.
            const uint64_t r = rnd() % (span.rank(s) + 2);
            auto at = span.select(r, s);
            if (r < span.rank(s)) {
                REQUIRE(at);
                CHECK(symbols[*at] == s);
                CHECK(span.rank(*at, s) == r);
            }
            else {
                CHECK(!at);
            }

            // A subspan is the slice.
            const uint64_t from = rnd() % (symbols.size() + 1);
            const uint64_t count = rnd() % (symbols.size() + 1);
            const auto sub = span.subspan(from, count);
            const auto to = std::min<uint64_t>(symbols.size(), from + count);
            CHECK(rng::equal(sub, std::vector<uint8_t>(symbols.begin() + from, symbols.begin() + to)));
            CHECK(sub.rank(sub.size(), s) == static_cast<uint64_t>(
                      rng::count(symbols.begin() + from, symbols.begin() + to, s)));

            // select of a subspan, from inside a run: a symbol `s` of the
            // slice with r of them before it.
            const uint64_t in_sub = sub.rank(s);
            if (in_sub > 0) {
                const uint64_t sr = rnd() % in_sub;
                const auto sat = sub.select(sr, s);
                REQUIRE(sat);
                CHECK(symbols[from + *sat] == s);
                CHECK(sub.rank(*sat, s) == sr);
            }
            CHECK(!sub.select(in_sub, s));
        }
    }
}

TEST_CASE("frames: columns, encoded as the leaves have them", "[frame]")
{
    const std::vector<std::string> values{"", "a", "bcd", "", "efghij", "k"};
    VarData data(values);
    const auto var = DTColumn<Varchar>::var(nullptr, data.offsets.data(), data.bytes.data(), values.size());
    const auto views = DTColumn<Varchar>::views(nullptr, data.views(), values.size());

    CHECK((var | rng::to<std::vector<std::string>>()) == values);
    CHECK((views | rng::to<std::vector<std::string>>()) == values);
    CHECK(var.kind() == ColumnKind::var);
    CHECK(var[4] == "efghij");
    CHECK((var.subspan(2, 3) | rng::to<std::vector<std::string>>()) ==
          std::vector<std::string>(values.begin() + 2, values.begin() + 5));

    // visit gives the column of its encoding.
    var.visit([&](const auto& col) {
        CHECK(std::same_as<std::remove_cvref_t<decltype(col)>, VarColumn<Varchar>>);
        CHECK((col | rng::to<std::vector<std::string>>()) == values);
    });
    views.visit([&](const auto& col) {
        CHECK(std::same_as<std::remove_cvref_t<decltype(col)>, DTSpan<Varchar>>);
        CHECK((col | rng::to<std::vector<std::string>>()) == values);
    });
}

TEST_CASE("frames: a multimap's frames are its entries", "[frame]")
{
    std::mt19937_64 rnd(5);
    for (int round = 0; round < 20; round++) {
        INFO("round " << round);
        const Model model = make_model(rnd, 1 + rnd() % 400);
        const auto leaves = cut(model, rnd, round % 4 >= 2);
        const bool views = round % 2;

        // Entries assembled from the frames: a run goes on in the heads of
        // the frames after its key's.
        Model assembled;
        for (const auto& leaf: leaves) {
            const auto f = leaf.frame(MMFrame::request_all() | MMFrame::request_tails<"values">(), views);
            const auto keys = f.column<"key">();
            const auto vals = f.column<"value">();
            const auto runs = f.runs<"values">();

            // A run and the head: read first in a frame, by a pass that
            // stops at them; read after, from the runs it derives; runs'.
            {
                CHECK(leaf.frame(MMFrame::request_all(), views).head<"values">() == runs[0]);
                for (size_t k = 0; k < keys.size(); k++) {
                    const std::pair<uint32_t, uint32_t> expected(runs[k], runs[k + 1]);
                    CHECK(leaf.frame(MMFrame::request_all(), views).run<"values">(k) == expected);
                }
                const auto g = leaf.frame(MMFrame::request_all(), views);
                CHECK(g.head<"values">() == runs[0]);
                for (size_t k = 0; k < keys.size(); k++) {
                    CHECK(g.run<"values">(k) == std::pair<uint32_t, uint32_t>(runs[k], runs[k + 1]));
                }
                CHECK(f.head<"values">() == runs[0]);
                if (!keys.empty()) {
                    CHECK(f.run<"values">(keys.size() - 1) ==
                          std::pair<uint32_t, uint32_t>(runs[keys.size() - 1], runs[keys.size()]));
                }
            }

            // The laws of runs.
            REQUIRE(runs.size() == keys.size() + 1);
            CHECK(rng::is_sorted(runs));
            CHECK(runs.back() == vals.size());
            CHECK(keys.size() == f.stream<"keys">().size);
            CHECK(f.stream<"values">().size == vals.size());

            // The head: the last key's before.
            if (runs[0] > 0) {
                REQUIRE(!assembled.empty());
                for (uint32_t c = 0; c < runs[0]; c++) {
                    assembled.back().second.push_back(vals[c]);
                }
            }
            for (size_t k = 0; k < keys.size(); k++) {
                std::vector<uint64_t> run(vals.begin() + runs[k], vals.begin() + runs[k + 1]);
                assembled.emplace_back(std::string(keys[k]), std::move(run));
            }

            // The tail: the last key's run after the frame.
            if (!keys.empty()) {
                const auto& last = model[f.stream<"keys">().prefix + keys.size() - 1];
                CHECK(runs.back() - runs[runs.size() - 2] + f.tail<"values">() == last.second.size());
            }
        }
        CHECK(assembled == model);
    }
}

TEST_CASE("frames: only what is asked for is exported", "[frame]")
{
    std::mt19937_64 rnd(9);
    const Model model = make_model(rnd, 50);
    const auto leaves = cut(model, rnd);

    // Keys alone: neither values nor structure.
    const auto f = leaves[0].frame(MMFrame::request<"key">(), false);
    CHECK(f.column<"key">().size() == leaves[0].keys.size());
    CHECK(f.request() == MMFrame::request<"key">());
    CHECK(!f.request().column(1));
    CHECK(!f.request().structure);
}

TEST_CASE("frames: substreams of several columns, and symbols", "[frame]")
{
    const std::vector<uint64_t> ids{10, 11, 12, 13, 14};
    const std::vector<double> x{0.5, 1.5, 2.5, 3.5, 4.5}, y{-1, -2, -3, -4, -5};
    const std::vector<uint8_t> deleted{0, 1, 0, 0, 1};
    const std::vector<uint8_t> lang{3, 3, 15, 0, 3};
    const auto deleted_units = encode_symbols<2>(deleted);
    const auto lang_units = encode_symbols<16>(lang);

    const auto f = DocsFrame::make(DocsFrame::request_all(), [&](FrameRequest, FrameABI& abi) {
        abi.streams[0] = StreamABI{5, 0, 0};
        abi.columns[0] = ColumnABI{ColumnKind::fixed, 5, ids.data(), nullptr, 0};
        abi.columns[1] = ColumnABI{ColumnKind::fixed, 5, x.data(), nullptr, 0};
        abi.columns[2] = ColumnABI{ColumnKind::fixed, 5, y.data(), nullptr, 0};
        abi.columns[3] = ColumnABI{ColumnKind::symbols, 5, deleted_units.data(), nullptr,
                                   static_cast<uint32_t>(deleted_units.size())};
        abi.columns[4] = ColumnABI{ColumnKind::symbols, 5, lang_units.data(), nullptr,
                                   static_cast<uint32_t>(lang_units.size())};
    });

    CHECK(rng::equal(f.column<"id">(), ids));
    CHECK(rng::equal(f.column<"x">(), x));
    CHECK(rng::equal(f.column<"y">(), y));
    CHECK(rng::equal(f.column<"deleted">(), deleted));
    CHECK(rng::equal(f.column<"lang">(), lang));
    CHECK(f.column<"deleted">().rank(1) == 2);
    CHECK(*f.column<"lang">().select(2, 3) == 4);
}
