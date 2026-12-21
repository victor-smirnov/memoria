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

// TestFL is created in a store and changed through the prototype's own
// operations, with no container API between.

#include "test_fl.hpp"

#include <memoria/api/store/memory_store_api.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::proto;

namespace {

using CtrID = ApiProfileCtrID<CoreApiProfile>;

CtrID ctr_id(uint64_t n) {
    UID256 id(n, n, n, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

void check_ctr(TestFLWrite<CowProfile>& ctr)
{
    std::vector<std::string> problems;
    ctr.check([&](CheckSeverity, const U8String& msg) {
        problems.push_back(msg.to_std_string());
    });
    std::string all;
    for (auto& p: problems) {
        all += p + "\n";
    }
    INFO(all);
    CHECK(problems.empty());
}

}

TEST_CASE("TestFL: created in a store, a batch inserted by structure position", "[proto][test-fl]")
{
    init_test_fl();

    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        auto ref = snp.create(make_datatype_signature<TestFL>(), ctr_id(1));
        auto* ctr = dynamic_cast<TestFLWrite<CowProfile>*>(ref.get());
        REQUIRE(ctr != nullptr);

        // n groups of a key, two numbers and a string.
        const size_t n = 2000;
        ctr->ctr_mutate([&]() -> Expected<void> {
            LOGOS_TRY_VOID(ctr->ctr_insert_ss(0, [&](TestFLInput& input) {
                for (size_t c = 0; c < n; c++) {
                    input.symbols().append_run(KeysStream, 1);
                    input.keys().append(c * 2);
                    input.symbols().append_run(NumbersStream, 2);
                    input.numbers().append(c);
                    input.numbers().append(1);
                    input.symbols().append_run(StringsStream, 1);
                    input.strings().append(fmt::format("s{}", c));
                }
                return true;
            }));
            return {};
        });

        auto sizes = value_or_throw(ctr->ctr_sizes());
        CHECK(sizes[KeysStream] == n);
        CHECK(sizes[NumbersStream] == 2 * n);
        CHECK(sizes[StringsStream] == n);
        CHECK(ctr->ss_size() == 4 * n);

        // The iterator at a structure position has the positions of every
        // stream before it.
        for (size_t g: {size_t{0}, size_t{1}, n / 2, n - 1}) {
            auto ii = value_or_throw(ctr->ctr_seek_ss(4 * g + 1));
            CHECK(ii->entry_offset() == 4 * g + 1);
            CHECK(ii->iter_global_position(KeysStream) == g + 1);
            CHECK(ii->iter_global_position(NumbersStream) == 2 * g);
            CHECK(ii->iter_global_position(StringsStream) == g);
        }

        check_ctr(*ctr);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}

TEST_CASE("TestFL: a failing producer leaves the container as it was, whatever streams the batch has", "[proto][test-fl]")
{
    init_test_fl();

    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {

        auto ref = snp.create(make_datatype_signature<TestFL>(), ctr_id(2));
        auto* ctr = dynamic_cast<TestFLWrite<CowProfile>*>(ref.get());
        REQUIRE(ctr != nullptr);

        const size_t n = 500;
        ctr->ctr_mutate([&]() -> Expected<void> {
            LOGOS_TRY_VOID(ctr->ctr_insert_ss(0, [&](TestFLInput& input) {
                for (size_t c = 0; c < n; c++) {
                    input.symbols().append_run(KeysStream, 1);
                    input.keys().append(c * 2);
                    input.symbols().append_run(NumbersStream, 1);
                    input.numbers().append(c);
                }
                return true;
            }));
            return {};
        });

        auto before = value_or_throw(ctr->ctr_sizes());

        // Numbers and strings, no keys, inside a group; the third call fails.
        size_t calls = 0;
        auto producer = [&](TestFLInput& input) -> bool {
            if (++calls == 3) {
                throw std::runtime_error("the producer fails");
            }
            for (size_t c = 0; c < 300; c++) {
                input.symbols().append_run(NumbersStream, 1);
                input.numbers().append(7);
                input.symbols().append_run(StringsStream, 1);
                input.strings().append("x");
            }
            return false;
        };

        CHECK_THROWS_AS(ctr->ctr_mutate([&]() -> Expected<void> {
            LOGOS_TRY_VOID(ctr->ctr_insert_ss(2 * 100 + 1, producer));
            return {};
        }), std::runtime_error);

        auto after = value_or_throw(ctr->ctr_sizes());
        for (size_t s = 0; s < 4; s++) {
            INFO("stream " << s);
            CHECK(after[s] == before[s]);
        }
        check_ctr(*ctr);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
