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

// The golden dump (tests/golden/README.md): the TypeHash values, the layout
// structures and the node layouts of every container and profile, printed
// as text so that a rework of the metaprogramming can be compared with
// today's code.
//
// Type names are typeid names demangled by libstdc++, with "memoria::"
// removed. Both GCC and clang mangle by the Itanium ABI, so the text does not
// depend on the compiler. Field offsets need C++26 reflection and are printed
// only when the compiler has it (GCC 16 with -freflection).

#pragma once

#include <memoria/containers/allocation_map/allocation_map_api_impl.hpp>
#include <memoria/containers/allocation_map/allocation_map_factory.hpp>
#include <memoria/containers/map/map_factory.hpp>
#include <memoria/containers/multimap/multimap_factory.hpp>
#include <memoria/containers/sequence/sequence_factory.hpp>
#include <memoria/containers/set/set_factory.hpp>
#include <memoria/containers/vector/vctr_factory.hpp>

#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/sequence/sequence_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/vector/vector_api.hpp>

#include <memoria/core/strings/string.hpp>
#include <memoria/core/tools/fixed_array.hpp>
#include <memoria/core/tools/uid_256.hpp>
#include <memoria/core/tools/uid_64.hpp>
#include <memoria/core/tools/uuid.hpp>

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>
#include <memoria/profiles/impl/no_cow_profile.hpp>

#include <memoria/store/swmr/common/swmr_store_datatypes.hpp>

#include <cxxabi.h>

#include <cstdint>
#include <cstdlib>
#include <format>
#include <set>
#include <string>
#include <typeinfo>
#include <vector>

#if defined(__cpp_impl_reflection)
#include <meta>
#define MEMORIA_GOLDEN_LAYOUTS 1
#else
#define MEMORIA_GOLDEN_LAYOUTS 0
#endif

namespace memoria::golden {

// The container instances of the registry (memoria/generator/registry.hpp and
// the profiles' service_containers rules),
// in its order. The dump checks this list against what ctr_init registers.
using CoreInstances = TypeList<
    Set<FixedArray<16>>,
    Set<Varchar>,
    Set<UUID>,
    Vector<Varchar>,
    Vector<UTinyInt>,
    Map<Varchar, Varchar>,
    Map<BigInt, Varchar>,
    Multimap<Varchar, Varchar>,
    Map<BigInt, BigInt>,
    Map<UID256, UID256>,
    Map<UID256, UID64>,
    Multimap<BigInt, UTinyInt>,
    Multimap<UUID, UTinyInt>,
    Multimap<UBigInt, UBigInt>,
    Map<BigInt, WritDoc>,
    Map<WritKey, WritDoc>,
    Set<WritKey>,
    Multimap<WritKey, UBigInt>,
    Multimap<RowId, UTinyInt>,
    Vector<UBigInt>
>;

using SnapshotMetadataMap = Map<UID256, SnapshotMetadataDT<DataTypeFromProfile<ApiProfile<CowProfile>>>>;

template <typename Profile> struct StoreInstancesT { using Type = TypeList<>; };

template <> struct StoreInstancesT<CowProfile> {
    using Type = TypeList<AllocationMap, Map<UID256, CowBlockID<UID256>>, SnapshotMetadataMap, Sequence<2>, Sequence<4>, Map<UID256, ChildRef<CowBlockID<UID256>>>>;
};

template <> struct StoreInstancesT<CowLiteProfile> {
    using Type = TypeList<AllocationMap, Map<UID256, CowBlockID<UID64>>, SnapshotMetadataMap, Sequence<2>, Sequence<4>, Map<UID256, ChildRef<CowBlockID<UID64>>>>;
};

template <typename Profile>
using Instances = meta::concat<CoreInstances, typename StoreInstancesT<Profile>::Type>;


inline std::string demangle(const char* mangled)
{
    int status = 0;
    char* d = abi::__cxa_demangle(mangled, nullptr, nullptr, &status);
    std::string s = (status == 0 && d) ? std::string(d) : std::string(mangled);
    std::free(d);

    std::string out;
    std::string_view ns = "memoria::";
    for (size_t i = 0; i < s.size();) {
        if (s.compare(i, ns.size(), ns) == 0) {
            i += ns.size();
        }
        else {
            out += s[i++];
        }
    }
    return out;
}

template <typename T>
std::string type_name() {
    return demangle(typeid(T).name());
}

template <typename T>
std::string hex(T v) {
    return std::format("0x{:016x}", static_cast<uint64_t>(v));
}

// What one profile contributes to the three files, and the expected registry.
struct ProfileDump {
    std::string profile;
    std::string typehash;
    std::string ctrtf;
    std::string layouts;
    std::string describe;

    struct Expected {
        uint64_t ctr_hash;
        std::string name;
        std::vector<uint64_t> block_hashes;
    };
    std::vector<Expected> expected;
};


#if MEMORIA_GOLDEN_LAYOUTS

// Prints a class's bases and non-static data members with offsets, private
// ones too, recursing into class members outside namespace std. A type that
// was printed before in the same file is printed by name only.
class LayoutPrinter {
    std::set<std::string> seen_;
    std::string& out_;

public:
    explicit LayoutPrinter(std::string& out): out_(out) {}

    template <typename T>
    void print(const std::string& label, int depth = 0)
    {
        std::string name = type_name<T>();
        out_ += std::format("{:{}}{} {}: sizeof {}, alignof {}", "", depth * 2, label, name, sizeof(T), alignof(T));
        if (!seen_.insert(name).second) {
            out_ += " (above)\n";
            return;
        }
        out_ += "\n";
        print_members<T>(depth + 1);
    }

private:
    static consteval bool in_std(std::meta::info type)
    {
        std::meta::info scope = std::meta::parent_of(type);
        while (scope != ^^::) {
            if (scope == ^^std) {
                return true;
            }
            scope = std::meta::parent_of(scope);
        }
        return false;
    }

    template <typename T>
    void print_members(int depth)
    {
        constexpr auto ctx = std::meta::access_context::unchecked();

        template for (constexpr auto base: std::define_static_array(std::meta::bases_of(^^T, ctx))) {
            using B = typename [: std::meta::type_of(base) :];
            print_field<B>(std::format("base @{}", std::meta::offset_of(base).bytes), depth);
        }

        template for (constexpr auto m: std::define_static_array(std::meta::nonstatic_data_members_of(^^T, ctx))) {
            using M = typename [: std::meta::type_of(m) :];
            constexpr auto off = std::meta::offset_of(m);
            std::string id = std::meta::has_identifier(m) ? std::string(std::meta::identifier_of(m)) : std::string("(unnamed)");
            std::string at = off.bits ? std::format("@{}+{}b", off.bytes, off.bits) : std::format("@{}", off.bytes);
            if constexpr (std::meta::is_bit_field(m)) {
                out_ += std::format("{:{}}{} {} {}: {} bits\n", "", depth * 2, id, at, type_name<M>(), std::meta::bit_size_of(m));
            }
            else {
                print_field<M>(id + " " + at, depth);
            }
        }
    }

    template <typename M>
    void print_field(const std::string& label, int depth)
    {
        if constexpr (std::is_class_v<M> && !in_std(^^M)) {
            print<M>(label, depth);
        }
        else {
            out_ += std::format("{:{}}{} {}: sizeof {}\n", "", depth * 2, label, type_name<M>(), sizeof(M));
        }
    }
};

#endif


template <typename... T>
struct ForEachT;

template <typename... T>
struct ForEachT<TypeList<T...>> {
    template <typename Fn>
    static void apply(Fn&& fn) {
        (fn.template operator()<T>(), ...);
    }
};

template <typename List, typename Fn>
void for_each_type(Fn&& fn) {
    ForEachT<List>::apply(fn);
}


template <typename Profile, typename Name>
void dump_instance(ProfileDump& d
#if MEMORIA_GOLDEN_LAYOUTS
        , LayoutPrinter& lp
#endif
)
{
    using Ctx    = bt::Ctx<Profile, Name>;
    using Layout = typename Ctx::layout;
    using Nodes  = typename Ctx::nodes;
    using Blocks = typename Nodes::Blocks;
    using BranchList = typename Blocks::BranchDTypes::List;
    using LeafList   = typename Blocks::LeafDTypes::List;

    const std::string name = type_name<Name>();
    const std::string head = std::format("{} {}", d.profile, name);

    ProfileDump::Expected exp{TypeHashV<Name>, name, {}};

    d.typehash += std::format("{}\n", head);
    d.typehash += std::format("  container       {}\n", hex(TypeHashV<Name>));
    d.typehash += std::format("  metadata        {}\n", hex(TypeHashV<typename Nodes::Metadata>));
    d.typehash += std::format("  node base       {}\n", hex(TypeHashV<typename Nodes::NodeBase>));

    d.ctrtf += std::format("{}\n", head);
    d.ctrtf += std::format("  BranchStreamsStructList: {}\n", type_name<typename Layout::BranchStreamsStructList>());
    d.ctrtf += std::format("  LeafStreamsStructList: {}\n", type_name<typename Layout::LeafStreamsStructList>());
    d.ctrtf += std::format("  IteratorBranchNodeEntry: {}\n", type_name<typename Layout::IteratorBranchNodeEntry>());
    d.ctrtf += std::format("  LeafRangeOffsetList: {}\n", type_name<typename Layout::LeafRangeOffsetList>());
    d.ctrtf += std::format("  LeafRangeList: {}\n", type_name<typename Layout::LeafRangeList>());
    d.ctrtf += std::format("  BranchNodeEntry: {}\n", type_name<typename Layout::BranchNodeEntry>());
    d.ctrtf += std::format("  sizeof block header {}, node base {}, metadata {}\n",
        sizeof(typename Nodes::BlockType), sizeof(typename Nodes::NodeBase), sizeof(typename Nodes::Metadata));

#if MEMORIA_GOLDEN_LAYOUTS
    d.layouts += std::format("{}\n", head);
    lp.print<typename Nodes::Metadata>("metadata", 1);
#endif

    auto nodes = [&]<typename List>(const char* kind) {
        size_t idx = 0;
        for_each_type<List>([&]<typename Node>() {
            using Base = typename Node::Base;
            const uint64_t block_hash = Node::hash();
            exp.block_hashes.push_back(block_hash);
            d.typehash += std::format("  {}[{}]       {}\n", kind, idx, hex(block_hash));
            d.ctrtf += std::format("  {}[{}] sizeof {}\n", kind, idx, sizeof(Base));
#if MEMORIA_GOLDEN_LAYOUTS
            lp.print<Base>(std::format("{}[{}]", kind, idx), 1);
#endif
            idx++;
        });
    };
    nodes.template operator()<BranchList>("branch");
    nodes.template operator()<LeafList>("leaf  ");

    auto structs = [&]<typename List>(const char* kind) {
        size_t idx = 0;
        for_each_type<List>([&]<typename S>() {
            d.ctrtf += std::format("  {} struct {}: {}, sizeof {}\n", kind, idx, type_name<S>(), sizeof(S));
#if MEMORIA_GOLDEN_LAYOUTS
            lp.print<S>(std::format("{} struct {}", kind, idx), 1);
#endif
            idx++;
        });
    };
    structs.template operator()<typename Layout::BranchStructList>("branch");
    structs.template operator()<typename Layout::LeafStructList>("leaf");

    d.typehash += "\n";
    d.ctrtf += "\n";
#if MEMORIA_GOLDEN_LAYOUTS
    d.layouts += "\n";
    d.describe += std::string(bt::describe<Profile, Name>) + "\n";
#endif

    d.expected.push_back(std::move(exp));
}


template <typename Profile>
ProfileDump dump_profile(const char* profile_name)
{
    ProfileDump d;
    d.profile = profile_name;

#if MEMORIA_GOLDEN_LAYOUTS
    LayoutPrinter lp(d.layouts);
    d.layouts += std::format("{}\n", profile_name);
    lp.print<ProfileBlockType<Profile>>("block header", 1);
    d.layouts += "\n";
#endif

    d.typehash += std::format("{}\n", profile_name);
    d.typehash += std::format("  profile         {}\n", hex(TypeHashV<Profile>));
    d.typehash += std::format("  api profile     {}\n", hex(TypeHashV<ApiProfile<Profile>>));
    d.typehash += std::format("  block id        {}\n", hex(TypeHashV<ProfileBlockID<Profile>>));
    d.typehash += std::format("  tree metadata   {}\n", hex(TypeHashV<BalancedTreeMetadata<Profile>>));
    d.typehash += "\n";

    for_each_type<Instances<Profile>>([&]<typename Name>() {
        dump_instance<Profile, Name>(d
#if MEMORIA_GOLDEN_LAYOUTS
            , lp
#endif
        );
    });

    return d;
}

ProfileDump dump_cow_profile();
ProfileDump dump_cow_lite_profile();
ProfileDump dump_no_cow_profile();

// rides.txt (golden_dump_rides.cpp).
std::string dump_rides();

}
