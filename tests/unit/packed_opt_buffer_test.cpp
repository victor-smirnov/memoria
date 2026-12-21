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

// Inserts of many rows into an optional buffer (PackedDataTypeOptBuffer), as
// a branch node's insert_entries() makes them, against a model: rows set and
// empty mixed, at the start, in the middle and at the end. The law: after
// insert(at, rows), row i is the model's row i.

#include <memoria/core/packed/tools/packed_struct_ptrs.hpp>
#include <memoria/core/packed/datatype_buffer/packed_datatype_opt_buffer.hpp>
#include <memoria/core/datatypes/datatypes.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <random>
#include <vector>

using namespace memoria;

TEST_CASE("optional buffers: inserts of many rows against the model", "[packed][opt-buffer]")
{
    using Opt = PackedDataTypeOptBufferT<BigInt, true, 1, DTOrdering::MAX>;
    std::mt19937_64 rng(21);

    for (int round = 0; round < 10; round++) {
        auto holder = PkdStructHolder<Opt>::make_empty_unique(256 * 1024);
        auto so = holder->get_so();
        std::vector<Optional<int64_t>> model;

        for (int step = 0; step < 60; step++) {
            const size_t n = 1 + rng() % 24;
            const int where = static_cast<int>(rng() % 3);
            const size_t at = where == 0 ? 0 : where == 1 ? model.size() : rng() % (model.size() + 1);

            // All set, all empty, or mixed.
            const int kind = static_cast<int>(rng() % 4);
            std::vector<Optional<int64_t>> rows;
            for (size_t r = 0; r < n; r++) {
                const bool set = kind == 0 ? true : kind == 1 ? false : rng() % 3 != 0;
                rows.push_back(set ? Optional<int64_t>{static_cast<int64_t>(rng() % 1000000)} : Optional<int64_t>{});
            }

            auto state = so.make_update_state();
            auto row = [&](size_t, size_t r) -> const auto& { return rows[r]; };
            REQUIRE(is_success(so.prepare_insert(at, n, state.first, row)));
            so.commit_insert(at, n, state.first, row);
            model.insert(model.begin() + static_cast<ptrdiff_t>(at), rows.begin(), rows.end());

            REQUIRE(so.size() == model.size());
            for (size_t i = 0; i < model.size(); i++) {
                INFO("round " << round << ", step " << step << ", row " << i);
                auto v = so.access(0, i);
                REQUIRE(v.has_value() == model[i].has_value());
                if (v) {
                    CHECK(static_cast<int64_t>(*v) == *model[i]);
                }
            }
        }
    }
}
