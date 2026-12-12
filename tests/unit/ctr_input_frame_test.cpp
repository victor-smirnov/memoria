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

// Input frames (docs/ctr-api-design.md, section 11, F5.3), against a model of
// the structure (a symbol per entry: 0 a key, 1 a value). The laws:
// column<"name">() is the buffer of the schema's column; append_runs(offsets)
// is, for each parent, its symbol, then offsets[i + 1] - offsets[i] of the
// child's; append_head(n) is n of the child's; append_structure(s) is s's
// symbols, of a frame's structure and of any slice of it.

#include <memoria/api/common/ctr_compose.hpp>
#include <memoria/api/common/input_frame.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <map>
#include <random>
#include <vector>

using namespace memoria;
namespace rng = std::ranges;

namespace {

using P = CoreApiProfile;
using IMMap = ICtrApi<Multimap<UBigInt, UBigInt>, P>;
using IMap = ICtrApi<Map<BigInt, BigInt>, P>;
using ISet = ICtrApi<Set<BigInt>, P>;

ApiProfileCtrID<P> ctr_id(uint64_t n) {
    UID256 id(n, 5, 5, 5);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

template <typename Buffer>
std::vector<size_t> symbols_of(const Buffer& b)
{
    std::vector<size_t> out;
    for (uint64_t c = 0; c < b.symbols().size(); c++) {
        out.push_back(b.symbols().symbol(c));
    }
    return out;
}

}

TEST_CASE("input frames: columns are the buffer's", "[ctr-input-frame]")
{
    typename IMMap::CtrInputBuffer mb;
    ctr::InputFrame<IMMap> mi(mb);
    CHECK(&mi.column<"key">() == &mb.keys());
    CHECK(&mi.column<"value">() == &mb.values());

    typename IMap::CtrInputBuffer pb;
    ctr::InputFrame<IMap> pi(pb);
    CHECK(&pi.column<"key">() == &pb.template get<0, 1>());
    CHECK(&pi.column<"value">() == &pb.template get<0, 2>());

    typename ISet::CtrInputBuffer sb;
    ctr::InputFrame<ISet> si(sb);
    CHECK(&si.column_at<0>() == &sb);
}

TEST_CASE("input frames: append_runs and append_head against the model", "[ctr-input-frame]")
{
    std::mt19937_64 rng(5);
    std::geometric_distribution<uint32_t> geo(0.4);

    for (int round = 0; round < 20; round++) {
        typename IMMap::CtrInputBuffer b;
        ctr::InputFrame<IMMap> in(b);
        std::vector<size_t> model;

        const uint32_t head = round % 3 == 0 ? 0 : geo(rng);
        in.append_head<"values">(head);
        model.insert(model.end(), head, 1);

        std::vector<uint32_t> offsets{7};      // offsets need not start at 0
        for (int c = 0; c < 50 + round * 10; c++) {
            const uint32_t n = c % 11 == 0 ? 300 : geo(rng);
            offsets.push_back(offsets.back() + n);
            model.push_back(0);
            model.insert(model.end(), n, 1);
        }
        in.append_runs<"values">(offsets);
        CHECK(symbols_of(b) == model);
        CHECK(b.symbols().check().has_value());
    }
}

TEST_CASE("input frames: append_structure of a frame and of its slices", "[ctr-input-frame]")
{
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        std::mt19937_64 rng(6);
        std::geometric_distribution<uint64_t> geo(0.3);

        std::map<uint64_t, std::vector<uint64_t>> m;
        for (uint64_t k = 0; k < 3000; k++) {
            auto& run = m[k * 2];
            const uint64_t n = k == 1000 ? 2000 : geo(rng);
            for (uint64_t v = 0; v < n; v++) {
                run.push_back(v);
            }
        }
        auto mm = ctr::build(snp, Multimap<UBigInt, UBigInt>(), ctr_id(1), m);

        int frames = 0;
        for (auto cur = ctr::cursor(mm); cur && frames < 6; cur.next_chunk(), frames++) {
            const auto& f = *cur.frame();
            const auto s = f.structure();
            std::vector<size_t> all;
            for (uint64_t c = 0; c < s.size(); c++) {
                all.push_back(s[c]);
            }

            typename IMMap::CtrInputBuffer whole;
            ctr::InputFrame<IMMap>(whole).append_structure(s);
            CHECK(symbols_of(whole) == all);

            for (int t = 0; t < 30; t++) {
                uint64_t from = rng() % (s.size() + 1);
                uint64_t to = rng() % (s.size() + 1);
                if (from > to) {
                    std::swap(from, to);
                }
                typename IMMap::CtrInputBuffer part;
                ctr::InputFrame<IMMap> in(part);
                // Slices in a row: each one's runs merge with the one's before.
                in.append_structure(s.subspan(0, from));
                in.append_structure(s.subspan(from, to - from));
                in.append_structure(s.subspan(to));
                CHECK(symbols_of(part) == all);
                CHECK(part.symbols().check().has_value());
            }
        }
        CHECK(frames > 0);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
