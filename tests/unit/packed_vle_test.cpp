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

// Variable-length dimensions of PackedDataTypeBuffer: offsets in bytes, atoms
// wider than a byte (WritDoc, 8 bytes), and multi-row updates (upstream
// defect #28: the boundaries between updated rows were not moved).

#include <memoria/core/packed/tools/packed_struct_ptrs.hpp>
#include <memoria/core/packed/datatype_buffer/packed_datatype_buffer.hpp>
#include <memoria/core/datatypes/datatypes.hpp>
#include <memoria/core/datatypes/writ_doc_dt.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace memoria;

namespace {

using VarcharMax = PackedDataTypeBufferT<Varchar, true, 1, DTOrdering::MAX>;
using WritDocBuf = PackedDataTypeBufferT<WritDoc, false, 1, DTOrdering::UNORDERED>;

template <typename Buf, typename View>
std::unique_ptr<PkdStructHolder<Buf>> make_buffer(const std::vector<View>& values)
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

template <typename Holder, typename View>
void update(Holder& holder, size_t at, const std::vector<View>& values)
{
    auto so = holder->get_so();
    auto state = so.make_update_state();
    REQUIRE(is_success(so.prepare_update(at, values.size(), state.first, [&](size_t, size_t row) -> const auto& { return values[row]; })));
    so.commit_update(at, values.size(), state.first, [&](size_t, size_t row) -> const auto& { return values[row]; });
}

template <typename Holder>
std::vector<std::string> strings(Holder& holder)
{
    auto so = holder->get_so();
    std::vector<std::string> out;
    for (size_t c = 0; c < so.size(); c++) {
        out.emplace_back(so.access(0, c));
    }
    return out;
}

std::vector<U8StringView> views(const std::vector<std::string>& ss)
{
    std::vector<U8StringView> out;
    for (const auto& s : ss) {
        out.emplace_back(s);
    }
    return out;
}

}

TEST_CASE("VLE: a multi-row update moves the boundaries between its rows", "[packed][vle]") {
    std::vector<std::string> init{"aaa", "bbbb", "ccccc", "dd", "e"};
    auto buf = make_buffer<VarcharMax>(views(init));

    SECTION("same total length") {
        std::vector<std::string> upd{"bbbb", "aaa"};
        update(buf, 0, views(upd));
        CHECK(strings(buf) == std::vector<std::string>{"bbbb", "aaa", "ccccc", "dd", "e"});
    }
    SECTION("longer") {
        std::vector<std::string> upd{"x", "yyyyyyyy", "zz"};
        update(buf, 1, views(upd));
        CHECK(strings(buf) == std::vector<std::string>{"aaa", "x", "yyyyyyyy", "zz", "e"});
    }
    SECTION("shorter") {
        std::vector<std::string> upd{"", "q", ""};
        update(buf, 2, views(upd));
        CHECK(strings(buf) == std::vector<std::string>{"aaa", "bbbb", "", "q", ""});
    }

    auto ptr = buf->get_ptr();
    REQUIRE(ptr->validate(ptr->block_size()));
}

TEST_CASE("VLE: values of 8-byte atoms, offsets in bytes", "[packed][vle]") {
    std::vector<std::vector<uint64_t>> words{{1}, {2, 3, 4}, {}, {5, 6}, {7, 8, 9, 10}};
    std::vector<WritDocView> init;
    for (auto& w : words) {
        init.emplace_back(w.data(), w.size());
    }

    auto buf = make_buffer<WritDocBuf>(init);
    auto check = [&](const std::vector<std::vector<uint64_t>>& expected) {
        auto so = buf->get_so();
        REQUIRE(so.size() == expected.size());
        for (size_t c = 0; c < expected.size(); c++) {
            auto v = so.access(0, c);
            CHECK(std::vector<uint64_t>(v.data(), v.data() + v.size()) == expected[c]);
        }
        auto ptr = buf->get_ptr();
        REQUIRE(ptr->validate(ptr->block_size()));
    };

    check(words);

    std::vector<uint64_t> w1{11, 12, 13, 14, 15}, w2{16};
    std::vector<WritDocView> upd{WritDocView(w1.data(), w1.size()), WritDocView(w2.data(), w2.size())};
    update(buf, 1, upd);
    check({{1}, {11, 12, 13, 14, 15}, {16}, {5, 6}, {7, 8, 9, 10}});

    auto so = buf->get_so();
    auto state = so.make_update_state();
    REQUIRE(is_success(so.prepare_remove(1, 3, state.first)));
    so.commit_remove(1, 3, state.first);
    check({{1}, {5, 6}, {7, 8, 9, 10}});
}
