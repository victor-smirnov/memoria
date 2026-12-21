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

// A batch insert returns an iterator after the inserted entries: into the
// leaf it started in, into new leaves (that one parent takes, or not), and
// with a producer whose last call adds nothing.

#include <memoria/api/set/set_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <string>
#include <vector>

using namespace memoria;

namespace {

using SetT = Set<Varchar>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

}

TEST_CASE("batch insert: the iterator ends after the inserted entries", "[batch-insert]")
{
    auto store = create_memory_store();

    uint64_t id = 1;
    for (size_t n: {1ul, 40ul, 600ul, 5000ul}) {
        for (bool empty_last_call: {false, true}) {
            INFO("n " << n << ", an empty last call " << empty_last_call);

            (void)(store->write([&](auto& snp) {
                auto set = create(snp, SetT(), ctr_id(id++));
                for (int c = 0; c < 1000; c++) {
                    set->upsert(fmt::format("a{:05}", 2 * c));
                }

                // Keys of the gap before a01000 (key number 500), in two calls; the
                // insertion point is a key that is not there.
                auto producer = [&, calls = 0](auto& input) mutable {
                    calls++;
                    if (calls == 1) {
                        for (size_t c = 0; c < n; c++) {
                            input.append(fmt::format("a00999{:05}", c));
                        }
                        return !empty_last_call;
                    }
                    return true;
                };

                auto ii = set->insert(std::string("a00999z"), producer);
                CHECK(set->size() == 1000 + n);
                CHECK(ii->entry_offset() == 500 + n);
                CHECK(ii->current_key() == "a01000");

                // At the end: keys after the set's (a keyed batch keeps the order).
                auto tail = [&, calls = 0](auto& input) mutable {
                    calls++;
                    if (calls == 1) {
                        for (size_t c = 0; c < n; c++) {
                            input.append(fmt::format("b{:05}", c));
                        }
                        return !empty_last_call;
                    }
                    return true;
                };
                auto jj = set->append(tail);
                CHECK(set->size() == 1000 + 2 * n);
                CHECK(jj->entry_offset() == 1000 + 2 * n);
                snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
            }));
        }
    }
}
