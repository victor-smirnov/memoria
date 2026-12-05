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

// Sums and searches of PackedDataTypeBuffer, at the boundaries the upstream
// defects catalogued by the Logos port (stdlib/mem/bt/pkd/pdtbuf.logos) live
// at: #24 (sums of non-SUM buffers were suffixes) and #27 (a zero demand in
// the from-start and backward searches answered outside their range).

#include <memoria/core/packed/tools/packed_struct_ptrs.hpp>
#include <memoria/core/packed/datatype_buffer/packed_datatype_buffer.hpp>
#include <memoria/core/datatypes/datatypes.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <vector>

using namespace memoria;

namespace {

using BigIntSum = PackedDataTypeBufferT<BigInt, true, 1, DTOrdering::SUM>;
using BigIntMax = PackedDataTypeBufferT<BigInt, true, 1, DTOrdering::MAX>;

template <typename Buf>
std::unique_ptr<PkdStructHolder<Buf>> make_buffer(const std::vector<int64_t>& values)
{
    auto holder = PkdStructHolder<Buf>::make_empty_unique(64 * 1024);
    auto so = holder->get_so();
    for (size_t c = 0; c < values.size(); c++) {
        auto state = so.make_update_state();
        REQUIRE(is_success(so.prepare_insert(c, 1, state.first, [&](size_t, size_t) -> const auto& { return values[c]; })));
        so.commit_insert(c, 1, state.first, [&](size_t, size_t) -> const auto& { return values[c]; });
    }
    return holder;
}

}

TEST_CASE("pdtbuf: sums of a MAX buffer are prefix sums (#24)", "[packed][pdtbuf-sum]") {
    auto buf = make_buffer<BigIntMax>({1, 2, 3, 4, 5});
    auto so = buf->get_so();

    CHECK(so.sum(0, 0) == 0);
    CHECK(so.sum(0, 2) == 3);
    CHECK(so.sum(0) == 15);
    CHECK(so.sum(0, 1, 4) == 9);
}

TEST_CASE("pdtbuf: a zero demand from `start` is met at `start` (#27)", "[packed][pdtbuf-sum]") {
    // Leading zero rows: the prefix plateau at 0 spans rows 0..2.
    SECTION("small, no index") {
        auto buf = make_buffer<BigIntSum>({0, 0, 5, 7});
        auto so = buf->get_so();

        auto r = so.findGEForward(0, 2, 0);
        CHECK(r.local_pos() == 2);
        CHECK(r.prefix() == 0);

        auto r2 = so.findGEForward(0, 2, 5);
        CHECK(r2.local_pos() == 2);
        CHECK(r2.prefix() == 0);

        auto r3 = so.findGTForward(0, 2, 5);
        CHECK(r3.local_pos() == 3);
        CHECK(r3.prefix() == 5);

        auto b = so.findGEBackward(0, 1, 0);
        CHECK(b.local_pos() == 1);
        CHECK(b.prefix() == 0);
    }

    SECTION("indexed") {
        std::vector<int64_t> values(100, 0);
        values[70] = 3;
        values[90] = 4;
        auto buf = make_buffer<BigIntSum>(values);
        auto so = buf->get_so();
        REQUIRE(buf->get_ptr()->has_index());

        auto r = so.findGEForward(0, 40, 0);
        CHECK(r.local_pos() == 40);
        CHECK(r.prefix() == 0);

        auto r2 = so.findGEForward(0, 40, 3);
        CHECK(r2.local_pos() == 70);

        auto b = so.findGEBackward(0, 60, 0);
        CHECK(b.local_pos() == 60);
        CHECK(b.prefix() == 0);

        auto b2 = so.findGEBackward(0, 95, 4);
        CHECK(b2.local_pos() == 90);
        CHECK(b2.prefix() == 0);
    }
}
