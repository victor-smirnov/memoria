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

// TestFLV: TestFL with Varchar keys (test_fl.hpp). A branch holds the
// largest key of each child, a value of variable length: a change of a
// leaf's last key changes the entry of the leaf in its parent and may make
// it longer, and a full branch then splits to take it
// (bt_c_branch_variable.hpp, ctr_update_branch_nodes()); the path above
// follows the half that holds the child (ctr_update_path()).

#include "test_fl_support.hpp"

using namespace memoria;
using namespace memoria::proto;
using namespace memoria::proto::test;

namespace {

size_t keys_in(const Model& m) {
    return static_cast<size_t>(std::count_if(m.begin(), m.end(), [](const Elem& e) { return e.stream == K; }));
}

}

TEST_CASE("flv: keys keep their order and their lengths differ", "[proto][flv]")
{
    CHECK(key_text(1) < key_text(2));
    CHECK(key_text(uint64_t{5} << 40) < key_text(uint64_t{6} << 40));
    CHECK(key_text(uint64_t{5} << 40).size() + 1 == key_text(uint64_t{6} << 40).size());
    CHECK(key_of_text(key_text(123456789)) == 123456789);
}

TEST_CASE("flv: grown to three and four levels by appends", "[proto][flv]")
{
    for (int32_t block: {1024, 512}) {
        FlV f(block);
        f.grow(block == 512 ? 4 : 3, "kkn");
        INFO("block " << block << ", height " << f.height());
        f.verify();
        CHECK(keys_in(f.model()) > 0);
    }
}

TEST_CASE("flv: appends of keys only, a branch entry grows with each", "[proto][flv]")
{
    // Every append makes the last leaf's largest key longer (key_text()),
    // so its entry in the parent, up to the root.
    FlV f(512);
    for (size_t c = 0; c < 400; c++) {
        f.append(make_elems(7, "k"));
        if (c % 50 == 49) {
            f.verify();
        }
    }
    f.verify();
    CHECK(f.height() >= 3);
}

TEST_CASE("flv: inserts at the ends of middle leaves change their entries", "[proto][flv]")
{
    FlV f(512);
    f.grow(3, "kkns", 0, 300);
    std::mt19937_64 rng(11);
    for (size_t round = 0; round < 120; round++) {
        auto starts = f.leaf_starts();
        const size_t l = rng() % (starts.size() - 2);
        // The end of leaf l: its last key gets a successor there.
        f.insert(starts[l + 1], make_elems(1 + rng() % 5, "k"));
        if (round % 20 == 19) {
            f.verify();
        }
    }
    f.verify();
}

TEST_CASE("flv: removals of leaves' last keys", "[proto][flv]")
{
    FlV f(512);
    f.grow(3, "kn", 0, 300);
    std::mt19937_64 rng(12);
    for (size_t round = 0; round < 80 && f.size() > 100; round++) {
        auto starts = f.leaf_starts();
        const size_t l = rng() % (starts.size() - 1);
        const size_t end = starts[l + 1];
        const size_t from = end - std::min<size_t>(end - starts[l], 1 + rng() % 4);
        f.remove(from, end);
        if (round % 20 == 19) {
            f.verify();
        }
    }
    f.verify();
}

TEST_CASE("flv: random inserts and removals against the model", "[proto][flv]")
{
    for (uint64_t seed: {21u, 22u, 23u}) {
        FlV f(512);
        f.grow(2, "kns");
        std::mt19937_64 rng(seed);
        for (size_t round = 0; round < 150; round++) {
            const size_t pos = f.size() ? rng() % (f.size() + 1) : 0;
            if (rng() % 3 || f.size() < 200) {
                f.insert(pos, make_elems(1 + rng() % 60, (rng() & 1) ? "k" : "kns", round * 100));
            }
            else {
                const size_t to = std::min(f.size(), pos + 1 + rng() % 80);
                f.remove(std::min(pos, to), to);
            }
            if (round % 30 == 29) {
                INFO("seed " << seed << ", round " << round);
                f.verify();
            }
        }
        f.verify();
    }
}

TEST_CASE("flv: committed, branched and changed: copies of the paths", "[proto][flv]")
{
    FlV f(512);
    f.grow(3, "kkn");
    f.commit_and_branch();
    auto starts = f.leaf_starts();
    for (size_t l = 0; l + 1 < starts.size(); l += 3) {
        f.insert(f.leaf_starts()[l + 1], make_elems(3, "k"));
    }
    f.verify();
}
