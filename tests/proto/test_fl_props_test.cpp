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

// A container's properties and references (bt_cr_base.hpp,
// bt_cw_base.hpp): two packed maps in the root's allocator. A set that does
// not fit the root doubles its block (ctr_upsize_node_2x(),
// ctr_resize_block(): a new node of twice the size, the data copied, the
// parent's child ID or the root ID changed); a removal shrinks a block
// above 8 KiB back to what it uses (ctr_downsize_node()). The calls go
// through the container's API, CtrReferenceable.

#include "test_fl_support.hpp"

#include <map>

using namespace memoria;
using namespace memoria::proto;
using namespace memoria::proto::test;

namespace {

CtrID ref_id(uint64_t n) {
    CtrID id(n, n + 1, n + 2, n + 3);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

std::map<std::string, std::string> properties(Fl& f)
{
    std::map<std::string, std::string> out;
    f.api().for_each_ctr_property([&](U8StringView k, U8StringView v) {
        out[std::string(k)] = std::string(v);
    });
    CHECK(out.size() == f.api().ctr_properties());
    return out;
}

std::map<std::string, CtrID> references(Fl& f)
{
    std::map<std::string, CtrID> out;
    f.api().for_each_ctr_reference([&](U8StringView k, const CtrID& v) {
        out[std::string(k)] = v;
    });
    CHECK(out.size() == f.api().ctr_references());
    return out;
}

size_t root_bytes(Fl& f) {
    return f.api().root_block()->size_bytes();
}

}

TEST_CASE("props: set, get, replace, remove a property", "[proto][props]")
{
    Fl f;
    f.append(make_elems(100));
    CHECK(f.api().ctr_properties() == 0);
    CHECK(!f.api().get_ctr_property("a"));

    f.api().set_ctr_property("a", "1");
    f.api().set_ctr_property("b", "two");
    REQUIRE(f.api().get_ctr_property("a"));
    CHECK(f.api().get_ctr_property("a").value() == "1");
    CHECK(properties(f) == std::map<std::string, std::string>{{"a", "1"}, {"b", "two"}});

    f.api().set_ctr_property("a", "one");
    CHECK(f.api().get_ctr_property("a").value() == "one");
    CHECK(f.api().ctr_properties() == 2);

    f.api().remove_ctr_property("a");
    CHECK(!f.api().get_ctr_property("a"));
    CHECK(properties(f) == std::map<std::string, std::string>{{"b", "two"}});
    f.verify();
}

TEST_CASE("props: set_ctr_properties sets each", "[proto][props]")
{
    Fl f;
    f.api().set_ctr_properties({{"x", "1"}, {"y", "2"}, {"z", "3"}});
    CHECK(properties(f) == std::map<std::string, std::string>{{"x", "1"}, {"y", "2"}, {"z", "3"}});
}

TEST_CASE("props: references: set, get, remove, set many", "[proto][props]")
{
    Fl f;
    f.grow(2);
    CHECK(f.api().ctr_references() == 0);
    f.api().set_ctr_reference("r1", ref_id(10));
    f.api().set_ctr_references({{"r2", ref_id(20)}, {"r3", ref_id(30)}});
    REQUIRE(f.api().get_ctr_reference("r2"));
    CHECK(f.api().get_ctr_reference("r2").value() == ref_id(20));
    CHECK(references(f).size() == 3);
    f.api().remove_ctr_reference("r2");
    CHECK(!f.api().get_ctr_reference("r2"));
    CHECK(references(f) == std::map<std::string, CtrID>{{"r1", ref_id(10)}, {"r3", ref_id(30)}});
    f.verify();
}

TEST_CASE("props: properties that do not fit a root leaf double it, removals shrink it", "[proto][props]")
{
    Fl f;
    f.append(make_elems(30));
    REQUIRE(f.height() == 1);
    const size_t before = root_bytes(f);

    const std::string value(500, 'v');
    for (int c = 0; c < 60; c++) {
        f.api().set_ctr_property("key" + std::to_string(c), value);
    }
    CHECK(root_bytes(f) > 8192);
    CHECK(f.api().ctr_properties() == 60);
    f.verify();

    for (int c = 0; c < 60; c++) {
        f.api().remove_ctr_property("key" + std::to_string(c));
    }
    CHECK(root_bytes(f) < 16384);
    CHECK(root_bytes(f) >= before);
    CHECK(f.api().ctr_properties() == 0);
    f.verify();
    // The tree works on.
    f.insert(10, make_elems(3000, "kns", 1u << 20));
    f.verify();
}

TEST_CASE("props: properties that do not fit a root branch double it", "[proto][props]")
{
    // ctr_resize_block() of a root branch: the new root's ID is the
    // container's root, its children the same.
    Fl f;
    f.grow(3);
    for (int c = 0; c < 40; c++) {
        f.api().set_ctr_property("key" + std::to_string(c), std::string(400, 'a' + c % 26));
    }
    CHECK(root_bytes(f) > 8192);
    f.verify();
    for (int c = 0; c < 40; c += 2) {
        f.api().remove_ctr_property("key" + std::to_string(c));
    }
    f.verify();
    CHECK(f.api().ctr_properties() == 20);
    f.remove_range(f.size() / 3, f.size() / 2);
    f.insert(5, make_elems(5000, "kns", 1u << 22));
    f.verify();
    CHECK(f.api().get_ctr_property("key1").value().to_std_string() == std::string(400, 'b'));
}

TEST_CASE("props: references that do not fit the root double it, removals shrink it", "[proto][props]")
{
    Fl f;
    f.grow(2);
    for (uint64_t c = 0; c < 400; c++) {
        f.api().set_ctr_reference("reference-number-" + std::to_string(c), ref_id(c * 4));
    }
    CHECK(root_bytes(f) > 8192);
    CHECK(references(f).size() == 400);
    for (uint64_t c = 0; c < 400; c++) {
        f.api().remove_ctr_reference("reference-number-" + std::to_string(c));
    }
    CHECK(f.api().ctr_references() == 0);
    f.verify();
}

TEST_CASE("props: a root that grows and shrinks keeps the tree's growth working", "[proto][props]")
{
    // The root keeps its size when the tree grows a new root above it? The
    // new root is made of the container's node size; the properties move
    // with the root metadata.
    Fl f;
    f.append(make_elems(30));
    for (int c = 0; c < 30; c++) {
        f.api().set_ctr_property("p" + std::to_string(c), std::string(300, 'p'));
    }
    f.grow(3);
    f.verify();
    CHECK(f.api().ctr_properties() == 30);
    CHECK(f.api().get_ctr_property("p7").value().to_std_string() == std::string(300, 'p'));
    f.remove_range(1, f.size() - 1);
    f.verify();
    CHECK(f.api().ctr_properties() == 30);
}

TEST_CASE("props: properties of a committed snapshot stay when a branch changes them", "[proto][props][cow]")
{
    Fl f;
    f.grow(2);
    f.api().set_ctr_property("v", "old");
    auto committed = f.snapshot();
    f.commit_and_branch();
    f.api().set_ctr_property("v", "new");
    f.api().set_ctr_property("w", std::string(9000, 'w'));
    f.verify();

    std::vector<Fl::RefPtr> keep;
    auto& old = f.ctr_in(committed, keep);
    CHECK(old.get_ctr_property("v").value() == "old");
    CHECK(!old.get_ctr_property("w"));
    CHECK(f.api().get_ctr_property("v").value() == "new");
}

TEST_CASE("props: the node size: get_new_block_size", "[proto][props]")
{
    Fl f(2048);
    CHECK(f.api().get_new_block_size() == 2048);
    Fl g(0);
    CHECK(g.api().get_new_block_size() > 0);
}
