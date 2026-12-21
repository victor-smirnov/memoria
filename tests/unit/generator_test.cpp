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

// The generator's algorithms (memoria/generator/plan.hpp) run at run time on
// the plain tables the compiler built from the container registry, the same
// tables MBT reads: instance expansion, monomorphization of the profiles'
// rules, file names, header selection, and the error messages. The compile-
// time half of each error path is in tests/generator.

#include <memoria/generator/enabled.hpp>

// The definitions of every type the registry names, as in mbt/main.cpp, so
// that source_location_of finds their headers.
#include <memoria/store/swmr/common/swmr_store_datatypes.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <fstream>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::generator;

namespace {

constexpr Plain reg = plain_of(kinds, instances, profiles::registry, true);

// A value the compiler cannot see, so that the functions run at run time.
template <typename T>
T runtime(T v)
{
    static volatile bool flip = false;
    return flip ? T{} : v;
}

std::vector<bool> all_enabled()
{
    return std::vector<bool>(reg.profiles.size(), runtime(true));
}

std::string names(const std::vector<Row>& rows)
{
    std::string out;
    for (auto r: rows) {
        out += file_path(reg, r) + "\n";
    }
    return out;
}

int profile(std::string_view name)
{
    int p = find_profile(reg, runtime(name));
    REQUIRE(p >= 0);
    return p;
}

}

TEST_CASE("generator: the registry as plain data", "[generator]")
{
    REQUIRE(reg.profiles.size() == 3);
    CHECK(reg.profiles[0].name() == "CowProfile");
    CHECK(reg.profiles[1].name() == "CowLiteProfile");
    CHECK(reg.profiles[2].name() == "NoCowProfile");
    CHECK(reg.profiles[2].implementation() == "memoria/profiles/impl/no_cow_profile.hpp");

    REQUIRE(reg.kinds.size() == 6);
    CHECK(reg.kinds[0].name() == "memoria::Map");
    CHECK(reg.kinds[3].factory() == "BTFL");

    // 20 core instances, then six rules for each CoW profile and none for
    // NoCowProfile.
    REQUIRE(reg.instances.size() == 32);
    CHECK(registry_error(reg, runtime(true)).empty());
    CHECK(registry_message(reg, true).empty());
}

TEST_CASE("generator: rules are monomorphized per profile", "[generator]")
{
    const int cow = profile("CowProfile");
    const int lite = profile("CowLiteProfile");

    // Instance 21 is CowProfile's block map, 27 CowLiteProfile's: one rule,
    // two types.
    const auto& a = reg.instances[runtime(21)];
    const auto& b = reg.instances[runtime(27)];
    CHECK(a.profile == cow);
    CHECK(b.profile == lite);
    CHECK(a.source == 1);
    CHECK(b.source == 1);
    CHECK(a.rule() == b.rule());
    CHECK(a.rule() == "memoria::Map<memoria::UID256, block_id>");
    CHECK(a.type_name() == "memoria::Map<memoria::UID256, memoria::CowBlockID<memoria::UID256> >");
    CHECK(b.type_name() == "memoria::Map<memoria::UID256, memoria::CowBlockID<memoria::UID64> >");
    CHECK(b.rule_slots() == "block_id = memoria::CowBlockID<memoria::UID64>");
    // The plain spelling of the rule agrees with the substituted type.
    CHECK(b.rule_instance() == b.type_name());

    STATIC_CHECK(std::is_same_v<typename [: instance_type(21) :], Map<UID256, CowBlockID<UID256>>>);
    STATIC_CHECK(std::is_same_v<typename [: instance_type(27) :], Map<UID256, CowBlockID<UID64>>>);
    // The directory of SWMR and OLTP (docs/merkle-design.md 2.3), last.
    STATIC_CHECK(std::is_same_v<typename [: instance_type(25) :], Map<UID256, ChildRef<CowBlockID<UID256>>>>);
    STATIC_CHECK(std::is_same_v<typename [: instance_type(31) :], Map<UID256, ChildRef<CowBlockID<UID64>>>>);

    // The snapshot history map names the API profile of the profile, so both
    // CoW profiles get the same type (they have the same API profile).
    CHECK(reg.instances[22].type_name() ==
          "memoria::Map<memoria::UID256, memoria::SnapshotMetadataDT<memoria::CoreApiProfileDT> >");
    CHECK(reg.instances[22].type_name() == reg.instances[28].type_name());
    STATIC_CHECK(std::is_same_v<typename [: instance_type(22) :], Map<UID256, SnapshotMetadataDT<CoreApiProfileDT>>>);
}

TEST_CASE("generator: rows and file names", "[generator]")
{
    CHECK(file_stem(runtime(std::string_view("memoria::Map<memoria::BigInt, memoria::Varchar>"))) == "MapBigIntVarchar");
    // The old MBT's spelling (clang) gives the same stem.
    CHECK(file_stem(runtime(std::string_view("class memoria::Set<class memoria::FixedArray<16> >"))) == "SetFixedArray16");
    CHECK(file_name(runtime(std::string_view("memoria::Sequence<2>")), "CowProfile") == "Sequence2_CowProfile_.cpp");

    auto rows = expand(reg, all_enabled());
    REQUIRE(rows.size() == 72);
    static constexpr std::size_t ct = expand_all(reg).size();
    CHECK(rows.size() == ct);

    // The 52 files of the old MBT, by name (tests/golden/mbt before step 4),
    // in the order of the registry, and the instances added since.
    std::vector<std::string> old_names = {
        "SetFixedArray16", "SetVarchar", "SetUUID", "VectorVarchar", "VectorUTinyInt", "MapVarcharVarchar",
        "MapBigIntVarchar", "MultimapVarcharVarchar", "MapBigIntBigInt", "MapUID256UID256", "MapUID256UID64",
        "MultimapBigIntUTinyInt", "MultimapUUIDUTinyInt", "MultimapUBigIntUBigInt", "MapBigIntWritDoc", "MapWritKeyWritDoc",
        "SetWritKey", "MultimapWritKeyUBigInt", "MultimapRowIdUTinyInt", "VectorUBigInt",
    };
    std::vector<std::string> expected;
    for (const auto& n: old_names) {
        for (const char* p: {"CowProfile", "CowLiteProfile", "NoCowProfile"}) {
            expected.push_back("containers/generated/" + n + "_" + p + "_.cpp");
        }
    }
    for (const char* p: {"CowProfile", "CowLiteProfile"}) {
        std::string block_map = std::string_view(p) == "CowProfile" ? "MapUID256CowBlockIDUID256" : "MapUID256CowBlockIDUID64";
        std::string directory = std::string_view(p) == "CowProfile" ? "MapUID256ChildRefCowBlockIDUID256" : "MapUID256ChildRefCowBlockIDUID64";
        for (const auto& n: {std::string("AllocationMap"), block_map, std::string("MapUID256SnapshotMetadataDTCoreApiProfileDT"),
                             std::string("Sequence2"), std::string("Sequence4"), directory}) {
            expected.push_back("stores/generated/" + n + "_" + p + "_.cpp");
        }
    }
    std::vector<std::string> actual;
    for (auto r: rows) actual.push_back(file_path(reg, r));
    CHECK(actual == expected);

    // A disabled profile has no rows.
    auto enabled = all_enabled();
    enabled[static_cast<std::size_t>(profile("NoCowProfile"))] = false;
    auto some = expand(reg, enabled);
    CHECK(some.size() == 52);
    CHECK(names(some).find("NoCowProfile") == std::string::npos);
    enabled[static_cast<std::size_t>(profile("CowLiteProfile"))] = false;
    CHECK(expand(reg, enabled).size() == 26);

    CHECK(find_file(reg, rows, runtime(std::string_view("MapBigIntVarchar_CowProfile_"))) ==
          find_file(reg, rows, "MapBigIntVarchar_CowProfile_.cpp"));
    CHECK(find_file(reg, rows, runtime(std::string_view("MapBigIntVarchar_CowProfile_"))) >= 0);
    CHECK(find_file(reg, rows, runtime(std::string_view("MapBigIntVarchar"))) == -1);
    // M-R10: the generated file's path names it too.
    CHECK(find_file(reg, rows, runtime(std::string_view("build/dev/containers/generated/MapBigIntVarchar_CowProfile_.cpp"))) ==
          find_file(reg, rows, "MapBigIntVarchar_CowProfile_.cpp"));
}

TEST_CASE("generator: header selection", "[generator]")
{
    CHECK(include_path(runtime(std::string_view("/src/core/include/memoria/core/tools/uid_256.hpp"))) ==
          "memoria/core/tools/uid_256.hpp");
    CHECK(include_path(runtime(std::string_view("/src/include/a/include/b.hpp"))) == "b.hpp");
    CHECK(include_path(runtime(std::string_view("tests/unit/x.cpp"))).empty());

    auto rows = expand(reg, all_enabled());
    auto line = [&](std::string_view file) {
        int r = find_file(reg, rows, file);
        REQUIRE(r >= 0);
        std::string out;
        for (const auto& h: header_lines(reg, rows[static_cast<std::size_t>(r)])) {
            out += h.path + " | " + h.why + "\n";
        }
        return out;
    };

    CHECK(line("MapBigIntVarchar_CowProfile_") ==
        "memoria/containers/map/map_factory.hpp | the factory of memoria::Map (BTSS)\n"
        "memoria/containers/map/map_impl.hpp | the factory of memoria::Map (BTSS)\n"
        "memoria/api/map/map_api_factory.hpp | declares memoria::Map, the container\n"
        "memoria/core/datatypes/core.hpp | declares memoria::BigInt, an argument of memoria::Map\n"
        "memoria/profiles/impl/cow_profile.hpp | the implementation of profile CowProfile (its slot 'implementation')\n"
        "memoria/generator/registry.hpp | the registry; the file names its instance by index\n");

    // A rule-made instance: the headers of its monomorphized type.
    CHECK(line("MapUID256SnapshotMetadataDTCoreApiProfileDT_CowLiteProfile_") ==
        "memoria/containers/map/map_factory.hpp | the factory of memoria::Map (BTSS)\n"
        "memoria/containers/map/map_impl.hpp | the factory of memoria::Map (BTSS)\n"
        "memoria/api/map/map_api_factory.hpp | declares memoria::Map, the container\n"
        "memoria/core/tools/uid_256.hpp | declares memoria::UID256, an argument of memoria::Map\n"
        "memoria/store/swmr/common/swmr_store_datatypes.hpp | declares memoria::SnapshotMetadataDT, an argument of memoria::Map\n"
        "memoria/core/datatypes/core.hpp | declares memoria::CoreApiProfileDT, an argument of memoria::SnapshotMetadataDT\n"
        "memoria/profiles/impl/cow_lite_profile.hpp | the implementation of profile CowLiteProfile (its slot 'implementation')\n"
        "memoria/generator/registry.hpp | the registry; the file names its instance by index\n");

    // A class, not a template.
    CHECK(line("AllocationMap_CowProfile_").starts_with(
        "memoria/containers/allocation_map/allocation_map_factory.hpp | the factory of memoria::AllocationMap (BTSS)\n"
        "memoria/containers/allocation_map/allocation_map_api_impl.hpp | the factory of memoria::AllocationMap (BTSS)\n"
        "memoria/containers/allocation_map/allocation_map_impl.hpp | the factory of memoria::AllocationMap (BTSS)\n"
        "memoria/api/allocation_map/allocation_map_api_factory.hpp | declares memoria::AllocationMap, the container\n"));
}

TEST_CASE("generator: error messages", "[generator]")
{
    std::vector<InstanceInfo> insts(reg.instances.begin(), reg.instances.end());
    auto with = [&](const std::vector<InstanceInfo>& is) {
        return Plain{reg.kinds, is, reg.profiles};
    };

    // An instance of no container kind.
    insts[3].kind = runtime(-1);
    CHECK(kind_error(with(insts), 3) ==
          "core_instances[3], 'memoria::Vector<memoria::Varchar>': not a container of a registered kind "
          "(kinds: memoria::Map, memoria::Set, memoria::Vector, memoria::Multimap, memoria::AllocationMap, "
          "memoria::Sequence; the kinds are in memoria/generator/registry.hpp)");
    CHECK(registry_error(with(insts), true) == kind_error(with(insts), 3));
    insts[3] = reg.instances[3];

    // A rule that makes the file of a core instance: CowLiteProfile's block
    // map, spelled as Map<UID256, UID256>.
    insts[27].type_name_c = runtime("memoria::Map<memoria::UID256, memoria::UID256>");
    auto rows = expand_all(with(insts));
    CHECK(duplicate_file_error(with(insts), rows) ==
          "two instances make MapUID256UID256_CowLiteProfile_.cpp: core_instances[9], "
          "'memoria::Map<memoria::UID256, memoria::UID256>', and profile 'CowLiteProfile', service_containers[1], "
          "'memoria::Map<memoria::UID256, memoria::UID256>'");
    insts[27] = reg.instances[27];
    CHECK(duplicate_file_error(with(insts), expand_all(with(insts))).empty());

    // A type MBT sees only declared.
    std::vector<Header> hs(insts[22].headers().begin(), insts[22].headers().end());
    REQUIRE(hs.size() == 4);
    hs[2].path_c = runtime("memoria/profiles/forward.hpp");
    insts[22].headers_c = hs.data();
    CHECK(header_error(with(insts), 22) ==
          "profile 'CowProfile', service_containers[2], 'memoria::Map<memoria::UID256, "
          "memoria::SnapshotMetadataDT<memoria::CoreApiProfileDT> >': declares memoria::SnapshotMetadataDT, "
          "an argument of memoria::Map only by a declaration in memoria/profiles/forward.hpp; the program that "
          "reads the registry (mbt/main.cpp, tests/unit/generator_test.cpp) must include the header that defines it");
    insts[22] = reg.instances[22];

    // A profile that is not in the registry, and a disabled one.
    CHECK(unknown_profile_error(reg, runtime(std::string_view("CowProfil"))) ==
          "profile 'CowProfil' is not in the profile registry; did you mean 'CowProfile'? "
          "(registered: CowProfile, CowLiteProfile, NoCowProfile; the registry is memoria/profiles/all.hpp)");
    CHECK(unknown_profile_error(reg, runtime(std::string_view("Unrelated"))) ==
          "profile 'Unrelated' is not in the profile registry "
          "(registered: CowProfile, CowLiteProfile, NoCowProfile; the registry is memoria/profiles/all.hpp)");
    CHECK(disabled_profile_error("MapBigIntVarchar_NoCowProfile_.cpp", runtime(std::string_view("NoCowProfile"))) ==
          "MapBigIntVarchar_NoCowProfile_.cpp is an instance of profile 'NoCowProfile', which is disabled "
          "(MEMORIA_DISABLED_PROFILES, mbt --disable NoCowProfile)");

    // A stale generated file.
    CHECK(stale_message(21, "memoria::Map<memoria::UID256, memoria::CowBlockID<memoria::UID256> >", 0, "CowProfile").empty());
    CHECK(stale_message(21, "memoria::Map<memoria::UID256, memoria::CowBlockID<memoria::UID256> >", 1, "CowProfile") ==
          "this file was generated for profile 1, CowProfile, but the profile registry (memoria/profiles/all.hpp) has "
          "CowLiteProfile there; rerun CMake to regenerate the instantiation files");
    CHECK(stale_message(21, "memoria::Map<memoria::UID256, memoria::UID256>", 0, "CowProfile") ==
          "this file was generated for instance 21, memoria::Map<memoria::UID256, memoria::UID256>, but the "
          "registry (memoria/generator/registry.hpp) has memoria::Map<memoria::UID256, "
          "memoria::CowBlockID<memoria::UID256> > there; rerun CMake to regenerate the instantiation files");
}

TEST_CASE("generator: explain", "[generator]")
{
    auto enabled = all_enabled();
    auto rows = expand(reg, enabled);
    int r = find_file(reg, rows, runtime(std::string_view("MapUID256CowBlockIDUID64_CowLiteProfile_")));
    REQUIRE(r >= 0);
    std::string text = explain(reg, rows[static_cast<std::size_t>(r)], true);
    CHECK(text.starts_with(
        "MapUID256CowBlockIDUID64_CowLiteProfile_.cpp\n"
        "  instance 27: memoria::Map<memoria::UID256, memoria::CowBlockID<memoria::UID64> >\n"
        "  from: profile 'CowLiteProfile', service_containers[1] in the profile's description, "
        "the rule memoria::Map<memoria::UID256, block_id>\n"));
    CHECK(text.find("  file: stores/generated/MapUID256CowBlockIDUID64_CowLiteProfile_.cpp (group store, library Stores)\n")
          != std::string::npos);
}

namespace {

// "memoria::Map<memoria::UID256, memoria::CowBlockID<memoria::UID64> >"
// gives "Map<UID256, CowBlockID<UID64>>".
std::string short_spelling(std::string_view name)
{
    std::string out;
    constexpr std::string_view ns = "memoria::";
    for (std::size_t i = 0; i < name.size();) {
        if (name.substr(i, ns.size()) == ns) { i += ns.size(); continue; }
        if (name.substr(i, 2) == " >") { i++; continue; }
        out += name[i++];
    }
    return out;
}

template <Group G>
void calls(std::vector<std::string>& out)
{
    template for (constexpr std::meta::info t: instance_types<G>) {
        out.push_back("register_ctr_type_reflection<" + short_spelling(std::meta::display_string_of(t)) + ">();");
    }
    template for (constexpr EnabledInstance i: enabled_instances<G>) {
        out.push_back("InitCtrMetadata<" + short_spelling(std::meta::display_string_of(i.type)) + ", " +
                      short_spelling(std::meta::display_string_of(std::meta::dealias(i.profile))) + ">();");
    }
}

}

TEST_CASE("generator: the initialization makes the calls the generated ctr_init.cpp made", "[generator]")
{
    // The C++ initialization (containers/ctr_init.cpp, stores/ctr_init.cpp)
    // loops over these lists. The old files ordered the store instances by
    // their declaration, the new lists by profile; nothing depends on the
    // order, so the calls are compared as sets, and the registrations of the
    // core instances also in order.
    std::vector<std::string> actual;
    calls<Group::core>(actual);
    calls<Group::store>(actual);
    for (auto& a: actual) {
        // The profiles' tags: "CowProfileT<>" is CowProfile.
        for (std::string_view p: {"CowLiteProfile", "NoCowProfile", "CowProfile"}) {
            std::string tag = std::string(p) + "T<>";
            auto at = a.find(tag);
            if (at != std::string::npos) a.replace(at, tag.size(), p);
        }
    }

    std::ifstream in(MEMORIA_UNIT_DATA_DIR "/generator/ctr_init_calls.txt");
    REQUIRE(in);
    std::vector<std::string> expected;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line[0] != '#') expected.push_back(line);
    }
    REQUIRE(expected.size() == 100);

    auto registrations = [](const std::vector<std::string>& v) {
        std::vector<std::string> r;
        for (const auto& s: v) {
            if (s.starts_with("register") && r.size() < 16) r.push_back(s);
        }
        return r;
    };
    CHECK(registrations(actual) == registrations(expected));

    std::sort(actual.begin(), actual.end());
    std::sort(expected.begin(), expected.end());
    CHECK(actual == expected);
}
