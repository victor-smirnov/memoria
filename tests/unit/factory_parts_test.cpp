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

// The third stage of the B-tree container factory, the selection of parts
// and its checks (memoria/prototypes/bt/factory/parts_plain.hpp), run at run
// time on the candidate rows the compiler read from the parts' annotations,
// and on those rows changed into the cases the compile-fail tests
// (tests/factory) give the compiler, with the same messages.

#include <memoria/containers/map/map_factory.hpp>
#include <memoria/containers/map/map_impl.hpp>
#include <memoria/containers/multimap/multimap_factory.hpp>
#include <memoria/containers/allocation_map/allocation_map_factory.hpp>

#include <memoria/core/strings/string.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>
#include <memoria/profiles/impl/no_cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::bt::factory;

namespace {

using MapCow    = Assembly<bt::Ctx<CowProfile, Map<BigInt, Varchar>>>;
using MapNoCow  = Assembly<bt::Ctx<NoCowProfile, Map<BigInt, BigInt>>>;
using MultimapA = Assembly<bt::Ctx<CowProfile, Multimap<BigInt, UTinyInt>>>;
using AlcMapCow = Assembly<bt::Ctx<CowProfile, AllocationMap>>;

std::vector<std::string> names(std::span<const PartIn> rows, const std::vector<int>& selected)
{
    std::vector<std::string> out;
    for (int i: selected) out.push_back(rows[i].name);
    return out;
}

bool has(const std::vector<std::string>& v, std::string_view s)
{
    for (auto& x: v) {
        if (x == s) return true;
    }
    return false;
}

int index_of(std::span<const PartIn> rows, std::string_view name)
{
    for (std::size_t i = 0; i < rows.size(); i++) {
        if (std::string_view(rows[i].name) == name) return static_cast<int>(i);
    }
    return -1;
}

}

TEST_CASE("factory: select_parts() at run time is the selection the compiler made", "[factory]")
{
    auto check = [](std::span<const PartIn> rows, const Selection& s, std::span<const int> read, std::span<const int> write) {
        auto r = select_parts(rows, bt::Access::read, s);
        auto w = select_parts(rows, bt::Access::write, s);
        CHECK(std::vector<int>(read.begin(), read.end()) == r);
        CHECK(std::vector<int>(write.begin(), write.end()) == w);
    };

    check(MapCow::rows, MapCow::selection, MapCow::read_selected, MapCow::write_selected);
    check(MapNoCow::rows, MapNoCow::selection, MapNoCow::read_selected, MapNoCow::write_selected);
    check(MultimapA::rows, MultimapA::selection, MultimapA::read_selected, MultimapA::write_selected);
}

TEST_CASE("factory: the parts of Map", "[factory]")
{
    // Map<BigInt, Varchar>: CoW, fixed branch structs, a variable leaf struct (the Varchar values).
    CHECK(MapCow::selection.cow);
    CHECK(MapCow::selection.branch == SizeKind::fixed);
    CHECK(MapCow::selection.leaf == SizeKind::variable);

    auto r = names(MapCow::rows, select_parts(MapCow::rows, bt::Access::read, MapCow::selection));
    auto w = names(MapCow::rows, select_parts(MapCow::rows, bt::Access::write, MapCow::selection));

    CHECK(r.front() == "memoria::bt::BasePart");
    CHECK(has(r, "memoria::bt::CoWOpsRPart"));
    CHECK(!has(w, "memoria::bt::NoCoWOpsWPart"));
    CHECK(!has(r, "memoria::bt::LeafFixedPart"));
    CHECK(has(r, "memoria::bt::FindPart"));
    CHECK(r.back() == "memoria::map::CtrRApiPart");

    CHECK(w.front() == "memoria::bt::BaseWPart");
    CHECK(has(w, "memoria::bt::CoWOpsWPart"));
    CHECK(has(w, "memoria::bt::InsertBatchFixedPart"));
    CHECK(has(w, "memoria::bt::BranchFixedPart"));
    CHECK(!has(w, "memoria::bt::BranchVariablePart"));
    CHECK(w.back() == "memoria::map::CtrWApiPart");

    // Map<BigInt, BigInt> for NoCowProfile: the non-CoW parts and fixed leaves.
    auto r2 = names(MapNoCow::rows, select_parts(MapNoCow::rows, bt::Access::read, MapNoCow::selection));
    auto w2 = names(MapNoCow::rows, select_parts(MapNoCow::rows, bt::Access::write, MapNoCow::selection));
    CHECK(!has(r2, "memoria::bt::CoWOpsRPart"));
    CHECK(has(w2, "memoria::bt::NoCoWOpsWPart"));
    CHECK(has(r2, "memoria::bt::LeafFixedPart"));
}

TEST_CASE("factory: an override replaces the part it derives from", "[factory]")
{
    // alcmap::LeafLayoutPart overrides bt::LeafLayoutPart.
    int bt_layout = index_of(AlcMapCow::rows, "memoria::bt::LeafLayoutPart");
    int alcmap_layout = index_of(AlcMapCow::rows, "memoria::alcmap::LeafLayoutPart");
    REQUIRE(bt_layout >= 0);
    REQUIRE(alcmap_layout >= 0);
    CHECK(AlcMapCow::rows[alcmap_layout].overrides == bt_layout);

    auto w = names(AlcMapCow::rows, select_parts(AlcMapCow::rows, bt::Access::write, AlcMapCow::selection));
    CHECK(has(w, "memoria::alcmap::LeafLayoutPart"));
    CHECK(!has(w, "memoria::bt::LeafLayoutPart"));
}

TEST_CASE("factory: the messages of the assembly checks", "[factory]")
{
    const std::string ctr = "memoria::Map<memoria::UBigInt, memoria::UBigInt>";

    // Two parts with one member (factory.errors.7).
    std::vector<PartIn> rows(MapCow::rows.begin(), MapCow::rows.end());
    rows.push_back(PartIn{"memoria::factory_errors::DuplicatePart", ctr.c_str(), bt::Access::read, bt::When::always, -1});
    std::vector<MemberIn> members(MapCow::members.begin(), MapCow::members.end());
    members.push_back(MemberIn{static_cast<int>(rows.size() - 1), "ctr_map_find"});

    auto sel = select_parts(rows, bt::Access::read, MapCow::selection);
    auto dup = duplicate_members(ctr, rows, members, sel);
    REQUIRE(dup.size() == 1);
    CHECK(dup[0] == ctr + ": member 'ctr_map_find' is defined by two parts, memoria::map::CtrRApiPart and memoria::factory_errors::DuplicatePart");

    // The selected parts of Map itself have no duplicates.
    CHECK(duplicate_members(ctr, MapCow::rows, MapCow::members, MapCow::read_selected).empty());

    // A member named as an interface function no adaptor forwards (factory.errors.10).
    members.back().name = "first_entry";
    std::vector<const char*> iface{"find", "seek_entry", "first_entry", "size"};
    std::vector<const char*> adaptors{"find", "seek_entry", "size"};
    auto unf = unforwarded_members(ctr, rows, members, sel, iface, adaptors);
    REQUIRE(unf.size() == 1);
    CHECK(unf[0] == ctr + ": part memoria::factory_errors::DuplicatePart defines 'first_entry', "
                          "a virtual function of the container's interface, which no adaptor overrides");

    // An override across access levels (factory.errors.11).
    int read_api = index_of(rows, "memoria::map::CtrRApiPart");
    REQUIRE(read_api >= 0);
    rows.push_back(PartIn{"memoria::factory_errors::CrossOverridePart", ctr.c_str(), bt::Access::write, bt::When::always, read_api});
    auto ov = override_problems(ctr, rows, MapCow::selection);
    REQUIRE(ov.size() == 1);
    CHECK(ov[0] == ctr + ": part memoria::factory_errors::CrossOverridePart (write) overrides memoria::map::CtrRApiPart (read); "
                         "a part can override only a part of its own access level");
}

TEST_CASE("factory: describe", "[factory]")
{
    std::string_view d = bt::describe<CowProfile, Map<BigInt, Varchar>>;
    CHECK(d.starts_with("memoria::Map<memoria::BigInt, memoria::Varchar> for CowProfile\n"));
    CHECK(d.find("  spec: 1 data stream; parameters key = memoria::BigInt, value = memoria::Varchar\n") != std::string_view::npos);
    CHECK(d.find("    memoria::bt::CoWOpsRPart (read, from bt; selected because the profile is copy-on-write)\n") != std::string_view::npos);
    CHECK(d.find("  read adaptors: memoria::map::ReadApi over memoria::bt::ReadApi\n") != std::string_view::npos);
}
