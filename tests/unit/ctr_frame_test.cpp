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

// Frames of containers (docs/ctr-api-design.md, section 11, step F2): every
// leaf exported as a frame of its container's schema; the frames joined are
// the container's entries, against a model. Variable-size columns come in
// the packed layout (ColumnKind::var), with nothing copied.

#include <memoria/api/common/ctr_compose.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/vector/vector_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <map>
#include <ranges>
#include <string>
#include <vector>

using namespace memoria;
namespace rng = std::ranges;

namespace {

using P = CoreApiProfile;
using CtrID = ApiProfileCtrID<P>;

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

std::string skey(int c) { return fmt::format("k{:05}", c); }

// The frames of every leaf, from the chunk at the first entry.
template <typename Name, typename CtrPtr>
std::vector<Frame<Name>> frames_of(const CtrPtr& ctr, FrameRequest request)
{
    std::vector<Frame<Name>> out;
    for (auto chunk = ctr->seek_entry(0); chunk; chunk = chunk->next_chunk()) {
        out.push_back(Frame<Name>::make(request, [&](FrameRequest r, FrameABI& abi) {
            chunk->export_frame(r, abi);
        }));
    }
    return out;
}

// The schemas of the containers, checked against their layouts when the
// containers' library is built (bt_frame_export.hpp).
static_assert(frame_spec<Map<Varchar, Varchar>>.streams.size() == 1);
static_assert(frame_spec<Multimap<Varchar, Varchar>>.streams[1].parent == 0);
static_assert(std::same_as<decltype(std::declval<const Frame<Set<Varchar>>&>().column<"key">()), DTColumn<Varchar>>);

}

TEST_CASE("container frames: a map's", "[ctr-frame]")
{
    using MapT = Map<Varchar, Varchar>;
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        std::map<std::string, std::string> model;
        for (int c = 0; c < 5000; c++) {
            model[skey(c) + std::string(c % 13, 'x')] = fmt::format("v{}", c * 3);
        }
        auto map = ctr::build(snp, MapT(), ctr_id(1), model);

        std::vector<std::pair<std::string, std::string>> joined;
        uint64_t prefix = 0;
        const auto frames = frames_of<MapT>(map, Frame<MapT>::request_all());
        REQUIRE(frames.size() > 3);
        for (const auto& f: frames) {
            const auto keys = f.template column<"key">();
            const auto values = f.template column<"value">();
            CHECK(keys.kind() == ColumnKind::var);
            CHECK(keys.size() == values.size());
            CHECK(f.template stream<"entries">().size == keys.size());
            CHECK(f.template stream<"entries">().prefix == prefix);
            prefix += keys.size();
            for (size_t c = 0; c < keys.size(); c++) {
                joined.emplace_back(std::string(keys[c]), std::string(values[c]));
            }
        }
        CHECK(joined == std::vector<std::pair<std::string, std::string>>(model.begin(), model.end()));

        // Only what is asked for.
        const auto keys_only = frames_of<MapT>(map, Frame<MapT>::request<"key">());
        CHECK(!keys_only[0].request().column(1));
        CHECK(keys_only[0].template column<"key">().size() == frames[0].template column<"key">().size());
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("container frames: a set's and a vector's", "[ctr-frame]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        std::vector<std::string> keys;
        for (int c = 0; c < 4000; c++) {
            keys.push_back(skey(c));
        }
        auto set = ctr::build(snp, Set<Varchar>(), ctr_id(2), keys);
        std::vector<std::string> joined;
        for (const auto& f: frames_of<Set<Varchar>>(set, Frame<Set<Varchar>>::request_all())) {
            f.template column<"key">().visit([&](const auto& col) {
                for (auto k: col) {
                    joined.emplace_back(k);
                }
            });
        }
        CHECK(joined == keys);

        std::vector<uint8_t> bytes;
        for (int c = 0; c < 100000; c++) {
            bytes.push_back(static_cast<uint8_t>(c * 7));
        }
        auto vec = ctr::build(snp, Vector<UTinyInt>(), ctr_id(3), bytes);
        std::vector<uint8_t> vjoined;
        for (const auto& f: frames_of<Vector<UTinyInt>>(vec, Frame<Vector<UTinyInt>>::request_all())) {
            const auto values = f.template column<"value">();
            static_assert(rng::contiguous_range<decltype(values)>);
            vjoined.insert(vjoined.end(), values.begin(), values.end());
        }
        CHECK(vjoined == bytes);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("container frames: a multimap's, runs across leaves", "[ctr-frame]")
{
    using MMap = Multimap<Varchar, Varchar>;
    using Model = std::map<std::string, std::vector<std::string>>;
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        Model model;
        for (int c = 0; c < 1500; c++) {
            auto& run = model[skey(2 * c)];
            const int n = c == 100 ? 6000 : c == 700 ? 20000 : c % 7;
            for (int v = 0; v < n; v++) {
                run.push_back(fmt::format("v{}-{}", c, v));
            }
        }
        auto mm = ctr::build(snp, MMap(), ctr_id(4), model);

        using F = Frame<MMap>;
        const auto frames = frames_of<MMap>(mm, F::request_all() | F::request_tails<"values">());
        std::vector<std::pair<std::string, std::vector<std::string>>> joined;
        size_t keyless = 0;
        uint64_t key_prefix = 0;
        for (const auto& f: frames) {
            const auto keys = f.template column<"key">();
            const auto values = f.template column<"value">();
            const auto runs = f.template runs<"values">();

            // The laws of runs, on a container's leaves.
            REQUIRE(runs.size() == keys.size() + 1);
            CHECK(rng::is_sorted(runs));
            CHECK(runs.back() == values.size());
            CHECK(f.template stream<"keys">().prefix == key_prefix);
            key_prefix += keys.size();
            keyless += keys.empty();

            for (uint32_t c = 0; c < runs[0]; c++) {
                REQUIRE(!joined.empty());
                joined.back().second.emplace_back(values[c]);
            }
            for (size_t k = 0; k < keys.size(); k++) {
                std::vector<std::string> run;
                for (uint32_t c = runs[k]; c < runs[k + 1]; c++) {
                    run.emplace_back(values[c]);
                }
                joined.emplace_back(std::string(keys[k]), std::move(run));
            }

            // The tail: the last key's run after the leaf.
            if (!keys.empty()) {
                const auto& last = model.at(std::string(keys[keys.size() - 1]));
                CHECK(runs.back() - runs[runs.size() - 2] + f.template tail<"values">() == last.size());
            }
        }
        CHECK(keyless > 0);     // the long runs fill leaves of no keys
        CHECK(joined == std::vector<std::pair<std::string, std::vector<std::string>>>(model.begin(), model.end()));
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("container frames: a multimap of numbers", "[ctr-frame]")
{
    using NMap = Multimap<UBigInt, UBigInt>;
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        std::map<uint64_t, std::vector<uint64_t>> model;
        for (uint64_t c = 0; c < 3000; c++) {
            auto& run = model[c * 3];
            for (uint64_t v = 0; v < (c % 11 == 3 ? 900 : c % 3); v++) {
                run.push_back(c * 100000 + v);
            }
        }
        auto mm = ctr::build(snp, NMap(), ctr_id(5), model);

        std::map<uint64_t, std::vector<uint64_t>> joined;
        uint64_t last = 0;
        for (const auto& f: frames_of<NMap>(mm, Frame<NMap>::request_all())) {
            const auto keys = f.template column<"key">();
            const auto values = f.template column<"value">();
            const auto runs = f.template runs<"values">();
            joined[last].insert(joined[last].end(), values.begin(), values.begin() + runs[0]);
            for (size_t k = 0; k < keys.size(); k++) {
                last = keys[k];
                joined[last].assign(values.begin() + runs[k], values.begin() + runs[k + 1]);
            }
        }
        CHECK(joined == model);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
