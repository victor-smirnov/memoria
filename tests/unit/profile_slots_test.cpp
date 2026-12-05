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

// The algorithms behind the profile queries (memoria/profiles/slots.hpp), run
// at run time on the tables the compiler builds from the registered profiles,
// with the same messages the compile-fail tests (tests/profiles) expect from
// the compiler. A query that goes wrong can be stepped through here.

#include <memoria/profiles/impl/cow_profile.hpp>
#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/profiles/impl/no_cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::profiles;

namespace {

// A path the compiler cannot see, so that the functions run at run time.
std::string_view runtime(const char* s)
{
    static volatile const char* sink;
    sink = s;
    return std::string_view(const_cast<const char*>(sink));
}

std::vector<Slot> copy(std::span<const Slot> slots)
{
    return {slots.begin(), slots.end()};
}

void unset(std::vector<Slot>& slots, std::string_view path)
{
    int idx = find_slot(slots, path);
    REQUIRE(idx >= 0);
    slots[static_cast<std::size_t>(idx)].set = false;
}

}

TEST_CASE("profile slots: the tables the compiler built are readable at run time", "[profiles]")
{
    auto slots = profile_slots<CowLiteProfile>;
    REQUIRE(slots.size() == 24);

    constexpr int ct = find_slot(profile_slots<CowLiteProfile>, "store.type");
    int rt = find_slot(slots, runtime("store.type"));
    CHECK(rt == ct);
    CHECK(std::string_view(slots[rt].text) == "memoria::ICowStore<memoria::CowLiteProfileT<> >");
    CHECK(slots[rt].kind == SlotKind::type);
    CHECK(slots[rt].derived);

    int cow = find_slot(slots, runtime("cow"));
    REQUIRE(cow >= 0);
    CHECK(slots[cow].kind == SlotKind::flag);
    CHECK(slots[cow].number == 1);

    int hash = find_slot(slots, runtime("type_hash"));
    REQUIRE(hash >= 0);
    CHECK(slots[hash].number == 348752398579234857ull);
    CHECK(slots[hash].number == TypeHashV<CowLiteProfile>);

    CHECK(find_slot(slots, runtime("blokc_id")) == -1);
    CHECK(profile_name<CowLiteProfile> == "CowLiteProfile");
}

TEST_CASE("profile slots: lookup messages", "[profiles]")
{
    auto slots = profile_slots<CowLiteProfile>;
    auto lookup = [&](const char* path, Want want) {
        return lookup_error(slots, "profile", "CowLiteProfile", runtime(path), want);
    };

    CHECK(lookup("block_id", Want::type).empty());
    CHECK(lookup("api.ctr_id", Want::type).empty());
    CHECK(lookup("store.block_ptr", Want::template_).empty());
    CHECK(lookup("cow", Want::value).empty());

    CHECK(lookup("blokc_id", Want::type) ==
          "profile 'CowLiteProfile', path 'blokc_id': no slot 'blokc_id'; did you mean 'block_id'? "
          "(slots: name, type_hash, tag, api, cow, block_guid, block_id, block, store, implementation, service_containers)");
    CHECK(lookup("store.interfac", Want::type) ==
          "profile 'CowLiteProfile', path 'store.interfac': no slot 'interfac' in 'store'; did you mean 'interface'? "
          "(slots: interface, type, block_shared, block_ptr)");
    CHECK(lookup("api.ctr_idd", Want::type) ==
          "profile 'CowLiteProfile', path 'api.ctr_idd': no slot 'ctr_idd' in 'api'; did you mean 'ctr_id'? "
          "(slots: name, type_hash, tag, snapshot_id, ctr_id, ctr_size, bindings, value_types, batch_entries)");
    CHECK(lookup("xyz", Want::type) ==
          "profile 'CowLiteProfile', path 'xyz': no slot 'xyz' "
          "(slots: name, type_hash, tag, api, cow, block_guid, block_id, block, store, implementation, service_containers)");
    CHECK(lookup("cow", Want::type) ==
          "profile 'CowLiteProfile', path 'cow': the slot holds a value, not a type; use profile_value");
    CHECK(lookup("block_id", Want::value) ==
          "profile 'CowLiteProfile', path 'block_id': the slot holds a type, not a value; use profile_type");
    CHECK(lookup("store.block_ptr", Want::type) ==
          "profile 'CowLiteProfile', path 'store.block_ptr': the slot holds a template, not a type; use profile_template");
    CHECK(lookup("store", Want::type) ==
          "profile 'CowLiteProfile', path 'store': 'store' is a sub-structure, not a slot; its slots are: "
          "interface, type, block_shared, block_ptr");
    CHECK(lookup("cow.x", Want::type) ==
          "profile 'CowLiteProfile', path 'cow.x': 'cow' is a slot, not a sub-structure");
    CHECK(lookup("store..type", Want::type) ==
          "profile 'CowLiteProfile', path 'store..type': the path has an empty step");

    // The compiler computed the same message for the same input.
    constexpr auto ct = []{ return lookup_error(profile_slots<CowLiteProfile>, "profile", "CowLiteProfile",
                                                "blokc_id", Want::type).size(); }();
    CHECK(lookup("blokc_id", Want::type).size() == ct);
}

TEST_CASE("profile slots: closest slot", "[profiles]")
{
    auto slots = profile_slots<CowProfile>;
    CHECK(edit_distance("blokc_id", "block_id") == 2);
    CHECK(edit_distance("", "abc") == 3);
    CHECK(edit_distance(runtime("kitten"), "sitting") == 3);
    CHECK(closest_member(slots, "", runtime("blok_id")) == "block_id");
    CHECK(closest_member(slots, "store", runtime("typ")) == "type");
    CHECK(closest_member(slots, "", runtime("zzzzzz")).empty());
    CHECK(members_of(slots, "store") == "interface, type, block_shared, block_ptr");
}

TEST_CASE("profile slots: completeness", "[profiles]")
{
    CHECK(missing_slots(profile_slots<CowProfile>).empty());
    CHECK(missing_slots(profile_slots<NoCowProfile>).empty());
    CHECK(missing_slots(api_profile_slots<CoreApiProfile>).empty());

    auto slots = copy(profile_slots<CowLiteProfile>);
    unset(slots, "block_guid");
    unset(slots, "store.interface");
    CHECK(completeness_error(slots, "profile", "Broken") ==
          "profile 'Broken' is incomplete; missing slots: block_guid, store.interface");

    unset(slots, "api");
    CHECK(missing_slots(slots) == "api, block_guid, store.interface");
}

TEST_CASE("profile slots: derived slots", "[profiles]")
{
    // A complete profile: every derived slot is set.
    CHECK(derivation_error(profile_slots<CowProfile>, "CowProfile").empty());

    // As the author writes it, before derive(): the derived slots are unset.
    auto slots = copy(profile_slots<CowProfile>);
    for (auto& s: slots) {
        if (s.derived) s.set = false;
    }
    CHECK(derivation_error(slots, "CowProfile").empty());

    // block is derived from block_id; store.block_shared reads block, which
    // an earlier rule computes, so the first failure is block's.
    unset(slots, "block_id");
    CHECK(derivation_error(slots, "Broken") ==
          "profile 'Broken': slot 'block' is derived as AbstractPage<block_id, api.snapshot_id>, but 'block_id' is not set");

    auto slots2 = copy(profile_slots<CowProfile>);
    for (auto& s: slots2) {
        if (s.derived) s.set = false;
    }
    unset(slots2, "store.interface");
    CHECK(derivation_error(slots2, "Broken") ==
          "profile 'Broken': slot 'store.type' is derived as store.interface<tag>, but 'store.interface' is not set");

    // A slot written by the author is kept, and its rule is not checked.
    auto slots3 = copy(profile_slots<CowProfile>);
    unset(slots3, "block_id");
    CHECK(derivation_error(slots3, "Written").empty());

    // The rules name slots of the description.
    for (const auto& r: derived_rules) {
        CHECK(find_slot(profile_slots<CowProfile>, r.target) >= 0);
        for (int c = 0; c < r.n_inputs; c++) {
            CHECK(find_slot(profile_slots<CowProfile>, r.inputs[c]) >= 0);
        }
    }
}

TEST_CASE("profile slots: registry messages", "[profiles]")
{
    const char* names[] = {"CowProfile", "CowLiteProfile", "NoCowProfile"};
    CHECK(unregistered_error("profile", runtime("memoria::CowProfil"), names, "memoria/profiles/all.hpp") ==
          "'memoria::CowProfil' is not a registered profile; did you mean 'CowProfile'? "
          "(registered: CowProfile, CowLiteProfile, NoCowProfile; the registry is memoria/profiles/all.hpp)");
    CHECK(unregistered_error("profile", runtime("memoria::Unrelated<int>"), names, "memoria/profiles/all.hpp") ==
          "'memoria::Unrelated<int>' is not a registered profile "
          "(registered: CowProfile, CowLiteProfile, NoCowProfile; the registry is memoria/profiles/all.hpp)");

    CHECK(api_mismatch_error("CowProfile", "CoreApiProfile", runtime("CoreApiProfile")).empty());
    CHECK(api_mismatch_error("CowProfile", "CoreApiProfile", runtime("OtherApiProfile")) ==
          "profile 'CowProfile' has API profile 'CoreApiProfile', not 'OtherApiProfile'");

    const char* apis[] = {"CoreApiProfile"};
    CHECK(api_unregistered_error("Stray", runtime("StrayApi"), apis) ==
          "profile 'Stray' refers to API profile 'StrayApi', which is not in the registry; "
          "registered API profiles: CoreApiProfile");
    CHECK(api_unregistered_error("Stray", runtime("CoreApiProfile"), apis) ==
          "profile 'Stray' refers to API profile 'CoreApiProfile', which is not in the registry "
          "(it is another description with the name of a registered one); registered API profiles: CoreApiProfile");

    const char* dup[] = {"A", "B", "A"};
    CHECK(duplicate_name(dup) == "A");
    CHECK(duplicate_name(names).empty());
    const std::uint64_t hashes[] = {1, 2, 3, 2};
    CHECK(duplicate_value(hashes).first == 1);
    CHECK(duplicate_value(hashes).second == 3);

    CHECK(registry_message(api_registry, registry).empty());
}

TEST_CASE("profile slots: queries agree with the old traits", "[profiles]")
{
    // What the trait class of CowProfile spelled out by hand before the descriptions.
    using P = CowProfile;
    STATIC_CHECK(std::is_same_v<ProfileBlockID<P>, CowBlockID<UID256>>);
    STATIC_CHECK(std::is_same_v<ProfileBlockGUID<P>, UID256>);
    STATIC_CHECK(std::is_same_v<ProfileBlockType<P>, AbstractPage<CowBlockID<UID256>, UID256>>);
    STATIC_CHECK(std::is_same_v<ProfileStoreType<P>, ICowStore<P>>);
    STATIC_CHECK(std::is_same_v<ProfileBlockShared<P>, PageShared<ICowStore<P>, AbstractPage<CowBlockID<UID256>, UID256>, CowBlockID<UID256>>>);
    STATIC_CHECK(std::is_same_v<ProfileSharedBlockPtr<P>, CowSharedBlockPtr<ProfileBlockType<P>, ICowStore<P>, ProfileBlockShared<P>>>);
    STATIC_CHECK(std::is_same_v<ProfileSharedBlockConstPtr<P>, CowSharedBlockPtr<const ProfileBlockType<P>, ICowStore<P>, ProfileBlockShared<P>>>);
    STATIC_CHECK(std::is_same_v<ApiProfile<P>, CoreApiProfile>);
    STATIC_CHECK(std::is_same_v<ProfileCtrSizeT<P>, uint64_t>);
    STATIC_CHECK(ProfileIsCoW<P>);

    using N = NoCowProfile;
    STATIC_CHECK(std::is_same_v<ProfileBlockID<N>, UID256>);
    STATIC_CHECK(std::is_same_v<ProfileStoreType<N>, IStore<N>>);
    STATIC_CHECK(std::is_same_v<ProfileSharedBlockPtr<N>, NoCowSharedBlockPtr<ProfileBlockType<N>, IStore<N>, ProfileBlockShared<N>>>);
    STATIC_CHECK(!ProfileIsCoW<N>);

    using L = CowLiteProfile;
    STATIC_CHECK(std::is_same_v<ProfileBlockID<L>, CowBlockID<UID64>>);
    STATIC_CHECK(std::is_same_v<ProfileStoreType<L>, ICowStore<L>>);
    STATIC_CHECK(ProfileIsCoW<L>);

    // The type hashes on disk.
    STATIC_CHECK(TypeHashV<CowProfile> == 4863967982592845444ull);
    STATIC_CHECK(TypeHashV<CowLiteProfile> == 348752398579234857ull);
    STATIC_CHECK(TypeHashV<NoCowProfile> == 6127387569382240222ull);
    STATIC_CHECK(TypeHashV<CoreApiProfile> == 594836793845763ull);

    // The ID factories.
    auto a = profiles::make_random_block_id<CowProfile>();
    auto b = profiles::make_random_block_id<CowProfile>();
    CHECK(a != b);
    CHECK(profiles::make_random_ctr_id<CowLiteProfile>() != profiles::make_random_ctr_id<CowLiteProfile>());
}

TEST_CASE("profile rules: service containers, monomorphized per profile", "[profiles]")
{
    // The rules of CowLiteProfile as plain rows, built by the compiler.
    static constexpr auto& lite = defs::cow_lite;
    static constexpr std::span<const RuleNode> map_rule = rule_nodes(lite.service_containers[1]);
    std::vector<RuleNode> nodes(map_rule.begin(), map_rule.end());
    REQUIRE(nodes.size() == 3);
    CHECK(nodes[0].kind == TermKind::apply);
    CHECK(std::string_view(nodes[0].text) == "memoria::Map");
    CHECK(nodes[0].n_args == 2);
    CHECK(term_end(nodes, 0) == 3);

    CHECK(rule_text(nodes) == "memoria::Map<memoria::UID256, block_id>");
    CHECK(rule_slots(nodes) == "block_id");

    // One rule, two profiles, two instances.
    CHECK(rule_instance_text(nodes, profile_slots<CowLiteProfile>) ==
          "memoria::Map<memoria::UID256, memoria::CowBlockID<memoria::UID64> >");
    CHECK(rule_instance_text(nodes, profile_slots<CowProfile>) ==
          "memoria::Map<memoria::UID256, memoria::CowBlockID<memoria::UID256> >");
    CHECK(rule_error(nodes, profile_slots<CowLiteProfile>, "CowLiteProfile", 1).empty());

    // The same types at the exit, by substitution.
    static constexpr auto lite_table = slot_table(lite);
    static constexpr auto cow_table = slot_table(defs::cow);
    STATIC_CHECK(std::is_same_v<typename [: realize_rule(lite.service_containers[1], lite_table) :],
                                Map<UID256, CowBlockID<UID64>>>);
    STATIC_CHECK(std::is_same_v<typename [: realize_rule(defs::cow.service_containers[1], cow_table) :],
                                Map<UID256, CowBlockID<UID256>>>);
    // The snapshot history map names the profile's API profile, through an
    // alias template that realize_rule removes.
    STATIC_CHECK(std::is_same_v<typename [: realize_rule(lite.service_containers[2], lite_table) :],
                                Map<UID256, SnapshotMetadataDT<CoreApiProfileDT>>>);
    static constexpr std::span<const RuleNode> history = rule_nodes(lite.service_containers[2]);
    CHECK(rule_text(std::vector<RuleNode>(history.begin(), history.end())) ==
          "memoria::Map<memoria::UID256, memoria::SnapshotMetadataDT<memoria::DataTypeFromProfile<api.tag> > >");

    // A misspelled slot, and a slot that holds a value.
    nodes[2].text = runtime("blokc_id").data();
    CHECK(rule_error(nodes, profile_slots<CowLiteProfile>, "CowLiteProfile", 1) ==
          "profile 'CowLiteProfile', service_containers[1] (memoria::Map<memoria::UID256, blokc_id>): "
          "profile 'CowLiteProfile', path 'blokc_id': no slot 'blokc_id'; did you mean 'block_id'? "
          "(slots: name, type_hash, tag, api, cow, block_guid, block_id, block, store, implementation, "
          "service_containers)");
    nodes[2].text = runtime("cow").data();
    CHECK(rule_error(nodes, profile_slots<CowLiteProfile>, "CowLiteProfile", 1) ==
          "profile 'CowLiteProfile', service_containers[1] (memoria::Map<memoria::UID256, cow>): "
          "profile 'CowLiteProfile', path 'cow': the slot holds a value, not a type; use profile_value");

    // Malformed rows.
    nodes[0].n_args = 3;
    CHECK(rule_error(nodes, profile_slots<CowLiteProfile>, "CowLiteProfile", 1) ==
          "profile 'CowLiteProfile', service_containers[1]: the rule ends inside a template's arguments");
    nodes[0].n_args = 1;
    CHECK(rule_error(nodes, profile_slots<CowLiteProfile>, "CowLiteProfile", 1) ==
          "profile 'CowLiteProfile', service_containers[1]: the rule has more than one term");

    // The slot as describe() shows it.
    int idx = find_slot(profile_slots<CowLiteProfile>, runtime("service_containers"));
    REQUIRE(idx >= 0);
    CHECK(profile_slots<CowLiteProfile>[idx].kind == SlotKind::rules);
    CHECK(profile_slots<CowLiteProfile>[idx].number == 5);
    CHECK(defs::no_cow.service_containers.empty());
}

TEST_CASE("profile slots: describe", "[profiles]")
{
    constexpr std::string_view d = describe<NoCowProfile>();
    CHECK(d.starts_with("profile NoCowProfile\n  name (text) = NoCowProfile\n"));
    CHECK(d.find("  cow (flag) = false\n") != std::string_view::npos);
    CHECK(d.find("  store.block_ptr (template, derived) = ") != std::string_view::npos);
    CHECK(describe_slots(profile_slots<NoCowProfile>, "  ") == d.substr(d.find('\n') + 1));
}
