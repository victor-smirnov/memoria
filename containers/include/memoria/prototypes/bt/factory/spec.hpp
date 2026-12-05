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

// A B-tree container described as a value (docs/metaprogramming-design.md,
// "Descriptions as values / Containers").
//
// A container's author writes its ContainerSpec as a specialization of the
// variable template ctr_spec, with SpecBuilder:
//
//     template <typename K, typename V>
//     constexpr ContainerSpec ctr_spec<Map<K, V>> = SpecBuilder(^^Map<K, V>)
//         .param("key", ^^K)
//         .param("value", ^^V)
//         .stream(^^map::MapBranchStructTF)
//             .group({^^StreamSize})
//             .group({^^typename map::MapKeyStructTF<K>::Type})
//             .group({^^typename map::MapValueStructTF<V>::Type})
//         .build();
//
// The spec holds reflections (std::meta::info): the name type, the packed
// structs, the branch struct factories, the parts. spec_tables() is the
// reflection edge of the factory's first two stages: it turns the spec into
// the plain rows of layout_plain.hpp, where the checks and the layout are
// computed.

#pragma once

#include <memoria/profiles/config.hpp>

#include <memoria/prototypes/bt/factory/layout_plain.hpp>

#include <memoria/core/packed/tools/packed_allocator_types.hpp>

#include <meta>

#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::bt::factory {

using std::meta::info;
using profiles::fixed_string;

// A named parameter of the container: a type (^^K) or a constant
// (std::meta::reflect_constant(N)).
struct ParamSpec {
    const char* name;
    info value;
};

struct StreamSpec {
    info branch_tf;     // template <typename IdxSearchType> struct X { using Type = ...; }
    StreamRole role{StreamRole::data};
};

struct SubstreamSpec {
    int stream;
    int group;          // leaf structs with the same group share a branch struct
    info leaf;          // a packed struct
};

// The default of ContainerSpec::structure_index_block (docs/packed-performance.md,
// section 5.4: what smaller blocks cost and give).
inline constexpr std::size_t DefaultStructureIndexBlock = 256;

// A structure index block is whole segments of runs (runs do not cross a
// block's boundary): a power of two, 64 bytes or more.
constexpr bool is_structure_index_block(std::size_t bytes) noexcept {
    return bytes >= 64 && (bytes & (bytes - 1)) == 0;
}

struct ContainerSpec {
    info name;                              // the container's name type, Map<K, V>
    std::span<const ParamSpec> params;
    std::span<const StreamSpec> streams;
    std::span<const SubstreamSpec> substreams;
    std::span<const info> parts;            // the container's own parts: class templates over Ctx
    info read_api;                          // the interface adaptors, class templates <Ctx, Base>
    info write_api;
    info structure_branch_tf;               // the branch struct factory of the structure stream; empty: the default
    // The structure stream's symbol index: the bytes of runs per bit of a
    // symbol one row covers (PkdSSRLESeq's BytesPerBlock). Smaller, shorter
    // scans in access, rank and select and more of a leaf for the index.
    std::size_t structure_index_block{DefaultStructureIndexBlock};
};

consteval std::string_view static_string(std::string_view s) {
    return std::string_view(std::define_static_string(s), s.size());
}

consteval std::string display(info r)
{
    std::string out;
    add(out, std::meta::display_string_of(r));
    return out;
}

// A class template's name with its namespaces (memoria::map::MapBranchStructTF);
// display_string_of prints the template head too.
consteval std::string template_name(info r)
{
    if (!std::meta::is_class_template(r)) {
        return display(r);
    }
    std::string out;
    add(out, std::meta::identifier_of(r));
    for (info p = std::meta::parent_of(r); p != ^^::; p = std::meta::parent_of(p)) {
        std::string scoped;
        add(scoped, std::meta::has_identifier(p) ? std::meta::identifier_of(p) : std::string_view("(anonymous)"));
        add(scoped, "::");
        add(scoped, out);
        out = scoped;
    }
    return out;
}

// Builds a ContainerSpec; build() moves the tables to static storage.
class SpecBuilder {
    info name_;
    std::vector<ParamSpec> params_;
    std::vector<StreamSpec> streams_;
    std::vector<SubstreamSpec> substreams_;
    std::vector<info> parts_;
    info read_api_{};
    info write_api_{};
    info structure_branch_tf_{};
    std::size_t structure_index_block_{DefaultStructureIndexBlock};
    int group_{-1};

public:
    consteval SpecBuilder(info name): name_(name) {}

    consteval SpecBuilder& param(std::string_view name, info value) {
        params_.push_back(ParamSpec{std::define_static_string(name), value});
        return *this;
    }

    consteval SpecBuilder& stream(info branch_tf) {
        streams_.push_back(StreamSpec{branch_tf});
        group_ = -1;
        return *this;
    }

    // A group of leaf structs of the last stream; one branch struct indexes it.
    consteval SpecBuilder& group(std::initializer_list<info> leafs) {
        ++group_;
        for (info l: leafs) {
            substreams_.push_back(SubstreamSpec{static_cast<int>(streams_.size()) - 1, group_, l});
        }
        return *this;
    }

    consteval SpecBuilder& parts(std::initializer_list<info> parts) {
        for (info p: parts) parts_.push_back(p);
        return *this;
    }

    // The branch struct factory of the structure stream, which the layout
    // adds after two or more data streams.
    consteval SpecBuilder& structure_stream(info branch_tf) {
        structure_branch_tf_ = branch_tf;
        return *this;
    }

    // The structure stream's index block (ContainerSpec::structure_index_block).
    consteval SpecBuilder& structure_index_block(std::size_t bytes) {
        structure_index_block_ = bytes;
        return *this;
    }

    consteval SpecBuilder& api(info read_api, info write_api) {
        read_api_ = read_api;
        write_api_ = write_api;
        return *this;
    }

    consteval ContainerSpec build() const {
        return ContainerSpec{
            name_,
            std::define_static_array(params_),
            std::define_static_array(streams_),
            std::define_static_array(substreams_),
            std::define_static_array(parts_),
            read_api_, write_api_, structure_branch_tf_, structure_index_block_
        };
    }
};

consteval std::string_view no_spec_error(info name)
{
    return static_string(cat("no ContainerSpec for ", display(name),
                             "; a container is described by a specialization of memoria::bt::factory::ctr_spec"));
}

// The spec of the container with name type Name. The primary template is the
// empty spec (no name); the factory reports it with no_spec_error().
template <typename Name>
constexpr ContainerSpec ctr_spec = ContainerSpec{};

consteval bool has_spec(const ContainerSpec& spec) {
    return spec.name != info{};
}

namespace detail {

template <typename T> using nested_type_t = typename T::Type;

consteval info nested_type(info cls) {
    return std::meta::dealias(std::meta::substitute(^^nested_type_t, {cls}));
}

consteval info alias_of(info alias_template, info arg) {
    return std::meta::dealias(std::meta::substitute(alias_template, {arg}));
}

template <typename T>
consteval T var_of(info var_template, info arg) {
    return std::meta::extract<T>(std::meta::substitute(var_template, {arg}));
}

consteval bool is_packed(info t) {
    return std::meta::is_type(t) && std::meta::is_complete_type(std::meta::substitute(^^PackedStructTraits, {t}));
}

}

// The spec as plain rows (SpecIn), and the reflections the rows' type
// indexes stand for.
struct SpecTables {
    SpecIn in;
    std::span<const info> types;            // SpecIn::types as reflections
    std::span<const info> branch_tfs;       // per stream
};

consteval SpecTables spec_tables(const ContainerSpec& spec, info ctr_size)
{
    std::vector<info> types;
    std::vector<TypeRow> type_rows;
    auto type_index = [&](info t) -> int {
        t = std::meta::dealias(t);
        for (std::size_t i = 0; i < types.size(); i++) {
            if (types[i] == t) return static_cast<int>(i);
        }
        types.push_back(t);
        const bool sized = std::meta::is_type(t) && std::meta::is_complete_type(t);
        type_rows.push_back(TypeRow{std::define_static_string(std::meta::display_string_of(t)),
                                    sized ? std::meta::size_of(t) : 0});
        return static_cast<int>(types.size() - 1);
    };

    const int size_idx = type_index(ctr_size);

    std::vector<StreamIn> streams;
    std::vector<info> branch_tfs;
    for (const StreamSpec& s: spec.streams) {
        streams.push_back(StreamIn{std::define_static_string(template_name(s.branch_tf)),
                                   std::meta::is_class_template(s.branch_tf), s.role});
        branch_tfs.push_back(s.branch_tf);
    }

    std::vector<LeafIn> leafs;
    for (const SubstreamSpec& s: spec.substreams)
    {
        LeafIn l{};
        l.stream = s.stream;
        l.group = s.group;
        l.type = type_index(s.leaf);
        l.packed = detail::is_packed(s.leaf);
        if (l.packed) {
            l.search = detail::var_of<PkdSearchType>(^^PkdKeySearchType, s.leaf) == PkdSearchType::SUM ? Search::sum : Search::max;
            l.key = type_index(detail::alias_of(^^PkdSearchKeyDataType, s.leaf));
            // Only MAX structs define SearchKeyType for every struct kind;
            // the check of a group's key types needs it only for them.
            l.search_key = l.search == Search::max ? type_index(detail::alias_of(^^PkdSearchKeyType, s.leaf)) : -1;
            l.indexes = static_cast<int>(detail::var_of<std::size_t>(^^PkdStructIndexes, s.leaf));
            l.size = detail::var_of<PackedDataTypeSize>(^^PkdStructSizeType, s.leaf) == PackedDataTypeSize::FIXED
                   ? SizeKind::fixed : SizeKind::variable;
        }
        leafs.push_back(l);
    }

    return SpecTables{
        SpecIn{
            std::define_static_string(std::meta::display_string_of(spec.name)),
            size_idx,
            std::define_static_array(streams),
            std::define_static_array(leafs),
            std::define_static_array(type_rows)
        },
        std::define_static_array(types),
        std::define_static_array(branch_tfs)
    };
}

// Container parameters by name: ctr_param<Name, "key"> is a type,
// ctr_param_value<Name, "alphabet_size"> a constant.

consteval std::vector<std::string_view> param_names(const ContainerSpec& spec)
{
    std::vector<std::string_view> out;
    for (const ParamSpec& p: spec.params) out.push_back(p.name);
    return out;
}

template <typename Name, fixed_string Param>
struct param_query {
    static constexpr auto param_copy = Param;
    static constexpr std::string_view param = param_copy.view();
    static constexpr const ContainerSpec& spec = ctr_spec<Name>;
    static constexpr int index = [] {
        for (std::size_t i = 0; i < spec.params.size(); i++) {
            if (std::string_view(spec.params[i].name) == param) return static_cast<int>(i);
        }
        return -1;
    }();
    static constexpr std::string_view error = index >= 0 ? std::string_view() : static_string(
        param_error(std::meta::display_string_of(spec.name), param_names(spec), param));
    static_assert(error.empty(), error);
    static constexpr info value = index >= 0 ? spec.params[index].value : ^^void;
};

template <typename Name, fixed_string Param>
using ctr_param = typename [: param_query<Name, Param>::value :];

template <typename Name, fixed_string Param>
constexpr auto ctr_param_value = [: param_query<Name, Param>::value :];

}

